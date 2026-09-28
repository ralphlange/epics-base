/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 * Selection of the search strategy
 *
 * Author: Ralph Lange
 */

#include <string> // vxWorks 6.0 requires this include

#include "searchStrategy.h"
#include "searchTimerSet.h"

searchStrategyNotify::~searchStrategyNotify () {}

searchStrategy::~searchStrategy () {}

searchStrategy * searchStrategy::create (
    searchStrategyNotify & iiu, epicsTimerQueue & queue, epicsMutex & mutex )
{
    return new searchTimerSet ( iiu, queue, mutex );
}
