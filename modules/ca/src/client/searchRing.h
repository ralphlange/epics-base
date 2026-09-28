/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 * Search ring (timer wheel) bookkeeping, following the
 * PV Name Resolution specification
 * https://docs.epics-controls.org/en/latest/pv-access/PV-Name-Resolution.html
 *
 * The ring holds unresolved channels in ringSize buckets plus a cursor.
 * Each tick drains the bucket under the cursor: every channel in it is
 * searched for and reinserted n buckets ahead, n being its attempt count
 * (clamped to ringSize), then the cursor advances by one.
 * During an expedited (fast) revolution channels are reinserted into
 * the bucket they were drained from, keeping their backoff state.
 *
 * This class has no timers and does no I/O, it is driven by
 * searchBuckets and can be unit tested standalone.
 * T must derive from tsDLNode<T> and searchRingNode.
 *
 * Author: Ralph Lange
 */

#ifndef INC_searchRing_H
#define INC_searchRing_H

#include <stdexcept>

#include "tsDLList.h"

template < class T > class searchRing;

// per channel bookkeeping of the search ring
class searchRingNode {
public:
    searchRingNode () :
        ringBucket ( notInRing ), ringBackoff ( 0u ) {}
    bool inSearchRing () const { return ringBucket != notInRing; }
    bool awaitingInitialSearch () const { return ringBucket == inInitialList; }
    unsigned searchRingBucket () const { return ringBucket; }
    unsigned searchRingBackoff () const { return ringBackoff; }
private:
    enum { notInRing = 0xffff, inInitialList = 0xfffe };
    unsigned short ringBucket;  // bucket index, or one of the above
    unsigned short ringBackoff; // attempt count = bucket distance
    template < class T > friend class searchRing;
};

template < class T >
class searchRing {
public:
    // see the specification for the rationale behind these values
    enum {
        ringSize = 30u,             // buckets
        cohortSplitThreshold = 100u // entries
    };

    searchRing () : cursorIndex ( 0u ), fastLeft ( 0u ) {}

    // New channel, to be searched for together with other new channels
    void installInitial ( T & chan )
    {
        searchRingNode & node = chan;
        this->initialList.add ( chan );
        node.ringBucket = searchRingNode::inInitialList;
        node.ringBackoff = 0u;
    }

    // Channel to be searched for on the next tick, backoff restarted
    void installAtCursor ( T & chan )
    {
        searchRingNode & node = chan;
        node.ringBackoff = 0u;
        this->insert ( chan, this->cursorIndex );
    }

    void uninstall ( T & chan )
    {
        searchRingNode & node = chan;
        if ( node.ringBucket == searchRingNode::inInitialList ) {
            this->initialList.remove ( chan );
        }
        else if ( node.ringBucket < ringSize ) {
            this->bucket[node.ringBucket].remove ( chan );
        }
        else {
            throw std::runtime_error (
                "uninstalling channel from search ring, but it isn't there" );
        }
        node.ringBucket = searchRingNode::notInRing;
    }

    // Remove any channel (used for shutdown), 0 if empty
    T * get ()
    {
        T * pChan = this->initialList.get ();
        for ( unsigned i = 0u; ! pChan && i < ringSize; i++ ) {
            pChan = this->bucket[i].get ();
        }
        if ( pChan ) {
            searchRingNode & node = *pChan;
            node.ringBucket = searchRingNode::notInRing;
        }
        return pChan;
    }

    // Search for all new channels, then put them into the bucket
    // drained next. searcher(T&) is called for each channel.
    template < class S >
    void drainInitial ( S & searcher )
    {
        while ( T * pChan = this->initialList.get () ) {
            searcher ( *pChan );
            this->insert ( *pChan, this->cursorIndex );
        }
    }

    // Drain the bucket under the cursor and advance the cursor.
    // searcher(T&) is called for each channel.
    template < class S >
    void tick ( S & searcher )
    {
        const bool fast = this->fastLeft > 0u;
        tsDLList < T > & due = this->bucket[this->cursorIndex];

        // Channels may be reinserted into the bucket being drained
        // (added to its tail), so only process the ones present now.
        unsigned nDue = due.count ();
        while ( nDue-- ) {
            T * pChan = due.get ();
            searchRingNode & node = *pChan;
            searcher ( *pChan );

            unsigned target = this->cursorIndex;
            if ( ! fast ) {
                if ( node.ringBackoff < ringSize ) {
                    node.ringBackoff++;
                }
                target = ( this->cursorIndex + node.ringBackoff ) % ringSize;
                // cohort splitting
                unsigned next = ( target + 1u ) % ringSize;
                if ( this->bucket[target].count () >
                        this->bucket[next].count () + cohortSplitThreshold ) {
                    target = next;
                }
            }
            this->insert ( *pChan, target );
        }

        this->cursorIndex = ( this->cursorIndex + 1u ) % ringSize;
        if ( fast ) {
            this->fastLeft--;
        }
    }

    // Start a fast revolution, false if one is already in progress
    bool expedite ()
    {
        if ( this->fastLeft ) {
            return false;
        }
        this->fastLeft = ringSize;
        return true;
    }

    bool expedited () const { return this->fastLeft > 0u; }
    unsigned fastTicksLeft () const { return this->fastLeft; }
    unsigned cursor () const { return this->cursorIndex; }
    unsigned initialCount () const { return this->initialList.count (); }
    unsigned bucketCount ( unsigned i ) const { return this->bucket[i].count (); }
    tsDLIterConst < T > bucketIter ( unsigned i ) const
    {
        return this->bucket[i].firstIter ();
    }
    unsigned count () const
    {
        unsigned total = this->initialList.count ();
        for ( unsigned i = 0u; i < ringSize; i++ ) {
            total += this->bucket[i].count ();
        }
        return total;
    }

private:
    tsDLList < T > initialList;
    tsDLList < T > bucket [ringSize];
    unsigned cursorIndex;   // next bucket to be drained
    unsigned fastLeft;      // ticks left in fast revolution

    void insert ( T & chan, unsigned index )
    {
        searchRingNode & node = chan;
        this->bucket[index].add ( chan );
        node.ringBucket = static_cast < unsigned short > ( index );
    }

    searchRing ( const searchRing & ); // not implemented
    searchRing & operator = ( const searchRing & ); // not implemented
};

#endif // ifndef INC_searchRing_H
