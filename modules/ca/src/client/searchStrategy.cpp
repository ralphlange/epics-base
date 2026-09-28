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
#include "epicsString.h"
#include "errlog.h"

#include "searchStrategy.h"
#include "searchTimerSet.h"
#include "searchBuckets.h"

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
