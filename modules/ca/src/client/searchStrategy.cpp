/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 * Run-time selection of the search strategy
 *
 * Author: Ralph Lange
 */

#include <string> // vxWorks 6.0 requires this include

#include "envDefs.h"
#include "epicsMath.h"
#include "epicsString.h"
#include "errlog.h"

#include "searchStrategy.h"
#include "searchTimerSet.h"
#include "searchBuckets.h"

static const double maxSearchPeriodDefault = 5.0 * 60.0; // seconds
static const double maxSearchPeriodLowerLimit = 60.0; // seconds

// EPICS_CA_MAX_SEARCH_PERIOD, validated
double searchStrategy::maxSearchPeriod ()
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

searchStrategyNotify::~searchStrategyNotify () {}

searchStrategy::~searchStrategy () {}

searchStrategy * searchStrategy::create (
    searchStrategyNotify & iiu, epicsTimerQueue & queue, epicsMutex & mutex )
{
    const char * pAlgo = envGetConfigParamPtr ( & EPICS_CA_SEARCH_ALGORITHM );

    if ( pAlgo && epicsStrCaseCmp ( pAlgo, "RING" ) == 0 ) {
        return new searchBuckets ( iiu, queue, mutex );
    }
    if ( pAlgo && epicsStrCaseCmp ( pAlgo, "LEGACY" ) != 0 ) {
        epicsPrintf ( "CAC: unknown %s \"%s\" (valid: LEGACY, RING) - using LEGACY\n",
            EPICS_CA_SEARCH_ALGORITHM.name, pAlgo );
    }
    return new searchTimerSet ( iiu, queue, mutex );
}
