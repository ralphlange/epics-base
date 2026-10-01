/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 * Unit tests for the CA client search ring (timer wheel) bookkeeping,
 * checking the behavior defined in the PV Name Resolution specification
 * https://docs.epics-controls.org/en/latest/pv-access/PV-Name-Resolution.html
 *
 * Author: Ralph Lange
 */

#include <stdexcept>
#include <vector>

#include "epicsAlgorithm.h"
#include "epicsUnitTest.h"
#include "testMain.h"

#include "searchRing.h"
#include "searchPacer.h"

namespace {

struct testChan :
    public tsDLNode < testChan >,
    public searchRingNode {
    testChan () : nSearched ( 0u ), lastTick ( 0u ) {}
    unsigned nSearched;
    unsigned lastTick;  // tick of the last search
};

typedef searchRing < testChan > ring_t;
const unsigned ringSize = ring_t::ringSize;

// records the search requests of one tick
struct recorder {
    recorder () : tick ( 0u ), nCalls ( 0u ), nDuplicates ( 0u ) {}
    bool operator () ( testChan & chan )
    {
        if ( chan.nSearched && chan.lastTick == this->tick ) {
            this->nDuplicates++;
        }
        chan.nSearched++;
        chan.lastTick = this->tick;
        this->nCalls++;
        return true;
    }
    unsigned tick;
    unsigned nCalls;
    unsigned nDuplicates;  // channels searched twice in one tick
};

void emptyRing ( ring_t & ring )
{
    while ( ring.get () ) {}
}

// A single channel follows the linear backoff schedule
void testBackoffSchedule ()
{
    testDiag ( "Backoff schedule" );
    ring_t ring;
    testChan chan;
    recorder rec;

    ring.installInitial ( chan );
    testOk ( chan.inSearchRing () && chan.awaitingInitialSearch (),
        "new channel awaits initial search" );
    testOk1 ( ring.initialCount () == 1u );

    ring.drainInitial ( rec );
    testOk ( chan.nSearched == 1u, "initial search sent" );
    testOk ( chan.searchRingBucket () == ring.cursor (),
        "channel in bucket drained next" );

    // tick k happens k seconds after the initial search;
    // the delay between attempts grows by 1s per attempt
    std::vector < unsigned > searchTicks;
    for ( rec.tick = 1u; rec.tick <= 600u; rec.tick++ ) {
        unsigned before = chan.nSearched;
        ring.tick ( rec );
        if ( chan.nSearched != before ) {
            searchTicks.push_back ( rec.tick );
        }
    }
    static const unsigned expected[] = { 1u, 2u, 4u, 7u, 11u, 16u };
    bool scheduleOk = searchTicks.size () > 6u;
    for ( unsigned i = 0u; scheduleOk && i < 6u; i++ ) {
        scheduleOk = searchTicks[i] == expected[i];
        if ( ! scheduleOk ) {
            testDiag ( "attempt %u at tick %u, expected %u",
                i + 2u, searchTicks[i], expected[i] );
        }
    }
    testOk ( scheduleOk, "searches at ticks 1, 2, 4, 7, 11, 16" );

    // attempts 2..31 are 1..29 seconds apart, then saturate at 30
    bool linearOk = searchTicks.size () > 32u;
    for ( unsigned i = 1u; linearOk && i < 30u; i++ ) {
        linearOk = searchTicks[i] - searchTicks[i-1u] == i;
    }
    testOk ( linearOk, "interval grows by one tick per attempt" );
    // searchTicks[i] is attempt i+2
    testOk ( searchTicks.size () > 29u && searchTicks[29] == 436u,
        "attempt 31 at ~436s (got %u)",
        searchTicks.size () > 29u ? searchTicks[29] : 0u );

    bool saturatedOk = searchTicks.size () > 31u;
    for ( unsigned i = 30u; i < searchTicks.size (); i++ ) {
        saturatedOk = saturatedOk &&
            searchTicks[i] - searchTicks[i-1u] == ringSize;
    }
    testOk ( saturatedOk, "interval saturates at %u ticks", ringSize );
    testOk ( chan.searchRingBackoff () == ringSize,
        "backoff clamped to ring size (%u)", chan.searchRingBackoff () );
    testOk ( rec.nDuplicates == 0u, "never searched twice in one tick" );

    // 12 searches in the first minute, as stated in the specification
    unsigned inFirstMinute = 1u; // initial
    for ( unsigned i = 0u; i < searchTicks.size (); i++ ) {
        if ( searchTicks[i] < 60u ) {
            inFirstMinute++;
        }
    }
    testOk ( inFirstMinute == 12u,
        "%u searches in the first minute", inFirstMinute );

    ring.uninstall ( chan );
    testOk ( ! chan.inSearchRing () && ring.count () == 0u,
        "uninstalled channel leaves the ring" );
}

// A channel reinserted at the cursor is searched on the next tick
void testInstallAtCursor ()
{
    testDiag ( "Reinsertion at cursor" );
    ring_t ring;
    recorder rec;
    testChan other, chan;

    // move the cursor away from 0
    ring.installInitial ( other );
    ring.drainInitial ( rec );
    for ( rec.tick = 1u; rec.tick <= 5u; rec.tick++ ) {
        ring.tick ( rec );
    }

    ring.installAtCursor ( chan );
    testOk ( chan.searchRingBucket () == ring.cursor () &&
        chan.searchRingBackoff () == 0u,
        "channel at cursor %u with backoff reset", ring.cursor () );
    ring.tick ( rec );
    testOk ( chan.nSearched == 1u, "searched on the next tick" );
    testOk ( chan.searchRingBackoff () == 1u, "backoff restarted" );

    emptyRing ( ring );
}

// Channels created together are spread over neighboring buckets
void testCohortSplitting ()
{
    testDiag ( "Cohort splitting" );
    const unsigned n = 1000u;
    const unsigned threshold = ring_t::cohortSplitThreshold;
    std::vector < testChan > chans ( n );
    ring_t ring;
    recorder rec;

    for ( unsigned i = 0u; i < n; i++ ) {
        ring.installInitial ( chans[i] );
    }
    ring.drainInitial ( rec );
    testOk ( rec.nCalls == n && ring.bucketCount ( 0u ) == n,
        "%u channels searched together, then in one bucket", n );

    rec.tick = 1u;
    ring.tick ( rec );
    // once bucket 1 holds more than threshold entries more than bucket 2,
    // channels are deferred to bucket 2 until the imbalance is gone
    unsigned n1 = ring.bucketCount ( 1u ), n2 = ring.bucketCount ( 2u );
    testOk ( n1 + n2 == n, "cohort split over buckets 1 and 2 (%u + %u)",
        n1, n2 );
    testOk ( n1 - n2 == threshold,
        "imbalance limited to the threshold (%u)", n1 - n2 );

    // the largest per-tick burst goes down over time
    unsigned maxFirst = 0u, maxLater = 0u;
    for ( rec.tick = 2u; rec.tick <= 600u; rec.tick++ ) {
        rec.nCalls = 0u;
        ring.tick ( rec );
        if ( rec.tick <= 60u ) {
            maxFirst = epicsMax ( maxFirst, rec.nCalls );
        }
        else if ( rec.tick > 540u ) {
            maxLater = epicsMax ( maxLater, rec.nCalls );
        }
    }
    testOk ( maxLater < maxFirst,
        "max burst %u in the 1st minute, %u in the 10th", maxFirst, maxLater );
    testOk ( ring.count () == n, "no channel lost" );
    testOk ( rec.nDuplicates == 0u, "never searched twice in one tick" );

    // saturated: every channel searched exactly once per revolution
    for ( unsigned i = 0u; i < n; i++ ) {
        chans[i].nSearched = 0u;
    }
    for ( unsigned i = 0u; i < ringSize; i++ ) {
        rec.tick++;
        ring.tick ( rec );
    }
    bool onceOk = true;
    for ( unsigned i = 0u; i < n; i++ ) {
        onceOk = onceOk && chans[i].nSearched == 1u;
    }
    testOk ( onceOk, "each channel searched once per revolution when saturated" );

    emptyRing ( ring );
}

// A fast revolution searches every channel once, keeping the backoff
void testExpedite ()
{
    testDiag ( "Expedited search" );
    const unsigned n = 200u;
    std::vector < testChan > chans ( n );
    ring_t ring;
    recorder rec;

    // install channels at different times to get different backoffs
    for ( unsigned i = 0u; i < n; i++ ) {
        ring.installInitial ( chans[i] );
        if ( i % 20u == 19u ) {
            ring.drainInitial ( rec );
            rec.tick++;
            ring.tick ( rec );
        }
    }
    for ( unsigned i = 0u; i < 17u; i++ ) {
        rec.tick++;
        ring.tick ( rec );
    }

    std::vector < unsigned > bucketBefore ( n ), backoffBefore ( n );
    for ( unsigned i = 0u; i < n; i++ ) {
        bucketBefore[i] = chans[i].searchRingBucket ();
        backoffBefore[i] = chans[i].searchRingBackoff ();
        chans[i].nSearched = 0u;
    }
    unsigned cursorBefore = ring.cursor ();

    testOk ( ! ring.expedited (), "not expedited initially" );
    testOk ( ring.expedite (), "expedite() starts a fast revolution" );
    testOk ( ! ring.expedite (), "expedite() ignored during fast revolution" );
    testOk ( ring.fastTicksLeft () == ringSize, "%u fast ticks", ringSize );

    for ( unsigned i = 0u; i < ringSize; i++ ) {
        rec.tick++;
        ring.tick ( rec );
    }
    testOk ( ! ring.expedited (), "fast revolution over after %u ticks",
        ringSize );

    bool onceOk = true, stateOk = true;
    for ( unsigned i = 0u; i < n; i++ ) {
        onceOk = onceOk && chans[i].nSearched == 1u;
        stateOk = stateOk &&
            chans[i].searchRingBucket () == bucketBefore[i] &&
            chans[i].searchRingBackoff () == backoffBefore[i];
    }
    testOk ( onceOk, "every channel searched exactly once" );
    testOk ( stateOk, "buckets and backoffs preserved" );
    testOk ( ring.cursor () == cursorBefore, "cursor back at %u",
        cursorBefore );

    emptyRing ( ring );
}

// Uninstalling from the initial list and from buckets
void testUninstall ()
{
    testDiag ( "Uninstall" );
    ring_t ring;
    recorder rec;
    testChan a, b, c;

    ring.installInitial ( a );
    ring.installInitial ( b );
    ring.uninstall ( a );
    testOk ( ! a.inSearchRing () && ring.initialCount () == 1u,
        "removed from initial list" );

    ring.drainInitial ( rec );
    testOk ( a.nSearched == 0u && b.nSearched == 1u,
        "removed channel not searched" );

    ring.installAtCursor ( c );
    ring.uninstall ( b );
    rec.tick = 1u;
    ring.tick ( rec );
    testOk ( b.nSearched == 1u && c.nSearched == 1u,
        "channel removed from bucket not searched" );

    bool thrown = false;
    try {
        ring.uninstall ( a );
    }
    catch ( std::runtime_error & ) {
        thrown = true;
    }
    testOk ( thrown, "uninstalling a channel not in the ring throws" );

    testOk ( ring.get () == &c && ! c.inSearchRing (), "get() returns channel" );
    testOk ( ring.get () == 0 && ring.count () == 0u, "ring empty" );
}

// searches for a limited number of channels per call (pacing)
struct budgetRecorder : public recorder {
    budgetRecorder () : budget ( 0u ) {}
    bool operator () ( testChan & chan )
    {
        if ( ! this->budget ) {
            return false;
        }
        this->budget--;
        return recorder::operator () ( chan );
    }
    unsigned budget;
};

// Due channels not sent in a slot stay due, in order
void testBacklog ()
{
    testDiag ( "Backlog of due channels" );
    const unsigned n = 100u;
    std::vector < testChan > chans ( n );
    ring_t ring;
    budgetRecorder rec;

    for ( unsigned i = 0u; i < n; i++ ) {
        ring.installInitial ( chans[i] );
    }
    ring.makeInitialDue ();
    testOk ( ring.dueCount () == n && ring.initialCount () == 0u,
        "new channels due" );
    testOk ( chans[0].awaitingInitialSearch () && chans[0].searchDue (),
        "due new channel still awaits initial search" );

    rec.budget = 30u;
    testOk ( ! ring.sendDue ( rec ), "budget exhausted" );
    testOk ( rec.nCalls == 30u && ring.dueCount () == n - 30u,
        "30 sent, %u still due", ring.dueCount () );
    testOk ( chans[29].nSearched == 1u && chans[30].nSearched == 0u,
        "sent in order" );
    testOk ( chans[0].searchRingBucket () == ring.cursor (),
        "sent new channel in bucket drained next" );

    // a channel can be uninstalled while due
    ring.uninstall ( chans[50] );
    testOk ( ! chans[50].inSearchRing () && ring.dueCount () == n - 31u,
        "uninstalled from due list" );

    // the backlog is sent before the next bucket becomes due
    rec.tick = 1u;
    ring.makeBucketDue ();
    testOk ( ring.dueCount () == n - 31u + 30u,
        "next bucket appended to the backlog (%u due)", ring.dueCount () );
    rec.budget = 1000u;
    testOk ( ring.sendDue ( rec ), "backlog sent" );
    bool firstOk = true;
    for ( unsigned i = 30u; i < n; i++ ) {
        if ( i != 50u ) {
            firstOk = firstOk && chans[i].nSearched == 1u &&
                chans[i].searchRingBucket () == ring.cursor ();
        }
    }
    testOk ( firstOk, "late new channels searched once, again on next tick" );
    bool secondOk = true;
    for ( unsigned i = 0u; i < 30u; i++ ) {
        secondOk = secondOk && chans[i].nSearched == 2u &&
            chans[i].searchRingBackoff () == 1u;
    }
    testOk ( secondOk, "early channels searched again, backoff 1" );
    testOk ( ring.count () == n - 1u, "no channel lost" );

    emptyRing ( ring );
}

// Congestion control
void testPacer ()
{
    testDiag ( "Pacer" );
    // static: too large for the stack of the RTEMS init task
    static searchPacer pacer;
    const double rtt = 0.05;
    double t = 0.0;
    epicsUInt32 seq = 0xfffffff0u; // wraps around below

    testOk ( pacer.window () == 1u, "window starts at 1" );
    testOk ( ! pacer.haveRoundTripSample (), "no round trip sample yet" );

    // all requests answered: slow start up to the maximum
    std::vector < unsigned > windows;
    for ( unsigned i = 0u; i < 12u; i++ ) {
        unsigned w = pacer.window ();
        pacer.slotSent ( t, seq, seq + w - 1u, 20u * w );
        for ( unsigned r = 0u; r < 20u * w; r++ ) {
            pacer.reply ( seq + r % w, true );
        }
        seq += w;
        t += rtt;
        pacer.evaluate ( t, rtt );
        windows.push_back ( pacer.window () );
    }
    testOk ( pacer.haveRoundTripSample (), "round trip sampled by replies" );
    testOk ( windows[0] == 2u && windows[1] == 4u && windows[2] == 8u &&
        windows[4] == 32u, "window doubles (%u %u %u ... %u)",
        windows[0], windows[1], windows[2], windows[4] );
    testOk ( windows[11] == searchPacer::maxWindow,
        "capped at %u", unsigned ( searchPacer::maxWindow ) );

    // replies are only judged after the round trip time
    unsigned w = pacer.window ();
    pacer.slotSent ( t, seq, seq + w - 1u, 100u );
    seq += w;
    pacer.evaluate ( t + rtt / 2.0, rtt );
    testOk ( pacer.window () == w, "slot not judged before the round trip" );

    // lost replies: window halves, then grows linearly
    for ( unsigned r = 0u; r < 30u; r++ ) {
        pacer.reply ( seq - 1u, true );
    }
    t += rtt;
    pacer.evaluate ( t, rtt );
    testOk ( pacer.window () == w / 2u && pacer.congestedSlots () == 1u,
        "30%% replies: window halved to %u", pacer.window () );
    w = pacer.window ();
    pacer.slotSent ( t, seq, seq + w - 1u, 10u );
    for ( unsigned r = 0u; r < 10u; r++ ) {
        pacer.reply ( seq, true );
    }
    seq += w;
    t += rtt;
    pacer.evaluate ( t, rtt );
    testOk ( pacer.window () == w + 1u, "then grows by one (%u)", pacer.window () );

    // a late reply is attributed to its slot, unknown ones are ignored
    double sent = pacer.reply ( seq - 1u, true );
    testOk ( sent == t - rtt, "late reply: send time of its slot" );
    testOk ( pacer.reply ( seq + 1000u, true ) < 0.0, "unknown sequence number ignored" );

    // only nonexistent names: the average adapts, window recovers
    searchPacer missing;
    unsigned minWin = 99u;
    for ( unsigned i = 0u; i < 60u; i++ ) {
        unsigned win = missing.window ();
        missing.slotSent ( t, seq, seq + win - 1u, 20u * win );
        seq += win;
        t += rtt;
        missing.evaluate ( t, rtt );
        if ( missing.window () < minWin ) {
            minWin = missing.window ();
        }
    }
    testOk ( missing.replyRatioAverage () < 0.02,
        "reply ratio average adapted (%.3f)", missing.replyRatioAverage () );
    testOk ( missing.window () > 1u,
        "window recovers when no names are found (%u)", missing.window () );
}

} // namespace

MAIN ( searchRingTest )
{
    testPlan ( 60 );
    testBackoffSchedule ();
    testInstallAtCursor ();
    testCohortSplitting ();
    testExpedite ();
    testUninstall ();
    testBacklog ();
    testPacer ();
    return testDone ();
}
