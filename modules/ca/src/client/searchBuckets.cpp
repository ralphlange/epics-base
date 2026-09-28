/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 * Search ring strategy, see searchBuckets.h
 *
 * Author: Ralph Lange
 */

#include <stdexcept>
#include <string> // vxWorks 6.0 requires this include

#include "iocinf.h"
#include "nciu.h"
#include "searchBuckets.h"

const double searchBuckets::tickPeriod = 1.0;
const double searchBuckets::fastTickPeriod = 0.2;
const double searchBuckets::initialDelay = 0.01;
const double searchBuckets::hurryUpHoldoff = 30.0;

searchBuckets::searchBuckets (
    searchStrategyNotify & iiuIn,
    epicsTimerQueue & queueIn,
    epicsMutex & mutexIn ) :
    iiu ( iiuIn ),
    mutex ( mutexIn ),
    initialNotify ( *this ),
    ringTimer ( queueIn.createTimer () ),
    initialTimer ( queueIn.createTimer () ),
    lastHurryUp ( epicsTime::getCurrent () ),
    initialTimerArmed ( false ),
    hurryUpSeen ( false ),
    stopped ( false )
{
}

searchBuckets::~searchBuckets ()
{
    assert ( this->ring.count () == 0 );
    this->ringTimer.destroy ();
    this->initialTimer.destroy ();
}

void searchBuckets::start ( epicsGuard < epicsMutex > & guard )
{
    guard.assertIdenticalMutex ( this->mutex );
    this->ringTimer.start ( *this, tickPeriod );
}

void searchBuckets::shutdown (
    epicsGuard < epicsMutex > & cbGuard,
    epicsGuard < epicsMutex > & guard )
{
    this->stopped = true;
    {
        epicsGuardRelease < epicsMutex > unguard ( guard );
        {
            epicsGuardRelease < epicsMutex > cbUnguard ( cbGuard );
            this->ringTimer.cancel ();
            this->initialTimer.cancel ();
        }
    }

    while ( nciu * pChan = this->ring.get () ) {
        pChan->channelNode::listMember = channelNode::cs_none;
        pChan->serviceShutdownNotify ( cbGuard, guard );
    }
}

void searchBuckets::installNewChannel (
    epicsGuard < epicsMutex > & guard, nciu & chan )
{
    guard.assertIdenticalMutex ( this->mutex );
    this->ring.installInitial ( chan );
    chan.channelNode::listMember = channelNode::cs_searchRing;
    if ( ! this->initialTimerArmed && ! this->stopped ) {
        this->initialTimerArmed = true;
        this->initialTimer.start ( this->initialNotify, initialDelay );
    }
}

// A channel that lost its circuit is searched for on the next tick
void searchBuckets::installDisconnectedChannel (
    epicsGuard < epicsMutex > & guard, nciu & chan )
{
    guard.assertIdenticalMutex ( this->mutex );
    this->ring.installAtCursor ( chan );
    chan.channelNode::listMember = channelNode::cs_searchRing;
}

void searchBuckets::uninstallChan (
    epicsGuard < epicsMutex > & guard, nciu & chan )
{
    guard.assertIdenticalMutex ( this->mutex );
    if ( chan.channelNode::listMember != channelNode::cs_searchRing ) {
        throw std::runtime_error (
            "uninstalling channel from search ring, but channel "
            "state is wrong" );
    }
    this->ring.uninstall ( chan );
    chan.channelNode::listMember = channelNode::cs_none;
}

void searchBuckets::uninstallChanDueToSuccessfulSearchResponse (
    epicsGuard < epicsMutex > & guard, nciu & chan,
    ca_uint32_t /* respDatagramSeqNo */, bool /* seqNumberIsValid */,
    const epicsTime & /* currentTime */ )
{
    // replies are correlated by CID only, no round trip estimation
    this->uninstallChan ( guard, chan );
}

// Search once more for all channels within one fast revolution
void searchBuckets::expedite ( epicsGuard < epicsMutex > & guard )
{
    guard.assertIdenticalMutex ( this->mutex );
    if ( this->stopped || ! this->ring.expedite () ) {
        return;
    }
    debugPrintf ( ( "searchBuckets: expedited search\n" ) );
    this->ringTimer.start ( *this, fastTickPeriod );
}

void searchBuckets::beaconAnomalyNotify ( epicsGuard < epicsMutex > & guard )
{
    this->expedite ( guard );
}

// Application request, ignored within hurryUpHoldoff of the last one
// and while a fast revolution is in progress
void searchBuckets::hurryUp ( epicsGuard < epicsMutex > & guard )
{
    guard.assertIdenticalMutex ( this->mutex );
    epicsTime now = epicsTime::getCurrent ();
    if ( this->hurryUpSeen && now - this->lastHurryUp < hurryUpHoldoff ) {
        return;
    }
    if ( this->stopped || this->ring.expedited () ) {
        return;
    }
    this->hurryUpSeen = true;
    this->lastHurryUp = now;
    this->expedite ( guard );
}

searchBuckets::searcher::searcher (
    searchStrategyNotify & iiuIn, epicsGuard < epicsMutex > & guardIn,
    const epicsTime & currentTimeIn ) :
    iiu ( iiuIn ), guard ( guardIn ), currentTime ( currentTimeIn )
{
}

//
// Put a search request for the channel into the datagram,
// sending the datagram and starting a new one if it is full.
//
void searchBuckets::searcher::operator () ( nciu & chan )
{
    if ( chan.searchMsg ( this->guard ) ) {
        return;
    }
    if ( this->iiu.datagramFlush ( this->guard, this->currentTime ) ) {
        if ( chan.searchMsg ( this->guard ) ) {
            return;
        }
    }
    // name too long to fit into an empty datagram
    debugPrintf ( ( "searchBuckets: unable to send search request\n" ) );
}

epicsTimerNotify::expireStatus searchBuckets::initialTimerNotify::expire (
    const epicsTime & currentTime )
{
    return this->buckets.initialExpire ( currentTime );
}

//
// Search for all newly created channels in shared datagrams
//
epicsTimerNotify::expireStatus searchBuckets::initialExpire (
    const epicsTime & currentTime )
{
    epicsGuard < epicsMutex > guard ( this->mutex );

    this->initialTimerArmed = false;
    if ( this->stopped ) {
        return noRestart;
    }

    searcher search ( this->iiu, guard, currentTime );
    this->ring.drainInitial ( search );
    this->iiu.datagramFlush ( guard, currentTime );

    return noRestart;
}

//
// Drain the bucket under the cursor
//
epicsTimerNotify::expireStatus searchBuckets::expire (
    const epicsTime & currentTime )
{
    epicsGuard < epicsMutex > guard ( this->mutex );

    if ( this->stopped ) {
        return noRestart;
    }

    searcher search ( this->iiu, guard, currentTime );
    this->ring.tick ( search );
    this->iiu.datagramFlush ( guard, currentTime );

    return expireStatus ( restart,
        this->ring.expedited () ? fastTickPeriod : tickPeriod );
}

const char * searchBuckets::name () const
{
    return "RING";
}

void searchBuckets::show ( unsigned level ) const
{
    epicsGuard < epicsMutex > guard ( this->mutex );
    ::printf ( "Search strategy RING with %u buckets, cursor at %u\n",
        unsigned ( searchRing < nciu > :: ringSize ), this->ring.cursor () );
    ::printf ( "\tchannels in ring %u, awaiting initial search %u\n",
        this->ring.count () - this->ring.initialCount (),
        this->ring.initialCount () );
    if ( this->ring.expedited () ) {
        ::printf ( "\texpedited search, %u fast ticks left\n",
            this->ring.fastTicksLeft () );
    }
    if ( level > 0u ) {
        for ( unsigned i = 0u; i < searchRing < nciu > :: ringSize; i++ ) {
            if ( this->ring.bucketCount ( i ) ) {
                ::printf ( "\tbucket %2u: %u channels\n",
                    i, this->ring.bucketCount ( i ) );
            }
            if ( level > 1u ) {
                tsDLIterConst < nciu > pChan = this->ring.bucketIter ( i );
                while ( pChan.valid () ) {
                    pChan->show ( level - 2u );
                    pChan++;
                }
            }
        }
    }
}
