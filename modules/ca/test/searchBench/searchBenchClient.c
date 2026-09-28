/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 * CA search benchmark client
 *
 * Creates channels for the PVs served by searchBenchIoc (names
 * "sb<ioc>:<pv>") plus optional nonexistent ones ("sbmissing:<n>"),
 * and records connection state changes in time bins.
 * The search algorithm is selected by EPICS_CA_SEARCH_ALGORITHM.
 *
 * Output (stdout, parsed by searchBench.pl):
 *   CREATED <seconds>               time taken to create the channels
 *   BIN <t_start> <n_up> <n_down>   for every bin with changes
 *   ATTEMPTS <min> <mean> <max>     search attempts of missing channels
 *   RESULT <connected> <expected>   at the end
 *
 * Author: Ralph Lange
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cadef.h"
#include "epicsAtomic.h"
#include "epicsGetopt.h"
#include "epicsThread.h"
#include "epicsTime.h"

#define BIN_WIDTH 0.1

static epicsTimeStamp t0;
static size_t nBins;
static int *binUp;
static int *binDown;
static int nConnected;

static double elapsed(void)
{
    epicsTimeStamp now;
    epicsTimeGetCurrent(&now);
    return epicsTimeDiffInSeconds(&now, &t0);
}

static void connCb(struct connection_handler_args args)
{
    size_t bin = (size_t) (elapsed() / BIN_WIDTH);
    if (bin >= nBins)
        bin = nBins - 1;
    if (args.op == CA_OP_CONN_UP) {
        epicsAtomicIncrIntT(&binUp[bin]);
        epicsAtomicIncrIntT(&nConnected);
    } else {
        epicsAtomicIncrIntT(&binDown[bin]);
        epicsAtomicDecrIntT(&nConnected);
    }
}

static void usage(void)
{
    fprintf(stderr,
        "usage: searchBenchClient [options]\n"
        "  -i <n>    number of IOCs (default 1)\n"
        "  -p <n>    PVs per IOC (default 100)\n"
        "  -m <n>    nonexistent PVs (default 0)\n"
        "  -t <sec>  run time (default 30)\n"
        "  -c <sec>  create channels at this time (default 0)\n"
        "  -H <sec>  call ca_search_hurry_up() at this time\n");
}

int main(int argc, char **argv)
{
    int nIocs = 1, nPvs = 100, nMissing = 0;
    double duration = 30.0, createAt = 0.0, hurryAt = -1.0;
    size_t nChans, i, bin;
    chid *chans;
    char name[64];
    int opt;

    while ((opt = getopt(argc, argv, "i:p:m:t:c:H:h")) != -1) {
        switch (opt) {
        case 'i': nIocs = atoi(optarg); break;
        case 'p': nPvs = atoi(optarg); break;
        case 'm': nMissing = atoi(optarg); break;
        case 't': duration = atof(optarg); break;
        case 'c': createAt = atof(optarg); break;
        case 'H': hurryAt = atof(optarg); break;
        default: usage(); return 1;
        }
    }

    /* channels of the simulated IOCs, followed by the missing ones */
    nChans = (size_t) nIocs * nPvs + nMissing;
    /* connCb() counts connection changes in bins of BIN_WIDTH seconds */
    nBins = (size_t) (duration / BIN_WIDTH) + 2;
    chans = calloc(nChans, sizeof(chid));
    binUp = calloc(nBins, sizeof(int));
    binDown = calloc(nBins, sizeof(int));
    if (!chans || !binUp || !binDown) {
        fprintf(stderr, "out of memory\n");
        return 1;
    }

    epicsTimeGetCurrent(&t0);
    SEVCHK(ca_context_create(ca_enable_preemptive_callback),
        "ca_context_create");

    /* optionally wait, e.g. to create the channels after the IOCs started */
    while (elapsed() < createAt)
        epicsThreadSleep(0.01);

    for (i = 0; i < nChans; i++) {
        if (i < (size_t) nIocs * nPvs)
            sprintf(name, "sb%d:%d", (int) (i / nPvs), (int) (i % nPvs));
        else
            sprintf(name, "sbmissing:%d", (int) (i - (size_t) nIocs * nPvs));
        SEVCHK(ca_create_channel(name, connCb, (void *) i,
            CA_PRIORITY_DEFAULT, &chans[i]), "ca_create_channel");
    }
    ca_flush_io();
    printf("CREATED %.3f\n", elapsed() - createAt);

    /* optionally ask for an expedited search */
    if (hurryAt >= 0.0) {
        while (elapsed() < hurryAt)
            epicsThreadSleep(0.01);
        ca_search_hurry_up();
    }
    /* the callbacks do the work, just wait */
    while (elapsed() < duration)
        epicsThreadSleep(0.05);

    /* report the results for the driver scripts */
    for (bin = 0; bin < nBins; bin++) {
        int up = epicsAtomicGetIntT(&binUp[bin]);
        int down = epicsAtomicGetIntT(&binDown[bin]);
        if (up || down)
            printf("BIN %.1f %d %d\n", bin * BIN_WIDTH, up, down);
    }
    /* searches per missing channel: minimum, mean, maximum */
    if (nMissing) {
        unsigned long sum = 0;
        unsigned amin = ~0u, amax = 0;
        for (i = (size_t) nIocs * nPvs; i < nChans; i++) {
            unsigned a = ca_search_attempts(chans[i]);
            sum += a;
            if (a < amin) amin = a;
            if (a > amax) amax = a;
        }
        printf("ATTEMPTS %u %.1f %u\n", amin, (double) sum / nMissing, amax);
    }
    printf("RESULT %d %lu\n", epicsAtomicGetIntT(&nConnected),
        (unsigned long) nIocs * nPvs);
    fflush(stdout);

    /* skip channel cleanup, ca_context_destroy() does it */
    ca_context_destroy();
    return 0;
}
