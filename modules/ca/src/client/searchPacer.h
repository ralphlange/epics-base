/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 * Congestion control for the search ring
 *
 * Search requests are sent in slots at a fixed cadence. Like TCP's
 * congestion window, a window limits the names in flight: names that
 * were sent, but are neither answered nor judged yet. A backlog of
 * channels found by search but not yet connected (more than half the
 * window: the client or its circuits do not keep up) reduces the
 * window by up to half, so that a slow circuit does not stop the
 * search for other servers' names. Throughput thus follows
 * window / latency, whether replies are delayed by small IOCs queueing
 * requests or by gateways that reply only once they have connected
 * the PV upstream, and the search does not outrun the client's own
 * channel creation.
 *
 * Replies are attributed to the slot that sent the request using the
 * datagram sequence numbers echoed by servers. A slot is judged once
 * a horizon has passed that covers the reply delays seen (mean + 4
 * deviations of the delay of each slot's last reply and of replies
 * arriving after their slot was judged), so late replies are not
 * taken for losses. Its reply ratio is compared with a moving average
 * of the recent ratios (buckets legitimately contain names that no
 * server has):
 * - a slot that is not well below the average grows the window by its
 *   names (doubling per horizon) up to a threshold, then by one
 *   datagram's worth per horizon,
 * - a slot well below the average (lost requests or replies, e.g.
 *   small IOCs dropping requests, a gateway timing out upstream, the
 *   client's receive buffer overflowing) halves window and threshold,
 *   at most once per horizon: only slots sent after the last reduction
 *   reduce the window again.
 *
 * The pacer is idle when hardly any of the recent searches were
 * answered (an outage, names that no server has): the caller then
 * limits the search rate, as searching faster would find nothing,
 * while a client behind CA gateways would multiply that load at
 * every gateway.
 *
 * This class has no timers and does no I/O, it is driven by
 * searchBuckets and can be unit tested standalone.
 *
 * Author: Ralph Lange
 */

#ifndef INC_searchPacer_H
#define INC_searchPacer_H

#include "epicsTypes.h"

class searchPacer {
public:
    enum {
        maxBurst = 64u,         // datagrams per slot, as LEGACY
        namesPerDatagram = 32u, // typical full datagram (window units)
        minWindow = namesPerDatagram,
        maxWindow = 4u * maxBurst * namesPerDatagram,
        // slots remembered (more than a maximum horizon of slots)
        historySize = 256u
    };

    searchPacer () :
        windowSize ( minWindow ), threshold ( maxWindow ), ratioAvg ( 1.0 ),
        delayMean ( 0.0 ), delayDev ( 0.0 ), lastReduction ( -1e30 ),
        inFlight ( 0u ), newest ( 0u ), nSlots ( 0u ), rttSampled ( false ),
        nGood ( 0u ), nBad ( 0u ), nLate ( 0u ) {}

    // names the next slot may send, given the number of channels
    // found by search but not yet connected: up to half the window
    // they are normal, beyond that a backlog that reduces the budget,
    // by at most half the window
    unsigned budget ( unsigned awaitingConnect = 0u ) const
    {
        double backlog = awaitingConnect - this->windowSize / 2.0;
        if ( backlog < 0.0 ) {
            backlog = 0.0;
        }
        if ( backlog > this->windowSize / 2.0 ) {
            backlog = this->windowSize / 2.0;
        }
        double room = this->windowSize - this->inFlight - backlog;
        return room > 0.0 ? unsigned ( room ) : 0u;
    }

    // a slot was sent: datagrams seqBegin ... seqEnd with nNames names
    void slotSent ( double time, epicsUInt32 seqBegin, epicsUInt32 seqEnd,
        unsigned nNames )
    {
        if ( ! nNames ) {
            return;
        }
        if ( this->nSlots ) {
            this->newest = ( this->newest + 1u ) % historySize;
        }
        if ( this->nSlots < historySize ) {
            this->nSlots++;
        }
        slot & s = this->history[this->newest];
        if ( this->nSlots == historySize && ! s.evaluated ) {
            // overwritten before being judged: no longer in flight
            this->inFlight -= s.names - s.replies;
        }
        s.time = time;
        s.seqBegin = seqBegin;
        s.seqEnd = seqEnd;
        s.names = nNames;
        s.replies = 0u;
        s.lastReply = time;
        s.evaluated = false;
        this->inFlight += nNames;
    }

    // a reply was received at 'now', returns the send time of the
    // request's slot (for the round trip estimate), or a negative value
    double reply ( epicsUInt32 seq, bool seqValid, double now )
    {
        for ( unsigned i = 0u; i < this->nSlots; i++ ) {
            slot & s = this->history[( this->newest + historySize - i ) % historySize];
            if ( ! seqValid ||
                    epicsUInt32 ( seq - s.seqBegin ) <= epicsUInt32 ( s.seqEnd - s.seqBegin ) ) {
                if ( s.replies < s.names ) {
                    s.replies++;
                    if ( ! s.evaluated ) {
                        this->inFlight--;
                    }
                }
                if ( ! seqValid ) {
                    return -1.0;
                }
                this->rttSampled = true;
                if ( now > s.lastReply ) {
                    s.lastReply = now;
                }
                if ( s.evaluated ) {
                    // judged too early: lengthen the horizon
                    this->nLate++;
                    this->delaySample ( now - s.time );
                }
                return s.time;
            }
        }
        return -1.0;
    }

    // how long after sending a slot is judged; until a reply could be
    // attributed to its slot, conservatively 1s (as TCP's initial RTO)
    double horizon ( double minHorizon ) const
    {
        if ( ! this->rttSampled ) {
            return initialHorizon ();
        }
        double h = this->delayMean + 4.0 * this->delayDev;
        if ( h < minHorizon ) {
            h = minHorizon;
        }
        if ( h > maxHorizon () ) {
            h = maxHorizon ();
        }
        return h;
    }

    // judge all slots sent 'age' (the horizon) ago or earlier, oldest
    // first (timers may expire a little early)
    void evaluate ( double now, double age )
    {
        for ( unsigned i = this->nSlots; i-- > 0u; ) {
            slot & s = this->history[( this->newest + historySize - i ) % historySize];
            if ( s.evaluated || now - s.time < 0.9 * age ) {
                continue;
            }
            s.evaluated = true;
            this->inFlight -= s.names - s.replies;
            if ( s.replies ) {
                this->delaySample ( s.lastReply - s.time );
            }
            double ratio = double ( s.replies ) / s.names;
            if ( ratio >= congestionFraction () * this->ratioAvg - tolerance () ) {
                // grows by the names of the slot, answered or not:
                // names no server has must not freeze the window
                if ( this->windowSize < this->threshold ) {
                    this->windowSize += s.names;
                    if ( this->windowSize > this->threshold ) {
                        this->windowSize = this->threshold;
                    }
                }
                else {
                    this->windowSize += double ( namesPerDatagram ) * s.names /
                        this->windowSize;
                }
                if ( this->windowSize > double ( maxWindow ) ) {
                    this->windowSize = maxWindow;
                }
                this->nGood++;
            }
            else {
                if ( s.time >= this->lastReduction ) {
                    this->windowSize /= 2.0;
                    if ( this->windowSize < double ( minWindow ) ) {
                        this->windowSize = minWindow;
                    }
                    this->threshold = this->windowSize;
                    this->lastReduction = now;
                }
                this->nBad++;
            }
            this->ratioAvg += ( ratio - this->ratioAvg ) * averagingWeight ();
        }
    }

    // hardly any of the recent searches answered
    bool idle () const { return this->ratioAvg < idleRatio (); }
    double window () const { return this->windowSize; }
    double windowThreshold () const { return this->threshold; }
    unsigned namesInFlight () const { return this->inFlight; }
    double replyRatioAverage () const { return this->ratioAvg; }
    // a reply could be attributed to its slot (round trip measured)
    bool haveRoundTripSample () const { return this->rttSampled; }
    unsigned long goodSlots () const { return this->nGood; }
    unsigned long congestedSlots () const { return this->nBad; }
    unsigned long lateReplies () const { return this->nLate; }

private:
    struct slot {
        double time;
        epicsUInt32 seqBegin, seqEnd;
        unsigned names, replies;
        double lastReply;
        bool evaluated;
    };
    // a slot below 7/8 of the average reply ratio counts as congested
    static double congestionFraction () { return 0.875; }
    static double tolerance () { return 1.0 / 64.0; }
    static double averagingWeight () { return 1.0 / 8.0; }
    static double initialHorizon () { return 1.0; }
    static double idleRatio () { return 1.0 / 64.0; }
    static double maxHorizon () { return 5.0; }

    // delay of a slot's last reply, or of a late reply
    void delaySample ( double delay )
    {
        if ( this->delayMean == 0.0 ) {
            this->delayMean = delay;
            this->delayDev = delay / 2.0;
            return;
        }
        double error = delay - this->delayMean;
        this->delayMean += 0.125 * error;
        if ( error < 0.0 ) {
            error = - error;
        }
        this->delayDev += 0.25 * ( error - this->delayDev );
    }

    slot history [historySize];
    double windowSize;      // names
    double threshold;
    double ratioAvg;
    double delayMean, delayDev;
    double lastReduction;
    unsigned inFlight;
    unsigned newest;
    unsigned nSlots;
    bool rttSampled;
    unsigned long nGood, nBad, nLate;
};

#endif // ifndef INC_searchPacer_H
