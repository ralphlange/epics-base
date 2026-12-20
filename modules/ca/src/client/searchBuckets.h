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
 * channels. Both make channels due; a pacing timer then sends the
 * due channels' search requests in slots at a fixed cadence, as many
 * as the window of names in flight of a searchPacer allows.
 *
 * Author: Ralph Lange
 */

#ifndef INC_searchBuckets_H
#define INC_searchBuckets_H

#include "searchStrategy.h"
#include "searchRing.h"
#include "searchPacer.h"

class searchBuckets :
    public searchStrategy,
    private epicsTimerNotify {
public:
    static const double tickPeriod;         // 1 s
    static const double fastTickPeriod;     // 200 ms
    static const double initialDelay;       // 10 ms
    static const double hurryUpHoldoff;     // 30 s
    static const double slotPeriod;         // 32 ms
    static const double minIdleRate;        // 100 names/s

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
    // pacing timer, runs while channels are due
    class paceTimerNotify : public epicsTimerNotify {
    public:
        paceTimerNotify ( searchBuckets & sb ) : buckets ( sb ) {}
        expireStatus expire ( const epicsTime & currentTime );
    private:
        searchBuckets & buckets;
        paceTimerNotify & operator = ( const paceTimerNotify & );
    };
    // puts search requests into datagrams, up to a number of datagrams
    class searcher {
    public:
        searcher ( searchStrategyNotify &, epicsGuard < epicsMutex > &,
            const epicsTime & currentTime, unsigned maxDatagrams,
            unsigned maxNames );
        bool operator () ( nciu & );
        unsigned nDatagrams;    // sent
        unsigned nNames;
    private:
        searchStrategyNotify & iiu;
        epicsGuard < epicsMutex > & guard;
        const epicsTime & currentTime;
        const unsigned maxDatagrams;
        const unsigned maxNames;
        searcher & operator = ( const searcher & );
    };

    searchRing < nciu > ring;
    searchPacer pacer;
    searchStrategyNotify & iiu;
    epicsMutex & mutex;
    initialTimerNotify initialNotify;
    paceTimerNotify paceNotify;
    epicsTimer & ringTimer;
    epicsTimer & initialTimer;
    epicsTimer & paceTimer;
    const epicsTime timeBase;   // for the pacer's times
    const double maxPeriod;     // EPICS_CA_MAX_SEARCH_PERIOD
    double idleCredit;          // names that may be sent while idle
    double idleLast;            // time of the last credit update
    epicsTime lastHurryUp;
    bool initialTimerArmed;
    bool paceTimerArmed;
    bool hurryUpSeen;
    bool stopped;

    expireStatus expire ( const epicsTime & currentTime );
    expireStatus initialExpire ( const epicsTime & currentTime );
    expireStatus paceExpire ( const epicsTime & currentTime );
    void startPacing ( epicsGuard < epicsMutex > & );
    void expedite ( epicsGuard < epicsMutex > & );

    searchBuckets ( const searchBuckets & ); // not implemented
    searchBuckets & operator = ( const searchBuckets & ); // not implemented
};

#endif // ifndef INC_searchBuckets_H
