/*************************************************************************\
* Copyright (c) 2002 The University of Chicago, as Operator of Argonne
*     National Laboratory.
* Copyright (c) 2002 The Regents of the University of California, as
*     Operator of Los Alamos National Laboratory.
* Copyright (c) 2026 ITER Organization.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 * Legacy search strategy: an array of search timers with exponentially
 * increasing periods, channels moving to the next (slower) timer after
 * each unanswered search request.
 *
 * Factored out of udpiiu (original author: Jeff Hill)
 */

#ifndef INC_searchTimerSet_H
#define INC_searchTimerSet_H

#include "caProto.h"
#include "searchStrategy.h"
#include "searchTimer.h"

class searchTimerSet :
    public searchStrategy,
    private searchTimerNotify {
public:
    searchTimerSet ( searchStrategyNotify &, epicsTimerQueue &, epicsMutex & );
    ~searchTimerSet ();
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
    searchStrategyNotify & iiu;
    const double maxPeriod;
    const unsigned nTimers;
    unsigned beaconAnomalyTimerIndex;
    searchTimer ** ppSearchTmr;

    // searchTimerNotify
    void boostChannel ( epicsGuard < epicsMutex > &, nciu & );
    void noSearchRespNotify ( epicsGuard < epicsMutex > &, nciu &, unsigned );
    double getRTTE ( epicsGuard < epicsMutex > & ) const;
    void updateRTTE ( epicsGuard < epicsMutex > &, double rtte );
    bool datagramFlush ( epicsGuard < epicsMutex > &, const epicsTime & );
    ca_uint32_t datagramSeqNumber ( epicsGuard < epicsMutex > & ) const;
    unsigned channelsAwaitingConnect ( epicsGuard < epicsMutex > & ) const;

    searchTimerSet ( const searchTimerSet & ); // not implemented
    searchTimerSet & operator = ( const searchTimerSet & ); // not implemented
};

#endif // ifndef INC_searchTimerSet_H
