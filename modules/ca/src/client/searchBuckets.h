/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 * Search ring strategy, following the PV Name Resolution specification
 * https://docs.epics-controls.org/en/latest/pv-access/PV-Name-Resolution.html
 *
 * Drives a searchRing (the timer wheel bookkeeping) with a periodic
 * tick timer and a one-shot timer that coalesces newly created
 * channels, and puts the search requests into datagrams.
 *
 * Author: Ralph Lange
 */

#ifndef INC_searchBuckets_H
#define INC_searchBuckets_H

#include "searchStrategy.h"
#include "searchRing.h"

class searchBuckets :
    public searchStrategy,
    private epicsTimerNotify {
public:
    static const double tickPeriod;         // 1 s
    static const double fastTickPeriod;     // 200 ms
    static const double initialDelay;       // 10 ms
    static const double hurryUpHoldoff;     // 30 s

    searchBuckets ( searchStrategyNotify &, epicsTimerQueue &, epicsMutex & );
    ~searchBuckets ();
    void start ( epicsGuard < epicsMutex > & );
    void shutdown (
        epicsGuard < epicsMutex > & cbGuard,
        epicsGuard < epicsMutex > & guard );
    void installNewChannel ( epicsGuard < epicsMutex > &, nciu & );
    void installDisconnectedChannel ( epicsGuard < epicsMutex > &, nciu & );
    void uninstallChan ( epicsGuard < epicsMutex > &, nciu & );
    void uninstallChanDueToSuccessfulSearchResponse (
        epicsGuard < epicsMutex > &, nciu &,
        ca_uint32_t respDatagramSeqNo, bool seqNumberIsValid,
        const epicsTime & currentTime );
    void beaconAnomalyNotify ( epicsGuard < epicsMutex > & );
    void hurryUp ( epicsGuard < epicsMutex > & );
    const char * name () const;
    void show ( unsigned level ) const;

private:
    // one-shot timer that coalesces newly created channels
    class initialTimerNotify : public epicsTimerNotify {
    public:
        initialTimerNotify ( searchBuckets & sb ) : buckets ( sb ) {}
        expireStatus expire ( const epicsTime & currentTime );
    private:
        searchBuckets & buckets;
        initialTimerNotify & operator = ( const initialTimerNotify & );
    };
    // puts a channel's search request into the datagram
    class searcher {
    public:
        searcher ( searchStrategyNotify &, epicsGuard < epicsMutex > &,
            const epicsTime & currentTime );
        void operator () ( nciu & );
    private:
        searchStrategyNotify & iiu;
        epicsGuard < epicsMutex > & guard;
        const epicsTime & currentTime;
        searcher & operator = ( const searcher & );
    };

    searchRing < nciu > ring;
    searchStrategyNotify & iiu;
    epicsMutex & mutex;
    initialTimerNotify initialNotify;
    epicsTimer & ringTimer;
    epicsTimer & initialTimer;
    epicsTime lastHurryUp;
    bool initialTimerArmed;
    bool hurryUpSeen;
    bool stopped;

    expireStatus expire ( const epicsTime & currentTime );
    expireStatus initialExpire ( const epicsTime & currentTime );
    void expedite ( epicsGuard < epicsMutex > & );

    searchBuckets ( const searchBuckets & ); // not implemented
    searchBuckets & operator = ( const searchBuckets & ); // not implemented
};

#endif // ifndef INC_searchBuckets_H
