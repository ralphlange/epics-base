/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 * Search ring strategy, see searchBuckets.h
 *
 * Author: Ralph Lange
 */

#include <stdexcept>
#include <string> // vxWorks 6.0 requires this include

#include "iocinf.h"
#include "nciu.h"
#include "searchBuckets.h"

const double searchBuckets::tickPeriod = 1.0;
const double searchBuckets::fastTickPeriod = 0.2;
const double searchBuckets::initialDelay = 0.01;
const double searchBuckets::hurryUpHoldoff = 30.0;
const double searchBuckets::slotPeriod = 0.032;
const double searchBuckets::minIdleRate = 100.0;

searchBuckets::searchBuckets (
    searchStrategyNotify & iiuIn,
    epicsTimerQueue & queueIn,
    epicsMutex & mutexIn ) :
    iiu ( iiuIn ),
    mutex ( mutexIn ),
    initialNotify ( *this ),
    paceNotify ( *this ),
    ringTimer ( queueIn.createTimer () ),
    initialTimer ( queueIn.createTimer () ),
    paceTimer ( queueIn.createTimer () ),
    timeBase ( epicsTime::getCurrent () ),
    maxPeriod ( searchStrategy::maxSearchPeriod () ),
    idleCredit ( 0.0 ),
    idleLast ( 0.0 ),
    lastHurryUp ( epicsTime::getCurrent () ),
    initialTimerArmed ( false ),
    paceTimerArmed ( false ),
    hurryUpSeen ( false ),
    stopped ( false )
{
}

searchBuckets::~searchBuckets ()
{
    assert ( this->ring.count () == 0 );
    this->ringTimer.destroy ();
    this->initialTimer.destroy ();
    this->paceTimer.destroy ();
}

void searchBuckets::start ( epicsGuard < epicsMutex > & guard )
{
    guard.assertIdenticalMutex ( this->mutex );
    this->ringTimer.start ( *this, tickPeriod );
}

void searchBuckets::shutdown (
    epicsGuard < epicsMutex > & cbGuard,
    epicsGuard < epicsMutex > & guard )
{
    this->stopped = true;
    {
        epicsGuardRelease < epicsMutex > unguard ( guard );
        {
            epicsGuardRelease < epicsMutex > cbUnguard ( cbGuard );
            this->ringTimer.cancel ();
            this->initialTimer.cancel ();
            this->paceTimer.cancel ();
        }
    }

    while ( nciu * pChan = this->ring.get () ) {
        pChan->channelNode::listMember = channelNode::cs_none;
        pChan->serviceShutdownNotify ( cbGuard, guard );
    }
}

void searchBuckets::installNewChannel (
    epicsGuard < epicsMutex > & guard, nciu & chan )
{
    guard.assertIdenticalMutex ( this->mutex );
    this->ring.installInitial ( chan );
    chan.channelNode::listMember = channelNode::cs_searchRing;
    if ( ! this->initialTimerArmed && ! this->stopped ) {
        this->initialTimerArmed = true;
        this->initialTimer.start ( this->initialNotify, initialDelay );
    }
}

// A channel that lost its circuit is searched for on the next tick
void searchBuckets::installDisconnectedChannel (
    epicsGuard < epicsMutex > & guard, nciu & chan )
{
    guard.assertIdenticalMutex ( this->mutex );
    this->ring.installAtCursor ( chan );
    chan.channelNode::listMember = channelNode::cs_searchRing;
}

void searchBuckets::uninstallChan (
    epicsGuard < epicsMutex > & guard, nciu & chan )
{
    guard.assertIdenticalMutex ( this->mutex );
    if ( chan.channelNode::listMember != channelNode::cs_searchRing ) {
        throw std::runtime_error (
            "uninstalling channel from search ring, but channel "
            "state is wrong" );
    }
    this->ring.uninstall ( chan );
    chan.channelNode::listMember = channelNode::cs_none;
}

void searchBuckets::uninstallChanDueToSuccessfulSearchResponse (
    epicsGuard < epicsMutex > & guard, nciu & chan,
    ca_uint32_t respDatagramSeqNo, bool seqNumberIsValid,
    const epicsTime & currentTime )
{
    this->uninstallChan ( guard, chan );

    // feedback for congestion control and the round trip estimate
    const double now = currentTime - this->timeBase;
    double sent = this->pacer.reply ( respDatagramSeqNo, seqNumberIsValid, now );
    if ( sent >= 0.0 ) {
        this->iiu.updateRTTE ( guard, now - sent );
    }
}

// Search once more for all channels within one fast revolution
void searchBuckets::expedite ( epicsGuard < epicsMutex > & guard )
{
    guard.assertIdenticalMutex ( this->mutex );
    if ( this->stopped || ! this->ring.expedite () ) {
        return;
    }
    debugPrintf ( ( "searchBuckets: expedited search\n" ) );
    this->ringTimer.start ( *this, fastTickPeriod );
}

void searchBuckets::beaconAnomalyNotify ( epicsGuard < epicsMutex > & guard )
{
    this->expedite ( guard );
}

// Application request, ignored within hurryUpHoldoff of the last one
// and while a fast revolution is in progress
void searchBuckets::hurryUp ( epicsGuard < epicsMutex > & guard )
{
    guard.assertIdenticalMutex ( this->mutex );
    epicsTime now = epicsTime::getCurrent ();
    if ( this->hurryUpSeen && now - this->lastHurryUp < hurryUpHoldoff ) {
        return;
    }
    if ( this->stopped || this->ring.expedited () ) {
        return;
    }
    this->hurryUpSeen = true;
    this->lastHurryUp = now;
    this->expedite ( guard );
}

searchBuckets::searcher::searcher (
    searchStrategyNotify & iiuIn, epicsGuard < epicsMutex > & guardIn,
    const epicsTime & currentTimeIn, unsigned maxDatagramsIn,
    unsigned maxNamesIn ) :
    nDatagrams ( 0u ), nNames ( 0u ),
    iiu ( iiuIn ), guard ( guardIn ), currentTime ( currentTimeIn ),
    maxDatagrams ( maxDatagramsIn ), maxNames ( maxNamesIn )
{
}

//
// Put a search request for the channel into the datagram,
// sending the datagram and starting a new one if it is full.
// Returns false if that would exceed the budget of names or datagrams
// (the datagram being filled is sent by the caller).
//
bool searchBuckets::searcher::operator () ( nciu & chan )
{
    if ( this->nNames >= this->maxNames ) {
        return false;
    }
    if ( chan.searchMsg ( this->guard ) ) {
        this->nNames++;
        return true;
    }
    if ( this->nDatagrams + 1u >= this->maxDatagrams ) {
        return false;
    }
    if ( this->iiu.datagramFlush ( this->guard, this->currentTime ) ) {
        this->nDatagrams++;
        if ( chan.searchMsg ( this->guard ) ) {
            this->nNames++;
            return true;
        }
    }
    // name too long to fit into an empty datagram
    debugPrintf ( ( "searchBuckets: unable to send search request\n" ) );
    return true;
}

epicsTimerNotify::expireStatus searchBuckets::paceTimerNotify::expire (
    const epicsTime & currentTime )
{
    return this->buckets.paceExpire ( currentTime );
}

void searchBuckets::startPacing ( epicsGuard < epicsMutex > & guard )
{
    guard.assertIdenticalMutex ( this->mutex );
    if ( ! this->paceTimerArmed && ! this->stopped && this->ring.dueCount () ) {
        this->paceTimerArmed = true;
        this->paceTimer.start ( this->paceNotify, 0.0 );
    }
}

//
// Send one slot of search requests for due channels
//
epicsTimerNotify::expireStatus searchBuckets::paceExpire (
    const epicsTime & currentTime )
{
    epicsGuard < epicsMutex > guard ( this->mutex );

    if ( this->stopped ) {
        this->paceTimerArmed = false;
        return noRestart;
    }

    // judge the slots whose replies should be in
    const double now = currentTime - this->timeBase;
    this->pacer.evaluate ( now, this->pacer.horizon ( slotPeriod ) );

    unsigned budget =
        this->pacer.budget ( this->iiu.channelsAwaitingConnect ( guard ) );

    // While (hardly) nothing is answered, search for every unresolved
    // channel at least once per EPICS_CA_MAX_SEARCH_PERIOD, but not
    // faster than needed for that: searching faster finds nothing,
    // and CA gateways would multiply the load. Full datagrams only,
    // as every server processes every (broadcast) datagram. Not during
    // a fast revolution: a beacon anomaly shows that a server (re)started.
    double idleRate = this->ring.count () / this->maxPeriod;
    if ( idleRate < minIdleRate ) {
        idleRate = minIdleRate;
    }
    double maxCredit = idleRate * slotPeriod;
    if ( maxCredit < 2.0 * double ( searchPacer::namesPerDatagram ) ) {
        maxCredit = 2.0 * double ( searchPacer::namesPerDatagram );
    }
    this->idleCredit += idleRate * ( now - this->idleLast );
    if ( this->idleCredit > maxCredit ) {
        this->idleCredit = maxCredit;
    }
    this->idleLast = now;
    unsigned maxDatagrams = searchPacer::maxBurst;
    if ( this->pacer.idle () && ! this->ring.expedited () ) {
        maxDatagrams = unsigned ( this->idleCredit /
            double ( searchPacer::namesPerDatagram ) );
        if ( budget > this->idleCredit ) {
            budget = unsigned ( this->idleCredit );
        }
        if ( ! maxDatagrams ) {
            budget = 0u;
        }
    }

    ca_uint32_t seqBegin = this->iiu.datagramSeqNumber ( guard );
    searcher search ( this->iiu, guard, currentTime, maxDatagrams, budget );
    bool allSent = this->ring.sendDue ( search );
    if ( this->iiu.datagramFlush ( guard, currentTime ) ) {
        search.nDatagrams++;
    }
    ca_uint32_t seqEnd = this->iiu.datagramSeqNumber ( guard ) - 1u;
    this->pacer.slotSent ( now, seqBegin, seqEnd, search.nNames );
    this->idleCredit -= search.nNames;
    if ( this->idleCredit < 0.0 ) {
        this->idleCredit = 0.0;
    }

    if ( allSent ) {
        this->paceTimerArmed = false;
        return noRestart;
    }
    return expireStatus ( restart, slotPeriod );
}

epicsTimerNotify::expireStatus searchBuckets::initialTimerNotify::expire (
    const epicsTime & currentTime )
{
    return this->buckets.initialExpire ( currentTime );
}

//
// Search for all newly created channels in shared datagrams
//
epicsTimerNotify::expireStatus searchBuckets::initialExpire (
    const epicsTime & currentTime )
{
    epicsGuard < epicsMutex > guard ( this->mutex );

    this->initialTimerArmed = false;
    if ( this->stopped ) {
        return noRestart;
    }

    this->ring.makeInitialDue ();
    this->startPacing ( guard );

    return noRestart;
}

//
// Drain the bucket under the cursor
//
epicsTimerNotify::expireStatus searchBuckets::expire (
    const epicsTime & currentTime )
{
    epicsGuard < epicsMutex > guard ( this->mutex );

    if ( this->stopped ) {
        return noRestart;
    }

    this->ring.makeBucketDue ();
    this->startPacing ( guard );

    return expireStatus ( restart,
        this->ring.expedited () ? fastTickPeriod : tickPeriod );
}

const char * searchBuckets::name () const
{
    return "RING";
}

void searchBuckets::show ( unsigned level ) const
{
    epicsGuard < epicsMutex > guard ( this->mutex );
    ::printf ( "Search strategy RING with %u buckets, cursor at %u\n",
        unsigned ( searchRing < nciu > :: ringSize ), this->ring.cursor () );
    ::printf ( "\tchannels in ring %u, awaiting initial search %u\n",
        this->ring.count () - this->ring.initialCount (),
        this->ring.initialCount () );
    if ( this->ring.expedited () ) {
        ::printf ( "\texpedited search, %u fast ticks left\n",
            this->ring.fastTicksLeft () );
    }
    ::printf ( "\tdue %u, names in flight %u, window %.0f names "
        "(threshold %.0f), horizon %.3f s\n",
        this->ring.dueCount (), this->pacer.namesInFlight (),
        this->pacer.window (), this->pacer.windowThreshold (),
        this->pacer.horizon ( slotPeriod ) );
    ::printf ( "\treply ratio avg %.2f%s, slots good %lu congested %lu, "
        "late replies %lu\n",
        this->pacer.replyRatioAverage (),
        this->pacer.idle () ? " (idle: rate limited)" : "",
        this->pacer.goodSlots (),
        this->pacer.congestedSlots (), this->pacer.lateReplies () );
    if ( level > 0u ) {
        for ( unsigned i = 0u; i < searchRing < nciu > :: ringSize; i++ ) {
            if ( this->ring.bucketCount ( i ) ) {
                ::printf ( "\tbucket %2u: %u channels\n",
                    i, this->ring.bucketCount ( i ) );
            }
            if ( level > 1u ) {
                tsDLIterConst < nciu > pChan = this->ring.bucketIter ( i );
                while ( pChan.valid () ) {
                    pChan->show ( level - 2u );
                    pChan++;
                }
            }
        }
    }
}
