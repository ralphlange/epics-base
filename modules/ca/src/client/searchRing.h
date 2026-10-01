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
 * Each tick moves the channels of the bucket under the cursor to the
 * due list and advances the cursor. Channels leave the due list when
 * they are searched for (sendDue), at the pace the searcher allows,
 * and are reinserted n buckets after the bucket drained last, n being
 * their attempt count (clamped to ringSize). A backlog thus delays the
 * schedule of the channels concerned instead of dropping searches.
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
        ringBucket ( notInRing ), ringOrigin ( notInRing ), ringBackoff ( 0u ) {}
    bool inSearchRing () const { return ringBucket != notInRing; }
    bool awaitingInitialSearch () const
    {
        return ringBucket == inInitialList ||
            ( ringBucket == inDueList && ringOrigin == inInitialList );
    }
    bool searchDue () const { return ringBucket == inDueList; }
    unsigned searchRingBucket () const { return ringBucket; }
    unsigned searchRingBackoff () const { return ringBackoff; }
private:
    enum { notInRing = 0xffff, inInitialList = 0xfffe, inDueList = 0xfffd,
        drainedFast = 0x4000 }; // ringOrigin flag
    unsigned short ringBucket;  // bucket index, or one of the above
    unsigned short ringOrigin;  // while due: bucket (or list) it came from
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
        else if ( node.ringBucket == searchRingNode::inDueList ) {
            this->dueList.remove ( chan );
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
        if ( ! pChan ) {
            pChan = this->dueList.get ();
        }
        for ( unsigned i = 0u; ! pChan && i < ringSize; i++ ) {
            pChan = this->bucket[i].get ();
        }
        if ( pChan ) {
            searchRingNode & node = *pChan;
            node.ringBucket = searchRingNode::notInRing;
        }
        return pChan;
    }

    // New channels become due, to be searched for together
    void makeInitialDue ()
    {
        while ( T * pChan = this->initialList.get () ) {
            this->makeDue ( *pChan, searchRingNode::inInitialList );
        }
    }

    // Tick: the channels of the bucket under the cursor become due,
    // and the cursor advances
    void makeBucketDue ()
    {
        tsDLList < T > & drained = this->bucket[this->cursorIndex];
        const unsigned origin = this->cursorIndex |
            ( this->fastLeft ? unsigned ( searchRingNode::drainedFast ) : 0u );
        while ( T * pChan = drained.get () ) {
            this->makeDue ( *pChan, origin );
        }
        this->cursorIndex = ( this->cursorIndex + 1u ) % ringSize;
        if ( this->fastLeft ) {
            this->fastLeft--;
        }
    }

    // Search for due channels in order, calling searcher(T&) for each
    // and reinserting it into the ring. searcher returns false if it
    // can't search for the channel now (budget exhausted), which stops
    // the loop, leaving that channel first in the due list.
    // Returns true if the due list was emptied.
    template < class S >
    bool sendDue ( S & searcher )
    {
        while ( T * pChan = this->dueList.get () ) {
            if ( ! searcher ( *pChan ) ) {
                this->dueList.push ( *pChan );
                return false;
            }
            searchRingNode & node = *pChan;
            // the bucket drained last
            const unsigned last = ( this->cursorIndex + ringSize - 1u ) % ringSize;
            unsigned target;
            if ( node.ringOrigin == searchRingNode::inInitialList ) {
                // new channel: again on the next tick
                target = this->cursorIndex;
            }
            else if ( node.ringOrigin & searchRingNode::drainedFast ) {
                // fast revolution: same bucket, backoff kept
                target = node.ringOrigin & ~searchRingNode::drainedFast;
            }
            else {
                if ( node.ringBackoff < ringSize ) {
                    node.ringBackoff++;
                }
                target = ( last + node.ringBackoff ) % ringSize;
                // cohort splitting
                unsigned next = ( target + 1u ) % ringSize;
                if ( this->bucket[target].count () >
                        this->bucket[next].count () + cohortSplitThreshold ) {
                    target = next;
                }
            }
            this->insert ( *pChan, target );
        }
        return true;
    }

    // Unpaced use (and unit tests): make due and search for all
    template < class S >
    void drainInitial ( S & searcher )
    {
        this->makeInitialDue ();
        this->sendDue ( searcher );
    }

    template < class S >
    void tick ( S & searcher )
    {
        this->makeBucketDue ();
        this->sendDue ( searcher );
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
    unsigned dueCount () const { return this->dueList.count (); }
    unsigned bucketCount ( unsigned i ) const { return this->bucket[i].count (); }
    tsDLIterConst < T > bucketIter ( unsigned i ) const
    {
        return this->bucket[i].firstIter ();
    }
    unsigned count () const
    {
        unsigned total = this->initialList.count () + this->dueList.count ();
        for ( unsigned i = 0u; i < ringSize; i++ ) {
            total += this->bucket[i].count ();
        }
        return total;
    }

private:
    tsDLList < T > initialList;
    tsDLList < T > dueList;
    tsDLList < T > bucket [ringSize];
    unsigned cursorIndex;   // next bucket to be drained
    unsigned fastLeft;      // ticks left in fast revolution

    void makeDue ( T & chan, unsigned origin )
    {
        searchRingNode & node = chan;
        this->dueList.add ( chan );
        node.ringBucket = searchRingNode::inDueList;
        node.ringOrigin = static_cast < unsigned short > ( origin );
    }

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
