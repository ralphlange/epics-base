/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 * Interface between the UDP circuit (udpiiu) and the algorithm
 * that schedules name resolution (search) requests for unresolved
 * channels.
 *
 * Two implementations exist, selected at run time through the
 * EPICS_CA_SEARCH_ALGORITHM environment variable:
 *
 *  LEGACY  searchTimerSet  - array of exponential backoff timers
 *                            (the algorithm used up to EPICS 7.0.x)
 *  RING    searchBuckets   - timer wheel with linear backoff
 *                            (PV Name Resolution specification)
 *
 * Author: Ralph Lange
 */

#ifndef INC_searchStrategy_H
#define INC_searchStrategy_H

#include "epicsMutex.h"
#include "epicsGuard.h"
#include "epicsTime.h"
#include "epicsTimer.h"

#include "caProto.h"

class nciu;

// services provided by the UDP circuit to a search strategy
class searchStrategyNotify {
public:
    virtual ~searchStrategyNotify () = 0;
    virtual double getRTTE ( epicsGuard < epicsMutex > & ) const = 0;
    virtual void updateRTTE ( epicsGuard < epicsMutex > &, double rtte ) = 0;
    // send the datagram being assembled (if not empty)
    virtual bool datagramFlush (
        epicsGuard < epicsMutex > &,
        const epicsTime & currentTime ) = 0;
    virtual ca_uint32_t datagramSeqNumber (
        epicsGuard < epicsMutex > & ) const = 0;
    // channels found by search whose circuits have not yet confirmed
    // their creation
    virtual unsigned channelsAwaitingConnect (
        epicsGuard < epicsMutex > & ) const = 0;
};

class searchStrategy {
public:
    virtual ~searchStrategy () = 0;
    virtual void start ( epicsGuard < epicsMutex > & ) = 0;
    virtual void shutdown (
        epicsGuard < epicsMutex > & cbGuard,
        epicsGuard < epicsMutex > & guard ) = 0;
    // channel created by the application
    virtual void installNewChannel (
        epicsGuard < epicsMutex > &, nciu & ) = 0;
    // channel that lost its circuit (after the disconnect governor delay)
    virtual void installDisconnectedChannel (
        epicsGuard < epicsMutex > &, nciu & ) = 0;
    virtual void uninstallChan (
        epicsGuard < epicsMutex > &, nciu & ) = 0;
    virtual void uninstallChanDueToSuccessfulSearchResponse (
        epicsGuard < epicsMutex > &, nciu &,
        ca_uint32_t respDatagramSeqNo, bool seqNumberIsValid,
        const epicsTime & currentTime ) = 0;
    // a server has (re)started
    virtual void beaconAnomalyNotify ( epicsGuard < epicsMutex > & ) = 0;
    // the application asks for expedited search
    virtual void hurryUp ( epicsGuard < epicsMutex > & ) = 0;
    virtual const char * name () const = 0;
    virtual void show ( unsigned level ) const = 0;

    // create the strategy selected by EPICS_CA_SEARCH_ALGORITHM
    static searchStrategy * create (
        searchStrategyNotify &, epicsTimerQueue &, epicsMutex & );
    // EPICS_CA_MAX_SEARCH_PERIOD (validated, in seconds)
    static double maxSearchPeriod ();
};

#endif // ifndef INC_searchStrategy_H
