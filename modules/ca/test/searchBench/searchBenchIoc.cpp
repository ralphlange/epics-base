/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 * Simulated CA servers for the CA search benchmark (Linux only)
 *
 * Simulates n IOCs, IOC k serving the PVs "sb<k>:0" ... "sb<k>:<p-1>".
 * Each IOC has its own loopback address 127.0.x.y (x.y = 1+k/254, 1+k%254):
 * - it receives search requests broadcast to 127.255.255.255:<port>
 *   and replies from its own address (optionally delayed),
 * - it accepts TCP connections on its own address:<port> and serves
 *   channel creation (just enough of the protocol for a client to connect),
 * - it sends beacons to the CA repeater on 127.0.0.1:<port+1>,
 *   starting fast and backing off like RSRV.
 * A small IOC is simulated by a bounded queue for incoming datagrams
 * that is served at a limited rate, dropping datagrams when full;
 * serving a datagram takes a fixed time plus a time per name.
 * IOCs can start late and be rebooted (down for some time) following
 * a timeline given on the command line.
 *
 * In gateway mode (-G) the process simulates one CA gateway instead,
 * serving the PVs of its upstream side, which is a real CA client
 * context configured by the usual EPICS_CA_... variables. As the
 * CA gateway, it answers a search immediately only for PVs connected
 * upstream. For an unknown PV it creates an upstream channel and
 * holds the reply back (asynchronous pvExistTest) until the channel
 * connects. A PV still not connected after the connect timeout is
 * dead: pending replies are discarded and searches are not answered
 * until it connects (the upstream channel keeps searching) or is
 * forgotten after the dead timeout.
 *
 * A passive observer (always up, never replying) records the search
 * load on the loopback "network", independent of the IOCs' state.
 *
 * Output (stdout, parsed by searchBench.pl) at the end:
 *   RATE <sec> <datagrams> <names>  search load per second (observer)
 *   STAT <key> <value>              totals
 *
 * Author: Ralph Lange
 */

#include <algorithm>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include "cadef.h"
#include "epicsGetopt.h"
#include "caProto.h"

#define CA_MINOR_PROTOCOL_REVISION 13
#define DBR_DOUBLE_TYPE 6
#define MAX_REPLY_DGRAM MAX_UDP_SEND  /* as RSRV */
#define BEACON_MIN_PERIOD 0.02
#define BEACON_MAX_PERIOD 15.0

namespace {

struct config {
    unsigned nIocs;
    unsigned nPvs;
    unsigned port;
    unsigned repeaterPort;
    double replyDelay;      // s
    unsigned queueSize;     // datagrams, 0 = unlimited
    double serviceRate;     // datagrams/s, 0 = unlimited
    double nameRate;        // names/s, 0 = unlimited
    unsigned smallFirst;    // -d -Q -R -N apply to these IOCs only
    unsigned smallLast;
    unsigned smallStep;
    double offset;          // time base starts this long after program start
    double runTime;         // s after time base start
    bool beacons;
    bool gateway;
    const char * address;   // own address (gateway), 0 = by index
    double connectTimeout;  // gateway, s
    double deadTimeout;     // gateway, s
};

config cfg;
double tStart;              // program start (monotonic)

double now ()
{
    struct timespec ts;
    clock_gettime ( CLOCK_MONOTONIC, &ts );
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

// time relative to the time base
double tRel ()
{
    return now () - tStart - cfg.offset;
}

void die ( const char * what )
{
    perror ( what );
    exit ( 1 );
}

void setNonBlocking ( int fd )
{
    int flags = fcntl ( fd, F_GETFL, 0 );
    fcntl ( fd, F_SETFL, flags | O_NONBLOCK );
}

void putHdr ( std::string & buf, unsigned cmmd, unsigned postsize,
    unsigned dataType, unsigned count, unsigned cid, unsigned available )
{
    caHdr h;
    h.m_cmmd = htons ( cmmd );
    h.m_postsize = htons ( postsize );
    h.m_dataType = htons ( dataType );
    h.m_count = htons ( count );
    h.m_cid = htonl ( cid );
    h.m_available = htonl ( available );
    buf.append ( reinterpret_cast < const char * > ( &h ), sizeof ( h ) );
}

struct datagram {
    double due;
    sockaddr_in addr;
    std::string data;
    unsigned names;
};

struct connection {
    int fd;
    std::string in;
    std::string out;
};

struct stats {
    stats () : dgrams ( 0 ), names ( 0 ), dropped ( 0 ), replies ( 0 ),
        creates ( 0 ), conns ( 0 ) {}
    unsigned long dgrams, names, dropped, replies, creates, conns;
    std::vector < unsigned long > rateDg, rateNames;
};


// a search reply held back until the PV connects upstream
struct pendingReply {
    sockaddr_in addr;
    unsigned seq, seqValid;
    unsigned cid;
};

// a PV known to the gateway
struct gwPv {
    enum state_t { connecting, connected, dead };
    state_t state;
    double since;           // of the state
    chid ch;
    std::string name;
    std::vector < pendingReply > pending;
};

// the gateway's PV cache and upstream side
class gateway {
public:
    gateway () : ctx ( 0 ), udpTx ( -1 ), created ( 0u ), immediate ( 0u ),
        asyncReplies ( 0u ), discarded ( 0u ), timedOut ( 0u ),
        connectedLate ( 0u ), forgotten ( 0u ), nextHousekeeping ( 0.0 )
    {
        pthread_mutex_init ( &this->lock, 0 );
    }
    void init ();
    void attach () { ca_attach_context ( this->ctx ); }
    void setSocket ( int fd ) { this->udpTx = fd; }
    bool search ( const std::string & name, const sockaddr_in & from,
        unsigned seq, unsigned seqValid, unsigned cid );
    bool isConnected ( const std::string & name );
    void createChannels ();
    void housekeeping ();
    void report ();
private:
    pthread_mutex_t lock;
    std::map < std::string, gwPv * > pvs;
    std::vector < gwPv * > toCreate;    // server thread only
    ca_client_context * ctx;
    int udpTx;
    unsigned long created, immediate, asyncReplies, discarded,
        timedOut, connectedLate, forgotten;
    double nextHousekeeping;
    static void connectionHandler ( struct connection_handler_args );
    void connection ( gwPv & pv, bool up );
    void sendReply ( const pendingReply & );
};

gateway gw;

class ioc {
public:
    ioc ( unsigned index );
    bool isSmall () const
    {
        return this->index >= cfg.smallFirst && this->index <= cfg.smallLast &&
            ( this->index - cfg.smallFirst ) % cfg.smallStep == 0u;
    }
    void requestUp () { __sync_lock_test_and_set ( &this->wantUp, 1 ); }
    void requestDown () { __sync_lock_test_and_set ( &this->wantUp, 0 ); }
    void stop () { __sync_lock_test_and_set ( &this->stopFlag, 1 ); }
    void startThread ();
    void join () { pthread_join ( this->thread, 0 ); }
    stats st;

private:
    unsigned index;
    in_addr addr;
    int wantUp;
    int stopFlag;
    bool up;
    int udpRx, udpTx, tcpListen;
    std::vector < connection > conns;
    std::deque < datagram > rxQueue;     // received, waiting for service
    std::deque < datagram > txQueue;     // replies, waiting for their due time
    double serviceEnd;      // of the datagram in service
    bool inService;         // first datagram of rxQueue
    double nextBeacon, beaconPeriod;
    unsigned beaconsSent;
    unsigned nextSid;
    pthread_t thread;

    static void * threadEntry ( void * );
    void run ();
    void goUp ();
    void goDown ();
    void receiveDatagrams ();
    void serviceDatagram ( const datagram & );
    void sendReplies ();
    void sendBeacon ();
    void acceptConnections ();
    bool serviceConnection ( connection & );
    unsigned count ( const std::string & data, bool dropped );
    bool hosts ( const char * name, size_t len ) const;
};

ioc::ioc ( unsigned indexIn ) :
    index ( indexIn ), wantUp ( 0 ), stopFlag ( 0 ), up ( false ),
    udpRx ( -1 ), udpTx ( -1 ), tcpListen ( -1 ),
    serviceEnd ( 0.0 ), inService ( false ), nextBeacon ( 0.0 ), beaconPeriod ( 0.0 ),
    beaconsSent ( 0u ), nextSid ( 1u )
{
    char buf[32];
    sprintf ( buf, "127.0.%u.%u", 1u + indexIn / 254u, 1u + indexIn % 254u );
    if ( inet_pton ( AF_INET, cfg.address ? cfg.address : buf, &this->addr ) != 1 ) {
        fprintf ( stderr, "bad address\n" );
        exit ( 1 );
    }
    size_t nSec = size_t ( cfg.runTime ) + 2u;
    this->st.rateDg.resize ( nSec );
    this->st.rateNames.resize ( nSec );
}

void ioc::startThread ()
{
    if ( pthread_create ( &this->thread, 0, threadEntry, this ) ) {
        die ( "pthread_create" );
    }
}

void * ioc::threadEntry ( void * p )
{
    static_cast < ioc * > ( p )->run ();
    return 0;
}

bool ioc::hosts ( const char * name, size_t len ) const
{
    // "sb<ioc>:<pv>"
    if ( len < 4 || name[0] != 's' || name[1] != 'b' ) {
        return false;
    }
    unsigned k = 0, i = 0;
    size_t pos = 2;
    if ( name[pos] < '0' || name[pos] > '9' ) {
        return false;
    }
    while ( pos < len && name[pos] >= '0' && name[pos] <= '9' ) {
        k = k * 10u + unsigned ( name[pos++] - '0' );
    }
    if ( pos >= len || name[pos++] != ':' || pos >= len ) {
        return false;
    }
    while ( pos < len && name[pos] >= '0' && name[pos] <= '9' ) {
        i = i * 10u + unsigned ( name[pos++] - '0' );
    }
    if ( pos < len && name[pos] != '\0' ) {
        return false;
    }
    return k == this->index && i < cfg.nPvs;
}

void ioc::goUp ()
{
    sockaddr_in sa;
    int one = 1;

    this->udpRx = socket ( AF_INET, SOCK_DGRAM, 0 );
    if ( this->udpRx < 0 ) die ( "socket" );
    setsockopt ( this->udpRx, SOL_SOCKET, SO_REUSEADDR, &one, sizeof ( one ) );
    int rcvBuf = 1 << 20;
    setsockopt ( this->udpRx, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof ( rcvBuf ) );
    memset ( &sa, 0, sizeof ( sa ) );
    sa.sin_family = AF_INET;
    sa.sin_port = htons ( cfg.port );
    sa.sin_addr.s_addr = htonl ( 0x7fffffff ); // 127.255.255.255
    if ( bind ( this->udpRx, ( sockaddr * ) &sa, sizeof ( sa ) ) ) die ( "bind udp rx" );
    setNonBlocking ( this->udpRx );

    this->udpTx = socket ( AF_INET, SOCK_DGRAM, 0 );
    if ( this->udpTx < 0 ) die ( "socket" );
    sa.sin_addr = this->addr;
    sa.sin_port = 0;
    if ( bind ( this->udpTx, ( sockaddr * ) &sa, sizeof ( sa ) ) ) die ( "bind udp tx" );
    if ( cfg.gateway ) {
        gw.setSocket ( this->udpTx );
    }

    this->tcpListen = socket ( AF_INET, SOCK_STREAM, 0 );
    if ( this->tcpListen < 0 ) die ( "socket" );
    setsockopt ( this->tcpListen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof ( one ) );
    sa.sin_port = htons ( cfg.port );
    if ( bind ( this->tcpListen, ( sockaddr * ) &sa, sizeof ( sa ) ) ) die ( "bind tcp" );
    if ( listen ( this->tcpListen, 16 ) ) die ( "listen" );
    setNonBlocking ( this->tcpListen );

    this->beaconsSent = 0u;
    this->beaconPeriod = BEACON_MIN_PERIOD;
    this->nextBeacon = now ();
    this->inService = false;
    this->up = true;
}

// like a crash: all sockets closed, all state lost
void ioc::goDown ()
{
    close ( this->udpRx );
    close ( this->udpTx );
    close ( this->tcpListen );
    for ( size_t i = 0; i < this->conns.size (); i++ ) {
        close ( this->conns[i].fd );
    }
    this->conns.clear ();
    this->rxQueue.clear ();
    this->txQueue.clear ();
    this->inService = false;
    this->up = false;
}

// count the search requests of a datagram as received load
unsigned countLoad ( stats & st, const char * data, size_t size )
{
    double t = tRel ();
    unsigned long names = 0;
    size_t pos = 0;
    while ( pos + sizeof ( caHdr ) <= size ) {
        const caHdr * h = reinterpret_cast < const caHdr * > ( data + pos );
        if ( ntohs ( h->m_cmmd ) == CA_PROTO_SEARCH ) {
            names++;
        }
        pos += sizeof ( caHdr ) + ntohs ( h->m_postsize );
    }
    st.dgrams++;
    st.names += names;
    if ( t >= 0.0 && size_t ( t ) < st.rateDg.size () ) {
        st.rateDg[size_t ( t )]++;
        st.rateNames[size_t ( t )] += names;
    }
    return unsigned ( names );
}

unsigned ioc::count ( const std::string & data, bool dropped )
{
    unsigned names = countLoad ( this->st, data.data (), data.size () );
    if ( dropped ) {
        this->st.dropped++;
    }
    return names;
}

void ioc::receiveDatagrams ()
{
    char buf[MAX_UDP_RECV];
    while ( true ) {
        datagram dg;
        socklen_t len = sizeof ( dg.addr );
        ssize_t n = recvfrom ( this->udpRx, buf, sizeof ( buf ), 0,
            ( sockaddr * ) &dg.addr, &len );
        if ( n < 0 ) {
            break;
        }
        dg.data.assign ( buf, n );
        // the datagram in service is no longer queued
        size_t queued = this->rxQueue.size () - ( this->inService ? 1u : 0u );
        bool full = this->isSmall () && cfg.queueSize && queued >= cfg.queueSize;
        dg.names = this->count ( dg.data, full );
        if ( ! full ) {
            this->rxQueue.push_back ( dg );
        }
    }
}

// process a search datagram like RSRV: reply only for names we have
void ioc::serviceDatagram ( const datagram & in )
{
    std::string reply;
    unsigned seq = 0u, seqValid = 0u;
    size_t pos = 0;
    const std::string & d = in.data;

    while ( pos + sizeof ( caHdr ) <= d.size () ) {
        const caHdr * h = reinterpret_cast < const caHdr * > ( d.data () + pos );
        unsigned postsize = ntohs ( h->m_postsize );
        const char * payload = d.data () + pos + sizeof ( caHdr );
        if ( pos + sizeof ( caHdr ) + postsize > d.size () ) {
            break;
        }
        switch ( ntohs ( h->m_cmmd ) ) {
        case CA_PROTO_VERSION:
            seq = ntohl ( h->m_cid );
            seqValid = ntohs ( h->m_dataType ) & sequenceNoIsValid;
            break;
        case CA_PROTO_SEARCH:
            if ( cfg.gateway ?
                    gw.search ( std::string ( payload, strnlen ( payload, postsize ) ),
                        in.addr, seq, seqValid, ntohl ( h->m_available ) ) :
                    this->hosts ( payload, strnlen ( payload, postsize ) ) ) {
                if ( reply.size () + 2 * sizeof ( caHdr ) + 8u > MAX_REPLY_DGRAM ) {
                    datagram out = { now () + ( this->isSmall () ? cfg.replyDelay : 0.0 ), in.addr, reply, 0u };
                    this->txQueue.push_back ( out );
                    reply.clear ();
                }
                if ( reply.empty () ) {
                    putHdr ( reply, CA_PROTO_VERSION, 0, seqValid,
                        CA_MINOR_PROTOCOL_REVISION, seq, 0 );
                }
                // server address ~0: use the reply's source address
                putHdr ( reply, CA_PROTO_SEARCH, 8, cfg.port, 0,
                    0xffffffffu, ntohl ( h->m_available ) );
                char minor[8] = { 0 };
                ca_uint16_t v = htons ( CA_MINOR_PROTOCOL_REVISION );
                memcpy ( minor, &v, sizeof ( v ) );
                reply.append ( minor, sizeof ( minor ) );
            }
            break;
        default:
            break;
        }
        pos += sizeof ( caHdr ) + postsize;
    }
    if ( ! reply.empty () ) {
        datagram out = { now () + ( this->isSmall () ? cfg.replyDelay : 0.0 ), in.addr, reply, 0u };
        this->txQueue.push_back ( out );
    }
}

void ioc::sendReplies ()
{
    double t = now ();
    while ( ! this->txQueue.empty () && this->txQueue.front ().due <= t ) {
        const datagram & dg = this->txQueue.front ();
        sendto ( this->udpTx, dg.data.data (), dg.data.size (), 0,
            ( const sockaddr * ) &dg.addr, sizeof ( dg.addr ) );
        this->st.replies++;
        this->txQueue.pop_front ();
    }
}

void ioc::sendBeacon ()
{
    // like RSRV: the first two beacons both carry counter 0,
    // m_available 0 is replaced with the source address by the repeater
    std::string msg;
    unsigned counter = this->beaconsSent ? this->beaconsSent - 1u : 0u;
    putHdr ( msg, CA_PROTO_RSRV_IS_UP, 0, CA_MINOR_PROTOCOL_REVISION,
        cfg.port, counter, 0 );
    this->beaconsSent++;
    sockaddr_in rep;
    memset ( &rep, 0, sizeof ( rep ) );
    rep.sin_family = AF_INET;
    rep.sin_port = htons ( cfg.repeaterPort );
    rep.sin_addr.s_addr = htonl ( INADDR_LOOPBACK );
    sendto ( this->udpTx, msg.data (), msg.size (), 0,
        ( const sockaddr * ) &rep, sizeof ( rep ) );
    this->nextBeacon += this->beaconPeriod;
    this->beaconPeriod *= 2.0;
    if ( this->beaconPeriod > BEACON_MAX_PERIOD ) {
        this->beaconPeriod = BEACON_MAX_PERIOD;
    }
}

void ioc::acceptConnections ()
{
    while ( true ) {
        int fd = accept ( this->tcpListen, 0, 0 );
        if ( fd < 0 ) {
            break;
        }
        int one = 1;
        setsockopt ( fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof ( one ) );
        setNonBlocking ( fd );
        connection c;
        c.fd = fd;
        // like RSRV: announce the server's minor version at connect
        putHdr ( c.out, CA_PROTO_VERSION, 0, 0, CA_MINOR_PROTOCOL_REVISION, 0, 0 );
        this->conns.push_back ( c );
        this->st.conns++;
    }
}

// false if the connection was closed
bool ioc::serviceConnection ( connection & c )
{
    char buf[65536];
    while ( true ) {
        ssize_t n = recv ( c.fd, buf, sizeof ( buf ), 0 );
        if ( n == 0 ) {
            return false;
        }
        if ( n < 0 ) {
            if ( errno == EAGAIN || errno == EWOULDBLOCK ) {
                break;
            }
            return false;
        }
        c.in.append ( buf, n );
    }

    size_t pos = 0;
    while ( pos + sizeof ( caHdr ) <= c.in.size () ) {
        const caHdr * h = reinterpret_cast < const caHdr * > ( c.in.data () + pos );
        size_t hdrSize = sizeof ( caHdr );
        size_t postsize = ntohs ( h->m_postsize );
        if ( postsize == 0xffff ) {
            // large array extended header
            if ( pos + hdrSize + 8u > c.in.size () ) {
                break;
            }
            ca_uint32_t ext;
            memcpy ( &ext, c.in.data () + pos + hdrSize, sizeof ( ext ) );
            postsize = ntohl ( ext );
            hdrSize += 8u;
        }
        if ( pos + hdrSize + postsize > c.in.size () ) {
            break;
        }
        const char * payload = c.in.data () + pos + hdrSize;
        unsigned cid = ntohl ( h->m_cid );
        unsigned available = ntohl ( h->m_available );

        switch ( ntohs ( h->m_cmmd ) ) {
        case CA_PROTO_CREATE_CHAN:
            if ( cfg.gateway ?
                    gw.isConnected ( std::string ( payload, strnlen ( payload, postsize ) ) ) :
                    this->hosts ( payload, strnlen ( payload, postsize ) ) ) {
                putHdr ( c.out, CA_PROTO_ACCESS_RIGHTS, 0, 0, 0, cid,
                    CA_PROTO_ACCESS_RIGHT_READ | CA_PROTO_ACCESS_RIGHT_WRITE );
                putHdr ( c.out, CA_PROTO_CREATE_CHAN, 0, DBR_DOUBLE_TYPE, 1,
                    cid, this->nextSid++ );
                this->st.creates++;
            }
            else {
                putHdr ( c.out, CA_PROTO_CREATE_CH_FAIL, 0, 0, 0, cid, 0 );
            }
            break;
        case CA_PROTO_ECHO:
            // echoed unchanged
            c.out.append ( c.in.data () + pos, hdrSize + postsize );
            break;
        case CA_PROTO_CLEAR_CHANNEL:
            putHdr ( c.out, CA_PROTO_CLEAR_CHANNEL, 0, 0, 0, cid, available );
            break;
        default:
            // HOST_NAME, CLIENT_NAME, EVENTS_OFF/ON, READ_SYNC, ...
            break;
        }
        pos += hdrSize + postsize;
    }
    c.in.erase ( 0, pos );

    while ( ! c.out.empty () ) {
        ssize_t n = send ( c.fd, c.out.data (), c.out.size (), MSG_NOSIGNAL );
        if ( n < 0 ) {
            if ( errno == EAGAIN || errno == EWOULDBLOCK ) {
                break;
            }
            return false;
        }
        c.out.erase ( 0, n );
    }
    return true;
}

void ioc::run ()
{
    std::vector < pollfd > fds;
    if ( cfg.gateway ) {
        gw.attach ();
    }
    while ( ! __sync_fetch_and_add ( &this->stopFlag, 0 ) ) {
        bool want = __sync_fetch_and_add ( &this->wantUp, 0 ) != 0;
        if ( want && ! this->up ) {
            this->goUp ();
        }
        else if ( ! want && this->up ) {
            this->goDown ();
        }
        if ( ! this->up ) {
            usleep ( 2000 );
            continue;
        }

        double t = now ();
        double timeout = 0.005;
        if ( cfg.beacons ) {
            if ( t >= this->nextBeacon ) {
                this->sendBeacon ();
            }
            timeout = std::min ( timeout, this->nextBeacon - t );
        }
        // serve datagrams one at a time, replying when done
        while ( ! this->rxQueue.empty () ) {
            if ( ! this->inService ) {
                double cost = 0.0;
                if ( this->isSmall () && cfg.serviceRate > 0.0 ) {
                    cost += 1.0 / cfg.serviceRate;
                }
                if ( this->isSmall () && cfg.nameRate > 0.0 ) {
                    cost += this->rxQueue.front ().names / cfg.nameRate;
                }
                this->serviceEnd = std::max ( this->serviceEnd, t - cost ) + cost;
                this->inService = true;
            }
            if ( t < this->serviceEnd ) {
                timeout = std::min ( timeout, this->serviceEnd - t );
                break;
            }
            this->serviceDatagram ( this->rxQueue.front () );
            this->rxQueue.pop_front ();
            this->inService = false;
        }
        if ( cfg.gateway ) {
            gw.createChannels ();
            gw.housekeeping ();
        }
        this->sendReplies ();
        if ( ! this->txQueue.empty () ) {
            timeout = std::min ( timeout, this->txQueue.front ().due - t );
        }

        fds.clear ();
        pollfd p;
        p.events = POLLIN;
        p.revents = 0;
        p.fd = this->udpRx;
        fds.push_back ( p );
        p.fd = this->tcpListen;
        fds.push_back ( p );
        for ( size_t i = 0; i < this->conns.size (); i++ ) {
            p.fd = this->conns[i].fd;
            p.events = POLLIN | ( this->conns[i].out.empty () ? 0 : POLLOUT );
            fds.push_back ( p );
        }
        int ms = timeout > 0.0 ? int ( timeout * 1000.0 ) : 0;
        if ( poll ( &fds[0], fds.size (), ms ) < 0 && errno != EINTR ) {
            die ( "poll" );
        }
        if ( fds[0].revents & POLLIN ) {
            this->receiveDatagrams ();
        }
        if ( fds[1].revents & POLLIN ) {
            this->acceptConnections ();
        }
        for ( size_t i = this->conns.size (); i-- > 0; ) {
            if ( fds[2 + i].revents &&
                    ! this->serviceConnection ( this->conns[i] ) ) {
                close ( this->conns[i].fd );
                this->conns.erase ( this->conns.begin () + i );
            }
        }
    }
    if ( this->up ) {
        this->goDown ();
    }
}

void gateway::init ()
{
    if ( ca_context_create ( ca_enable_preemptive_callback ) != ECA_NORMAL ) {
        fprintf ( stderr, "ca_context_create failed\n" );
        exit ( 1 );
    }
    this->ctx = ca_current_context ();
}

// a search request: true to reply now, else the reply (if any) is sent
// when the PV connects upstream
bool gateway::search ( const std::string & name, const sockaddr_in & from,
    unsigned seq, unsigned seqValid, unsigned cid )
{
    pthread_mutex_lock ( &this->lock );
    std::map < std::string, gwPv * >::iterator it = this->pvs.find ( name );
    gwPv * pv;
    if ( it == this->pvs.end () ) {
        pv = new gwPv;
        pv->state = gwPv::connecting;
        pv->since = now ();
        pv->ch = 0;
        pv->name = name;
        this->pvs[name] = pv;
        this->toCreate.push_back ( pv );
    }
    else {
        pv = it->second;
    }
    bool replyNow = false;
    if ( pv->state == gwPv::connected ) {
        replyNow = true;
        this->immediate++;
    }
    else if ( pv->state == gwPv::connecting ) {
        pendingReply r = { from, seq, seqValid, cid };
        pv->pending.push_back ( r );
    }
    pthread_mutex_unlock ( &this->lock );
    return replyNow;
}

bool gateway::isConnected ( const std::string & name )
{
    pthread_mutex_lock ( &this->lock );
    std::map < std::string, gwPv * >::iterator it = this->pvs.find ( name );
    bool conn = it != this->pvs.end () && it->second->state == gwPv::connected;
    pthread_mutex_unlock ( &this->lock );
    return conn;
}

// create the upstream channels of new PVs (not holding the lock:
// connection callbacks take it)
void gateway::createChannels ()
{
    for ( size_t i = 0; i < this->toCreate.size (); i++ ) {
        gwPv * pv = this->toCreate[i];
        chid ch;
        if ( ca_create_channel ( pv->name.c_str (), connectionHandler, pv,
                CA_PRIORITY_DEFAULT, &ch ) != ECA_NORMAL ) {
            fprintf ( stderr, "ca_create_channel failed\n" );
            exit ( 1 );
        }
        pthread_mutex_lock ( &this->lock );
        pv->ch = ch;
        pthread_mutex_unlock ( &this->lock );
        this->created++;
    }
    if ( ! this->toCreate.empty () ) {
        ca_flush_io ();
    }
    this->toCreate.clear ();
}

void gateway::connectionHandler ( struct connection_handler_args args )
{
    gw.connection ( * static_cast < gwPv * > ( ca_puser ( args.chid ) ),
        args.op == CA_OP_CONN_UP );
}

void gateway::connection ( gwPv & pv, bool up )
{
    std::vector < pendingReply > replies;
    pthread_mutex_lock ( &this->lock );
    if ( up ) {
        if ( pv.state == gwPv::dead ) {
            this->connectedLate++;
        }
        pv.state = gwPv::connected;
        replies.swap ( pv.pending );
    }
    else {
        pv.state = gwPv::dead;
    }
    pv.since = now ();
    pthread_mutex_unlock ( &this->lock );
    for ( size_t i = 0; i < replies.size (); i++ ) {
        this->sendReply ( replies[i] );
    }
}

// asynchronous search reply, one datagram each (as the CA server library)
void gateway::sendReply ( const pendingReply & r )
{
    std::string msg;
    putHdr ( msg, CA_PROTO_VERSION, 0, r.seqValid,
        CA_MINOR_PROTOCOL_REVISION, r.seq, 0 );
    putHdr ( msg, CA_PROTO_SEARCH, 8, cfg.port, 0, 0xffffffffu, r.cid );
    char minor[8] = { 0 };
    ca_uint16_t v = htons ( CA_MINOR_PROTOCOL_REVISION );
    memcpy ( minor, &v, sizeof ( v ) );
    msg.append ( minor, sizeof ( minor ) );
    sendto ( this->udpTx, msg.data (), msg.size (), 0,
        ( const sockaddr * ) &r.addr, sizeof ( r.addr ) );
    __sync_fetch_and_add ( &this->asyncReplies, 1ul );
}

// as the CA gateway's connect cleanup: once per connect timeout,
// PVs connecting for longer become dead, dead PVs are forgotten
// after the dead timeout
void gateway::housekeeping ()
{
    double t = now ();
    if ( t < this->nextHousekeeping ) {
        return;
    }
    this->nextHousekeeping = t + cfg.connectTimeout;
    std::vector < gwPv * > forget;
    pthread_mutex_lock ( &this->lock );
    for ( std::map < std::string, gwPv * >::iterator it = this->pvs.begin ();
            it != this->pvs.end (); ) {
        gwPv * pv = it->second;
        if ( pv->state == gwPv::connecting && pv->ch &&
                t - pv->since >= cfg.connectTimeout ) {
            pv->state = gwPv::dead;
            pv->since = t;
            this->discarded += pv->pending.size ();
            pv->pending.clear ();
            this->timedOut++;
        }
        if ( pv->state == gwPv::dead && t - pv->since >= cfg.deadTimeout ) {
            forget.push_back ( pv );
            this->pvs.erase ( it++ );
        }
        else {
            ++it;
        }
    }
    pthread_mutex_unlock ( &this->lock );
    for ( size_t i = 0; i < forget.size (); i++ ) {
        ca_clear_channel ( forget[i]->ch );
        delete forget[i];
        this->forgotten++;
    }
}

void gateway::report ()
{
    unsigned long connected = 0u;
    pthread_mutex_lock ( &this->lock );
    for ( std::map < std::string, gwPv * >::iterator it = this->pvs.begin ();
            it != this->pvs.end (); ++it ) {
        if ( it->second->state == gwPv::connected ) {
            connected++;
        }
    }
    pthread_mutex_unlock ( &this->lock );
    printf ( "STAT gwCreated %lu\n", this->created );
    printf ( "STAT gwConnected %lu\n", connected );
    printf ( "STAT gwImmediate %lu\n", this->immediate );
    printf ( "STAT gwAsyncReplies %lu\n", this->asyncReplies );
    printf ( "STAT gwTimedOut %lu\n", this->timedOut );
    printf ( "STAT gwDiscarded %lu\n", this->discarded );
    printf ( "STAT gwConnectedLate %lu\n", this->connectedLate );
    printf ( "STAT gwForgotten %lu\n", this->forgotten );
}

struct event {
    double t;
    bool start;         // start, or down for 'duration'
    unsigned first, last;
    double duration;
};

// not local to main(): C++98 has no local types as template arguments
struct action { double t; bool up; unsigned first, last; };

void usage ()
{
    fprintf ( stderr,
        "usage: searchBenchIoc [options]\n"
        "  -n <n>      number of IOCs (default 1, 0: only observe the search load)\n"
        "  -p <n>      PVs per IOC (default 100)\n"
        "  -P <port>   server port (default EPICS_CA_SERVER_PORT or 5064),\n"
        "              repeater port is EPICS_CA_REPEATER_PORT or port+1\n"
        "  -d <ms>     search reply delay (default 0)\n"
        "  -Q <n>      incoming datagram queue size (default unlimited)\n"
        "  -R <n>      datagrams served per second (default unlimited)\n"
        "  -N <n>      names served per second (default unlimited),\n"
        "              serving a datagram takes 1/R + names/N seconds\n"
        "  -S <f>-<l>[/<k>]\n"
        "              -d -Q -R -N apply only to IOCs f, f+k, ... l (default all)\n"
        "  -B          no beacons\n"
        "  -r <port>   repeater port for beacons\n"
        "  -G          simulate a CA gateway (one server, -n and -p ignored),\n"
        "              upstream configured by EPICS_CA_... variables\n"
        "  -A <addr>   own address (default 127.0.x.y by IOC index)\n"
        "  -C <s>      gateway connect timeout (default 1)\n"
        "  -D <s>      gateway dead timeout (default 120)\n"
        "  -o <s>      time base starts this long after program start\n"
        "  -t <s>      run time after time base start (default 30)\n"
        "  -e start:<t>:<first>-<last>\n"
        "              IOCs start at t (others are up from the beginning)\n"
        "  -e down:<t>:<first>-<last>:<duration>\n"
        "              IOCs go down at t and restart after duration\n" );
    exit ( 1 );
}

} // namespace

int main ( int argc, char ** argv )
{
    std::vector < event > events;
    int opt;

    cfg.nIocs = 1u;
    cfg.nPvs = 100u;
    const char * env = getenv ( "EPICS_CA_SERVER_PORT" );
    cfg.port = env ? atoi ( env ) : CA_SERVER_PORT;
    cfg.repeaterPort = 0u;
    cfg.replyDelay = 0.0;
    cfg.queueSize = 0u;
    cfg.serviceRate = 0.0;
    cfg.offset = 0.0;
    cfg.runTime = 30.0;
    cfg.beacons = true;
    cfg.nameRate = 0.0;
    cfg.smallFirst = 0u;
    cfg.smallLast = ~0u;
    cfg.smallStep = 1u;
    cfg.gateway = false;
    cfg.address = 0;
    cfg.connectTimeout = 1.0;
    cfg.deadTimeout = 120.0;

    while ( ( opt = getopt ( argc, argv, "n:p:P:d:Q:R:N:S:Br:GA:C:D:o:t:e:h" ) ) != -1 ) {
        switch ( opt ) {
        case 'n': cfg.nIocs = atoi ( optarg ); break;
        case 'p': cfg.nPvs = atoi ( optarg ); break;
        case 'P': cfg.port = atoi ( optarg ); break;
        case 'd': cfg.replyDelay = atof ( optarg ) / 1000.0; break;
        case 'Q': cfg.queueSize = atoi ( optarg ); break;
        case 'R': cfg.serviceRate = atof ( optarg ); break;
        case 'B': cfg.beacons = false; break;
        case 'N': cfg.nameRate = atof ( optarg ); break;
        case 'S':
            if ( sscanf ( optarg, "%u-%u/%u", &cfg.smallFirst, &cfg.smallLast,
                    &cfg.smallStep ) < 2 || cfg.smallStep < 1u ) {
                usage ();
            }
            break;
        case 'r': cfg.repeaterPort = atoi ( optarg ); break;
        case 'G': cfg.gateway = true; break;
        case 'A': cfg.address = optarg; break;
        case 'C': cfg.connectTimeout = atof ( optarg ); break;
        case 'D': cfg.deadTimeout = atof ( optarg ); break;
        case 'o': cfg.offset = atof ( optarg ); break;
        case 't': cfg.runTime = atof ( optarg ); break;
        case 'e': {
            event e;
            e.duration = 0.0;
            if ( sscanf ( optarg, "start:%lf:%u-%u", &e.t, &e.first, &e.last ) == 3 ) {
                e.start = true;
            }
            else if ( sscanf ( optarg, "down:%lf:%u-%u:%lf", &e.t, &e.first,
                    &e.last, &e.duration ) == 4 ) {
                e.start = false;
            }
            else {
                fprintf ( stderr, "bad event \"%s\"\n", optarg );
                usage ();
            }
            events.push_back ( e );
            break;
        }
        default: usage ();
        }
    }
    if ( ! cfg.repeaterPort ) {
        env = getenv ( "EPICS_CA_REPEATER_PORT" );
        cfg.repeaterPort = env ? atoi ( env ) : cfg.port + 1u;
    }
    // -n 0: only the passive observer
    if ( cfg.nIocs > 254u * 254u ) {
        usage ();
    }
    signal ( SIGPIPE, SIG_IGN );
    if ( cfg.gateway ) {
        cfg.nIocs = 1u;
        gw.init ();
    }

    tStart = now ();

    std::vector < ioc * > iocs;
    std::vector < bool > startsLate ( cfg.nIocs, false );
    for ( size_t i = 0; i < events.size (); i++ ) {
        if ( events[i].start ) {
            for ( unsigned k = events[i].first; k <= events[i].last && k < cfg.nIocs; k++ ) {
                startsLate[k] = true;
            }
        }
    }
    for ( unsigned k = 0; k < cfg.nIocs; k++ ) {
        iocs.push_back ( new ioc ( k ) );
        if ( ! startsLate[k] ) {
            iocs[k]->requestUp ();
        }
        iocs[k]->startThread ();
    }

    // expand 'down' events into down + up
    std::vector < action > actions;
    for ( size_t i = 0; i < events.size (); i++ ) {
        action a = { events[i].t, events[i].start, events[i].first, events[i].last };
        actions.push_back ( a );
        if ( ! events[i].start ) {
            action b = { events[i].t + events[i].duration, true,
                events[i].first, events[i].last };
            actions.push_back ( b );
        }
    }
    // passive observer of the search load
    stats obs;
    obs.rateDg.resize ( size_t ( cfg.runTime ) + 2u );
    obs.rateNames.resize ( size_t ( cfg.runTime ) + 2u );
    int obsFd = socket ( AF_INET, SOCK_DGRAM, 0 );
    if ( obsFd < 0 ) die ( "socket" );
    {
        int one = 1;
        setsockopt ( obsFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof ( one ) );
        int rcvBuf = 1 << 22;
        setsockopt ( obsFd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof ( rcvBuf ) );
        sockaddr_in sa;
        memset ( &sa, 0, sizeof ( sa ) );
        sa.sin_family = AF_INET;
        sa.sin_port = htons ( cfg.port );
        sa.sin_addr.s_addr = htonl ( 0x7fffffff ); // 127.255.255.255
        if ( bind ( obsFd, ( sockaddr * ) &sa, sizeof ( sa ) ) ) die ( "bind observer" );
        setNonBlocking ( obsFd );
    }
    static char obsBuf[MAX_UDP_RECV];

    std::vector < bool > done ( actions.size (), false );
    while ( tRel () < cfg.runTime ) {
        double t = tRel ();
        for ( size_t i = 0; i < actions.size (); i++ ) {
            if ( ! done[i] && t >= actions[i].t ) {
                for ( unsigned k = actions[i].first; k <= actions[i].last && k < cfg.nIocs; k++ ) {
                    if ( actions[i].up ) {
                        iocs[k]->requestUp ();
                    }
                    else {
                        iocs[k]->requestDown ();
                    }
                }
                done[i] = true;
            }
        }
        pollfd p;
        p.fd = obsFd;
        p.events = POLLIN;
        p.revents = 0;
        if ( poll ( &p, 1, 1 ) > 0 ) {
            ssize_t n;
            while ( ( n = recv ( obsFd, obsBuf, sizeof ( obsBuf ), 0 ) ) > 0 ) {
                countLoad ( obs, obsBuf, size_t ( n ) );
            }
        }
    }

    for ( unsigned k = 0; k < cfg.nIocs; k++ ) {
        iocs[k]->stop ();
    }
    stats total;
    for ( unsigned k = 0; k < cfg.nIocs; k++ ) {
        iocs[k]->join ();
        total.dropped += iocs[k]->st.dropped;
        total.replies += iocs[k]->st.replies;
        total.creates += iocs[k]->st.creates;
        total.conns += iocs[k]->st.conns;
    }
    for ( size_t i = 0; i < obs.rateDg.size (); i++ ) {
        printf ( "RATE %u %lu %lu\n", unsigned ( i ), obs.rateDg[i], obs.rateNames[i] );
    }
    printf ( "STAT dgrams %lu\n", obs.dgrams );
    printf ( "STAT names %lu\n", obs.names );
    printf ( "STAT dropped %lu\n", total.dropped );
    printf ( "STAT replies %lu\n", total.replies );
    printf ( "STAT creates %lu\n", total.creates );
    printf ( "STAT connections %lu\n", total.conns );
    if ( cfg.gateway ) {
        gw.report ();
    }
    return 0;
}
