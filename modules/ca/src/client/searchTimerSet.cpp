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
 * Legacy search strategy (factored out of udpiiu, original author: Jeff Hill)
 */

#include <string> // vxWorks 6.0 requires this include

#include "envDefs.h"
#include "epicsMath.h"
#include "errlog.h"

#include "iocinf.h"
#include "nciu.h"
#include "udpiiu.h"
#include "searchTimerSet.h"

static const double maxSearchPeriodDefault = 5.0 * 60.0; // seconds
static const double maxSearchPeriodLowerLimit = 60.0; // seconds
static const double beaconAnomalySearchPeriod = 5.0; // seconds

static
double getMaxPeriod()
{
    double maxPeriod = maxSearchPeriodDefault;

    if ( envGetConfigParamPtr ( & EPICS_CA_MAX_SEARCH_PERIOD ) ) {
        long longStatus = envGetDoubleConfigParam (
            & EPICS_CA_MAX_SEARCH_PERIOD, & maxPeriod );
        if ( ! longStatus && finite ( maxPeriod ) && maxPeriod > 0.0 ) {
            if ( maxPeriod < maxSearchPeriodLowerLimit ) {
                epicsPrintf ( "\"%s\" out of range (low)\n",
                                EPICS_CA_MAX_SEARCH_PERIOD.name );
                maxPeriod = maxSearchPeriodLowerLimit;
                epicsPrintf ( "Setting \"%s\" = %f seconds\n",
                    EPICS_CA_MAX_SEARCH_PERIOD.name, maxPeriod );
            }
        }
        else {
            /* Reset to default on parse error or out of range value */
            maxPeriod = maxSearchPeriodDefault;
            epicsPrintf ( "EPICS \"%s\" was not a positive real number\n",
                            EPICS_CA_MAX_SEARCH_PERIOD.name );
            epicsPrintf ( "Setting \"%s\" = %f seconds\n",
                EPICS_CA_MAX_SEARCH_PERIOD.name, maxPeriod );
        }
    }

    return maxPeriod;
}

static
unsigned getNTimers(double maxPeriod)
{
    unsigned nTimers = static_cast < unsigned > ( 1.0 + log ( maxPeriod / minRoundTripEstimate ) / log ( 2.0 ) );

    if ( nTimers > channelNode::getMaxSearchTimerCount () ) {
        nTimers = channelNode::getMaxSearchTimerCount ();
        epicsPrintf ( "\"%s\" out of range (high)\n",
                        EPICS_CA_MAX_SEARCH_PERIOD.name );
        epicsPrintf ( "Setting \"%s\" = %f seconds\n",
            EPICS_CA_MAX_SEARCH_PERIOD.name,
            (1<<(nTimers-1)) * minRoundTripEstimate );
    }

    return nTimers;
}

searchTimerSet::searchTimerSet (
    searchStrategyNotify & iiuIn,
    epicsTimerQueue & timerQueue,
    epicsMutex & mutex ) :
    iiu ( iiuIn ),
    maxPeriod ( getMaxPeriod () ),
    nTimers ( getNTimers ( maxPeriod ) ),
    beaconAnomalyTimerIndex ( 0 ),
    ppSearchTmr ( new searchTimer * [nTimers] )
{
    double powerOfTwo = log ( beaconAnomalySearchPeriod / minRoundTripEstimate ) / log ( 2.0 );
    this->beaconAnomalyTimerIndex = static_cast < unsigned > ( powerOfTwo + 1.0 );
    if ( this->beaconAnomalyTimerIndex >= this->nTimers ) {
        this->beaconAnomalyTimerIndex = this->nTimers - 1;
    }

    for ( unsigned i = 0; i < this->nTimers; i++ ) {
        this->ppSearchTmr[i] =
            new searchTimer ( *this, timerQueue, i, mutex,
                i > this->beaconAnomalyTimerIndex, this->maxPeriod );
    }
}

searchTimerSet::~searchTimerSet ()
{
    for ( unsigned i = 0; i < this->nTimers; i++ ) {
        delete this->ppSearchTmr[i];
    }
    delete [] this->ppSearchTmr;
}

void searchTimerSet::start ( epicsGuard < epicsMutex > & guard )
{
    for ( unsigned i = 0; i < this->nTimers; i++ ) {
        this->ppSearchTmr[i]->start ( guard );
    }
}

void searchTimerSet::shutdown (
    epicsGuard < epicsMutex > & cbGuard,
    epicsGuard < epicsMutex > & guard )
{
    for ( unsigned i = 0; i < this->nTimers; i++ ) {
        this->ppSearchTmr[i]->shutdown ( cbGuard, guard );
    }
}

void searchTimerSet::installNewChannel (
    epicsGuard < epicsMutex > & guard, nciu & chan )
{
    this->ppSearchTmr[0]->installChannel ( guard, chan );
}

void searchTimerSet::installDisconnectedChannel (
    epicsGuard < epicsMutex > & guard, nciu & chan )
{
    this->ppSearchTmr[0]->installChannel ( guard, chan );
}

void searchTimerSet::uninstallChan (
    epicsGuard < epicsMutex > & guard, nciu & chan )
{
    this->ppSearchTmr[ chan.getSearchTimerIndex ( guard ) ]->
        uninstallChan ( guard, chan );
}

void searchTimerSet::uninstallChanDueToSuccessfulSearchResponse (
    epicsGuard < epicsMutex > & guard, nciu & chan,
    ca_uint32_t respDatagramSeqNo, bool seqNumberIsValid,
    const epicsTime & currentTime )
{
    this->ppSearchTmr[ chan.getSearchTimerIndex ( guard ) ]->
        uninstallChanDueToSuccessfulSearchResponse (
            guard, chan, respDatagramSeqNo,
            seqNumberIsValid, currentTime );
}

void searchTimerSet::beaconAnomalyNotify (
    epicsGuard < epicsMutex > & guard )
{
    for ( unsigned i = this->beaconAnomalyTimerIndex+1u;
            i < this->nTimers; i++ ) {
        this->ppSearchTmr[i]->moveChannels ( guard,
            *this->ppSearchTmr[this->beaconAnomalyTimerIndex] );
    }
}

void searchTimerSet::hurryUp (
    epicsGuard < epicsMutex > & guard )
{
    this->beaconAnomalyNotify ( guard );
}

const char * searchTimerSet::name () const
{
    return "LEGACY";
}

void searchTimerSet::show ( unsigned level ) const
{
    ::printf ( "Search strategy LEGACY with %u timers, max period %f sec\n",
        this->nTimers, this->maxPeriod );
    for ( unsigned i = 0; i < this->nTimers; i++ ) {
        this->ppSearchTmr[i]->show ( level );
    }
}

void searchTimerSet::noSearchRespNotify (
    epicsGuard < epicsMutex > & guard, nciu & chan, unsigned index )
{
    const unsigned nTimersMinusOne = this->nTimers - 1;
    if ( index < nTimersMinusOne ) {
        index++;
    }
    else {
        index = nTimersMinusOne;
    }
    this->ppSearchTmr[index]->installChannel ( guard, chan );
}

void searchTimerSet::boostChannel (
    epicsGuard < epicsMutex > & guard, nciu & chan )
{
    this->ppSearchTmr[this->beaconAnomalyTimerIndex]->
            installChannel ( guard, chan );
}

double searchTimerSet::getRTTE ( epicsGuard < epicsMutex > & guard ) const
{
    return this->iiu.getRTTE ( guard );
}

void searchTimerSet::updateRTTE ( epicsGuard < epicsMutex > & guard, double rtte )
{
    this->iiu.updateRTTE ( guard, rtte );
}

bool searchTimerSet::datagramFlush (
    epicsGuard < epicsMutex > & guard, const epicsTime & currentTime )
{
    return this->iiu.datagramFlush ( guard, currentTime );
}

ca_uint32_t searchTimerSet::datagramSeqNumber (
    epicsGuard < epicsMutex > & guard ) const
{
    return this->iiu.datagramSeqNumber ( guard );
}

unsigned searchTimerSet::channelsAwaitingConnect (
    epicsGuard < epicsMutex > & guard ) const
{
    return this->iiu.channelsAwaitingConnect ( guard );
}
