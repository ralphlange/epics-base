/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 * Congestion control for the search ring
 *
 * Search requests are sent in slots (one per round trip time), each
 * slot allowing up to window() datagrams, in the spirit of the
 * LEGACY algorithm's frames per try. Replies are attributed to the
 * slot that sent the request using the datagram sequence numbers
 * echoed by servers. Once a slot's replies are in, its reply ratio
 * is compared with a moving average of the recent ratios (buckets
 * legitimately contain names that no server has):
 * - a slot that is not well below the average grows the window,
 *   doubling up to a threshold, then by one per slot,
 * - a slot well below the average (lost requests or replies, e.g.
 *   small IOCs dropping requests or the client's receive buffer
 *   overflowing) halves the window and the threshold.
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
        maxWindow = 64u,    // datagrams per slot, as LEGACY
        // slots remembered: late replies (e.g. while the client is busy)
        // still feed the round trip estimate, which sets the slot period
        historySize = 64u
    };

    searchPacer () :
        windowSize ( 1.0 ), threshold ( maxWindow ), ratioAvg ( 1.0 ),
        newest ( 0u ), nSlots ( 0u ), rttSampled ( false ),
        nGood ( 0u ), nBad ( 0u ) {}

    // datagrams the next slot may send
    unsigned window () const { return unsigned ( this->windowSize ); }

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
        s.time = time;
        s.seqBegin = seqBegin;
        s.seqEnd = seqEnd;
        s.names = nNames;
        s.replies = 0u;
        s.evaluated = false;
    }

    // a reply was received, returns the send time of the request's
    // slot (for the round trip estimate), or a negative value
    double reply ( epicsUInt32 seq, bool seqValid )
    {
        for ( unsigned i = 0u; i < this->nSlots; i++ ) {
            slot & s = this->history[( this->newest + historySize - i ) % historySize];
            if ( ! seqValid ||
                    epicsUInt32 ( seq - s.seqBegin ) <= epicsUInt32 ( s.seqEnd - s.seqBegin ) ) {
                if ( s.replies < s.names ) {
                    s.replies++;
                }
                if ( seqValid ) {
                    this->rttSampled = true;
                    return s.time;
                }
                return -1.0;
            }
        }
        return -1.0;
    }

    // judge all slots sent about 'age' (one round trip) ago or earlier,
    // oldest first (timers may expire a little early)
    void evaluate ( double now, double age )
    {
        for ( unsigned i = this->nSlots; i-- > 0u; ) {
            slot & s = this->history[( this->newest + historySize - i ) % historySize];
            if ( s.evaluated || now - s.time < 0.9 * age ) {
                continue;
            }
            s.evaluated = true;
            double ratio = double ( s.replies ) / s.names;
            if ( ratio >= congestionFraction () * this->ratioAvg - tolerance () ) {
                if ( this->windowSize < this->threshold ) {
                    this->windowSize *= 2.0;
                    if ( this->windowSize > this->threshold ) {
                        this->windowSize = this->threshold;
                    }
                }
                else {
                    this->windowSize += 1.0;
                }
                if ( this->windowSize > maxWindow ) {
                    this->windowSize = maxWindow;
                }
                this->nGood++;
            }
            else {
                this->windowSize /= 2.0;
                if ( this->windowSize < 1.0 ) {
                    this->windowSize = 1.0;
                }
                this->threshold = this->windowSize;
                this->nBad++;
            }
            this->ratioAvg += ( ratio - this->ratioAvg ) * averagingWeight ();
        }
    }

    double replyRatioAverage () const { return this->ratioAvg; }
    double windowThreshold () const { return this->threshold; }
    // a reply could be attributed to its slot (round trip measured)
    bool haveRoundTripSample () const { return this->rttSampled; }
    unsigned long goodSlots () const { return this->nGood; }
    unsigned long congestedSlots () const { return this->nBad; }

private:
    struct slot {
        double time;
        epicsUInt32 seqBegin, seqEnd;
        unsigned names, replies;
        bool evaluated;
    };
    // a slot below 7/8 of the average reply ratio counts as congested
    static double congestionFraction () { return 0.875; }
    static double tolerance () { return 1.0 / 64.0; }
    static double averagingWeight () { return 1.0 / 8.0; }

    slot history [historySize];
    double windowSize;
    double threshold;
    double ratioAvg;
    unsigned newest;
    unsigned nSlots;
    bool rttSampled;
    unsigned long nGood, nBad;
};

#endif // ifndef INC_searchPacer_H
