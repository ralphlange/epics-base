/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 * Check that the CA server (RSRV) survives messages that claim to be
 * larger than what the server can handle.
 *
 * Runs a complete IOC including the CA server, bound to the loopback
 * interface, and talks to it through plain sockets.
 */

#include <string.h>

#include "caerr.h"
#include "caProto.h"
#include "dbAccess.h"
#include "dbUnitTest.h"
#include "envDefs.h"
#include "epicsStdio.h"
#include "epicsStdlib.h"
#include "iocInit.h"
#include "osiSock.h"

#include "testMain.h"

void dbTestIoc_registerRecordDeviceDriver(struct dbBase *);

#define MINOR_VERSION 13
#define NUM_UDP_CLIENTS 4
#define TIMEOUT 5.0         /* for replies that must arrive */
#define RETRY_TIMEOUT 0.3   /* for a single UDP search attempt */
#define UDP_ATTEMPTS 3

/* an extended header is followed by payload size and element count */
#define EXT_HDR_SIZE (sizeof(caHdr) + 2 * sizeof(ca_uint32_t))

static struct sockaddr_in server;

/* Append a message header, returns the new length of the buffer contents */
static size_t addHeader(char *buf, size_t len, unsigned cmmd, unsigned postsize,
                        unsigned type, unsigned count, unsigned cid, unsigned avail)
{
    caHdr hdr;

    hdr.m_cmmd = htons((ca_uint16_t) cmmd);
    hdr.m_postsize = htons((ca_uint16_t) postsize);
    hdr.m_dataType = htons((ca_uint16_t) type);
    hdr.m_count = htons((ca_uint16_t) count);
    hdr.m_cid = htonl(cid);
    hdr.m_available = htonl(avail);
    memcpy(buf + len, &hdr, sizeof(hdr));
    return len + sizeof(hdr);
}

static size_t addVersion(char *buf, size_t len)
{
    return addHeader(buf, len, CA_PROTO_VERSION, 0, 0, MINOR_VERSION, 0, 0);
}

/* Append an extended header that claims an arbitrary payload size */
static size_t addExtHeader(char *buf, size_t len, unsigned cmmd, ca_uint32_t postsize)
{
    ca_uint32_t ext[2];

    len = addHeader(buf, len, cmmd, 0xffff, 0, 0, 0, 0);
    ext[0] = htonl(postsize);
    ext[1] = htonl(1);
    memcpy(buf + len, ext, sizeof(ext));
    return len + sizeof(ext);
}

/* Append a search for the record "x" */
static size_t addSearch(char *buf, size_t len, unsigned cid)
{
    len = addHeader(buf, len, CA_PROTO_SEARCH, 8, DONTREPLY, MINOR_VERSION, cid, cid);
    memset(buf + len, 0, 8);
    buf[len] = 'x';
    return len + 8;
}

static int waitReadable(SOCKET sock, double timeout)
{
    fd_set fds;
    struct timeval tv;

    FD_ZERO(&fds);
    FD_SET(sock, &fds);
    tv.tv_sec = (long) timeout;
    tv.tv_usec = (long) ((timeout - tv.tv_sec) * 1e6);
    return select((int) sock + 1, &fds, NULL, NULL, &tv) > 0;
}

static SOCKET mustCreateSocket(int type)
{
    SOCKET sock = epicsSocketCreate(AF_INET, type, 0);

    if (sock == INVALID_SOCKET)
        testAbort("Can't create socket");
    return sock;
}

/* Find a port that is not in use, to keep parallel test runs apart */
static unsigned short findFreePort(void)
{
    struct sockaddr_in addr = server;
    osiSocklen_t len = sizeof(addr);
    SOCKET sock = mustCreateSocket(SOCK_STREAM);

    addr.sin_port = 0;
    if (bind(sock, (struct sockaddr *) &addr, sizeof(addr)) ||
        getsockname(sock, (struct sockaddr *) &addr, &len))
        testAbort("Can't find a free port");
    epicsSocketDestroy(sock);
    return ntohs(addr.sin_port);
}

/* ---- UDP ---- */

static void sendDatagram(SOCKET sock, const char *buf, size_t len)
{
    if (sendto(sock, buf, (int) len, 0,
               (struct sockaddr *) &server, sizeof(server)) != (int) len)
        testAbort("Can't send datagram");
}

/* Wait for a datagram that contains a search reply for this cid */
static int waitSearchReply(SOCKET sock, unsigned cid, double timeout)
{
    while (waitReadable(sock, timeout)) {
        char buf[MAX_UDP_SEND];
        int n = recv(sock, buf, sizeof(buf), 0);
        size_t pos = 0;

        while (n > 0 && pos + sizeof(caHdr) <= (size_t) n) {
            caHdr hdr;

            memcpy(&hdr, buf + pos, sizeof(hdr));
            if (ntohs(hdr.m_cmmd) == CA_PROTO_SEARCH && ntohl(hdr.m_available) == cid)
                return 1;
            pos += sizeof(hdr) + ntohs(hdr.m_postsize);
        }
    }
    return 0;
}

/* UDP may lose datagrams: allow for some retries */
static int search(SOCKET sock)
{
    static unsigned cid = 1000;
    int i;

    for (i = 0; i < UDP_ATTEMPTS; i++) {
        char buf[64];
        size_t len = addVersion(buf, 0);

        len = addSearch(buf, len, ++cid);
        sendDatagram(sock, buf, len);
        if (waitSearchReply(sock, cid, RETRY_TIMEOUT))
            return 1;
    }
    return 0;
}

/* The server may use more than one socket (and thread) for UDP. The kernel
 * selects one of them based on the client's address, so searches must be sent
 * from the same socket as the bad datagram to be sure to hit the same thread.
 */
static void testUdp(ca_uint32_t postsize)
{
    int i, before = 0, same = 0, after = 0;

    testDiag("UDP message with payload size 0x%08x", (unsigned) postsize);

    for (i = 0; i < NUM_UDP_CLIENTS; i++) {
        SOCKET sock = mustCreateSocket(SOCK_DGRAM);
        char buf[128];
        size_t len;
        int j;

        before += search(sock);

        /* valid search in front of the bad message */
        for (j = 0; j < UDP_ATTEMPTS; j++) {
            len = addVersion(buf, 0);
            len = addSearch(buf, len, i + 1);
            len = addExtHeader(buf, len, CA_PROTO_SEARCH, postsize);
            sendDatagram(sock, buf, len);
            if (waitSearchReply(sock, i + 1, RETRY_TIMEOUT)) {
                same++;
                break;
            }
        }

        after += search(sock);
        epicsSocketDestroy(sock);
    }
    testOk(before == NUM_UDP_CLIENTS, "%d of %d searches answered before bad datagram",
           before, NUM_UDP_CLIENTS);
    testOk(same == NUM_UDP_CLIENTS, "%d of %d searches answered in same datagram",
           same, NUM_UDP_CLIENTS);
    testOk(after == NUM_UDP_CLIENTS, "%d of %d searches answered after bad datagram",
           after, NUM_UDP_CLIENTS);
}

/* ---- TCP ---- */

static SOCKET connectServer(void)
{
    SOCKET sock = mustCreateSocket(SOCK_STREAM);

    if (connect(sock, (struct sockaddr *) &server, sizeof(server))) {
        testDiag("Can't connect to server");
        epicsSocketDestroy(sock);
        return INVALID_SOCKET;
    }
    return sock;
}

static int sendAll(SOCKET sock, const char *buf, size_t len)
{
    while (len > 0) {
        int n = send(sock, buf, (int) len, 0);

        if (n <= 0)
            return 0;
        buf += n;
        len -= n;
    }
    return 1;
}

static int recvAll(SOCKET sock, char *buf, size_t len)
{
    while (len > 0) {
        int n;

        if (!waitReadable(sock, TIMEOUT))
            return 0;
        n = recv(sock, buf, (int) len, 0);
        if (n <= 0)
            return 0;
        buf += n;
        len -= n;
    }
    return 1;
}

/* Skip messages until the expected one arrives, return its header */
static int waitMessage(SOCKET sock, unsigned cmmd, caHdr *phdr)
{
    while (recvAll(sock, (char *) phdr, sizeof(*phdr))) {
        char body[1024];
        size_t size = ntohs(phdr->m_postsize);

        if (size > sizeof(body) || !recvAll(sock, body, size))
            return 0;
        if (ntohs(phdr->m_cmmd) == cmmd)
            return 1;
    }
    return 0;
}

static int echo(void)
{
    SOCKET sock = connectServer();
    char buf[64];
    size_t len;
    caHdr reply;
    int ok;

    if (sock == INVALID_SOCKET)
        return 0;
    len = addVersion(buf, 0);
    len = addHeader(buf, len, CA_PROTO_ECHO, 0, 0, 0, 0, 0);
    ok = sendAll(sock, buf, len) && waitMessage(sock, CA_PROTO_ECHO, &reply);
    epicsSocketDestroy(sock);
    return ok;
}

static void testTcp(ca_uint32_t postsize)
{
    static char buf[8192];
    SOCKET sock;
    caHdr reply;
    size_t len;

    testDiag("TCP message with payload size 0x%08x", (unsigned) postsize);

    sock = connectServer();
    if (sock == INVALID_SOCKET)
        testAbort("CA server is gone");

    /* add some data, which must not end up behind the receive buffer */
    memset(buf, 'A', sizeof(buf));
    len = addVersion(buf, 0);
    addExtHeader(buf, len, CA_PROTO_ECHO, postsize);

    testOk(sendAll(sock, buf, sizeof(buf)), "Sent start of message");
    if (waitMessage(sock, CA_PROTO_ERROR, &reply)) {
        testOk(ntohl(reply.m_available) == ECA_TOLARGE,
               "Server replied with status %u (expect ECA_TOLARGE = %u)",
               (unsigned) ntohl(reply.m_available), (unsigned) ECA_TOLARGE);
    } else {
        testFail("No error reply from server");
    }
    /* the remainder of the oversized message is being discarded */
    testOk(sendAll(sock, buf, sizeof(buf)), "Sent more of the message");
    testOk(echo(), "Server handles new connection");

    epicsSocketDestroy(sock);
}

MAIN(rsrvMsgSizeTest)
{
    char port[8];
    const char *actual;
    unsigned int p;

    testPlan(14);

    osiSockAttach();

    memset(&server, 0, sizeof(server));
    server.sin_family = AF_INET;
    server.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    /* keep all traffic local */
    epicsSnprintf(port, sizeof(port), "%u", findFreePort());
    epicsEnvSet("EPICS_CAS_SERVER_PORT", port);
    epicsEnvSet("EPICS_CAS_INTF_ADDR_LIST", "127.0.0.1");
    epicsEnvSet("EPICS_CAS_IGNORE_ADDR_LIST", "");
    epicsEnvSet("EPICS_CAS_AUTO_BEACON_ADDR_LIST", "NO");
    epicsEnvSet("EPICS_CAS_BEACON_ADDR_LIST", "127.0.0.1");
    epicsEnvSet("EPICS_CA_AUTO_ADDR_LIST", "NO");
    epicsEnvSet("EPICS_CA_ADDR_LIST", "127.0.0.1");
    /* buffer sizes are only limited by the message if this is set */
    epicsEnvSet("EPICS_CA_AUTO_ARRAY_BYTES", "YES");

    testdbPrepare();
    testdbReadDatabase("dbTestIoc.dbd", NULL, NULL);
    dbTestIoc_registerRecordDeviceDriver(pdbbase);
    testdbReadDatabase("xRecord.db", NULL, NULL);

    /* not testIocInitOk(), which doesn't start the servers */
    if (iocInit())
        testAbort("Failed to start IOC");

    actual = getenv("RSRV_SERVER_PORT");
    if (!actual || strcmp(actual, port) || epicsParseUInt32(actual, &p, 10, NULL))
        testAbort("CA server not running on port %s", port);
    server.sin_port = htons((unsigned short) p);

    testUdp(0x7ff00000);
    testUdp(0xffffffe0);

    /* smallest size that exceeds 32 bits when rounded up to 4 KiB,
     * and largest size that passes the check of the header
     */
    testTcp(0xfffff008 - (ca_uint32_t) EXT_HDR_SIZE);
    testTcp(0xffffffe0);

    /* An IOC with a running CA server can't be shut down cleanly */
    return testDone();
}
