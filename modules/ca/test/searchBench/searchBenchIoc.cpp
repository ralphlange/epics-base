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
 * that is served at a limited rate, dropping datagrams when full.
 * IOCs can start late and be rebooted (down for some time) following
 * a timeline given on the command line.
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
    double offset;          // time base starts this long after program start
    double runTime;         // s after time base start
    bool beacons;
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

class ioc {
public:
    ioc ( unsigned index );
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
    double nextService;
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
    void count ( const std::string & data, bool dropped );
    bool hosts ( const char * name, size_t len ) const;
};

ioc::ioc ( unsigned indexIn ) :
    index ( indexIn ), wantUp ( 0 ), stopFlag ( 0 ), up ( false ),
    udpRx ( -1 ), udpTx ( -1 ), tcpListen ( -1 ),
    nextService ( 0.0 ), nextBeacon ( 0.0 ), beaconPeriod ( 0.0 ),
    beaconsSent ( 0u ), nextSid ( 1u )
{
    char buf[32];
    sprintf ( buf, "127.0.%u.%u", 1u + indexIn / 254u, 1u + indexIn % 254u );
    inet_pton ( AF_INET, buf, &this->addr );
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
    this->nextService = now ();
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
    this->up = false;
}

// count the search requests of a datagram as received load
void countLoad ( stats & st, const char * data, size_t size )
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
}

void ioc::count ( const std::string & data, bool dropped )
{
    countLoad ( this->st, data.data (), data.size () );
    if ( dropped ) {
        this->st.dropped++;
    }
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
        bool full = cfg.queueSize && this->rxQueue.size () >= cfg.queueSize;
        this->count ( dg.data, full );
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
            if ( this->hosts ( payload, strnlen ( payload, postsize ) ) ) {
                if ( reply.size () + 2 * sizeof ( caHdr ) + 8u > MAX_REPLY_DGRAM ) {
                    datagram out = { now () + cfg.replyDelay, in.addr, reply };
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
        datagram out = { now () + cfg.replyDelay, in.addr, reply };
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
            if ( this->hosts ( payload, strnlen ( payload, postsize ) ) ) {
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
        while ( ! this->rxQueue.empty () && t >= this->nextService ) {
            this->serviceDatagram ( this->rxQueue.front () );
            this->rxQueue.pop_front ();
            if ( cfg.serviceRate > 0.0 ) {
                this->nextService = std::max ( this->nextService, t - 1.0 / cfg.serviceRate )
                    + 1.0 / cfg.serviceRate;
            }
        }
        if ( ! this->rxQueue.empty () ) {
            timeout = std::min ( timeout, this->nextService - t );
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
        "  -n <n>      number of IOCs (default 1)\n"
        "  -p <n>      PVs per IOC (default 100)\n"
        "  -P <port>   server port (default EPICS_CA_SERVER_PORT or 5064),\n"
        "              repeater port is EPICS_CA_REPEATER_PORT or port+1\n"
        "  -d <ms>     search reply delay (default 0)\n"
        "  -Q <n>      incoming datagram queue size (default unlimited)\n"
        "  -R <n>      datagrams served per second (default unlimited)\n"
        "  -B          no beacons\n"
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

    while ( ( opt = getopt ( argc, argv, "n:p:P:d:Q:R:Bo:t:e:h" ) ) != -1 ) {
        switch ( opt ) {
        case 'n': cfg.nIocs = atoi ( optarg ); break;
        case 'p': cfg.nPvs = atoi ( optarg ); break;
        case 'P': cfg.port = atoi ( optarg ); break;
        case 'd': cfg.replyDelay = atof ( optarg ) / 1000.0; break;
        case 'Q': cfg.queueSize = atoi ( optarg ); break;
        case 'R': cfg.serviceRate = atof ( optarg ); break;
        case 'B': cfg.beacons = false; break;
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
    if ( cfg.nIocs < 1u || cfg.nIocs > 254u * 254u ) {
        usage ();
    }
    signal ( SIGPIPE, SIG_IGN );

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
    return 0;
}
