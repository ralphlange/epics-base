#!/usr/bin/env python3
#*************************************************************************
# Copyright (c) 2026 ITER Organization.
# SPDX-License-Identifier: EPICS
# EPICS BASE is distributed subject to a Software License Agreement found
# in file LICENSE that is included with this distribution.
#*************************************************************************
"""
Discrete-event model of CA name resolution through a chain of CA gateways
after a long IOC outage (the situation of realGateways.pl, but for outages
of days instead of hours):

    client -> gateway 1 -> ... -> gateway N -> IOCs

- LEGACY search timers (libca searchTimer / searchTimerSet) for the client
  and for each gateway's upstream side, rule by rule: bursts of framesPerTry
  datagrams per expiry, framesPerTry doubling (up to the threshold, then
  +1/framesPerTry) when all names of the last burst were answered, else
  reset to 1 with the threshold halved; replies valid only for the timer's
  latest burst, updating the RTT estimate; immediate re-expiry when all were
  answered; unanswered channels move to the next (slower) timer; boost of
  waiting channels to the beacon anomaly timer once a slow timer had a
  valid response; period = 2^k * RTTE.
- CA gateway (ca-gateway 2.x) PV states: connecting (async exist test,
  reply when connected upstream), dead after connect_timeout (no reply),
  dead PVs dropped after dead_timeout, inactive and disconnected PVs after
  inactive_timeout; a dead PV that connects upstream becomes inactive.
  Gateway times are whole seconds (time_t): the effective connect timeout
  is 0..1 s.
- RING search (searchRing / searchBuckets / searchPacer of the
  new-nameres-algo branch): 30 buckets drained once per second, new channels
  searched together after 10 ms, backoff 1, 2, 3, ... 30 ticks, cohort
  splitting, fast revolution on a beacon anomaly; due channels sent in 32 ms
  slots, limited by a window of names in flight (horizon learned from the
  reply delays, halved at most once per horizon, grows by the names of good
  slots); while hardly anything is answered (idle), the rate is limited to
  max(100 names/s, unresolved channels / EPICS_CA_MAX_SEARCH_PERIOD).
- The gateway next to the IOCs sees a beacon anomaly when they restart.
- IOCs answer every search while up.

Time in seconds; one name per PV, PVs numbered 0..nPvs-1.

For outages longer than --warmup + --inactive, the client's LEGACY timers
at the start of the warmup are computed without replies (outageDistribution,
or given by --startdist) and only the last --warmup seconds of the outage
are simulated in detail.

Calibration and validation (realGateways.pl, 3 real CA gateways, 20 softIocs,
150k PVs, loopback): the delay from a gateway's upstream search reply to its
PV being connected (--react) was set to 10 ms +-50% so that the delays of
the client's valid search replies after the restart match the measured
distribution (about 40% 50-100 ms, 60% 100-200 ms). Without further fitting,
- LEGACY timer distribution during outages: within a few percent at 3, 12,
  29 min and 3 h,
- search load during the outage: within 1-2% (client and IOC tier),
- 20 min outage: t50 246-324 s (4 seeds), measured 318-342 s (3 runs),
- 3 h outage: t50 2950-3220 s, measured 2810 s; 114k-150k PVs connected
  after 2 h, measured 132.5k.
The model has no CPU costs: for RING, whose search load is much higher,
its restart is 1.5-2x faster than measured.

Examples:
    caChainModel.py --down 1200                    # 20 min outage, LEGACY
    caChainModel.py --down 259200 --observe 14400  # 3 days
    caChainModel.py --down 259200 --algo RING --gwalgo RING --observe 1800
"""

import argparse
import heapq
import math
import random
from collections import deque

N_TIMERS = 14            # 1 + log2(300 s / 32 ms)
MIN_RTT = 0.032
MAX_RTT = 30.0
BOOST_IDX = int(math.log(5.0 / MIN_RTT, 2) + 1.0)  # beacon anomaly timer: 8
MAX_FRAMES = 64
GOVERNOR = 10.0          # disconnect governor period
JITTER = 0.0             # relative jitter of latencies and reaction times


def jit(x):
    return x * (1.0 + JITTER * (2.0 * random.random() - 1.0)) if JITTER else x
MAX_PERIOD = None        # EPICS_CA_MAX_SEARCH_PERIOD cap, None: uncapped
                         # (LEGACY before the cap was added)


class Sim:
    def __init__(self):
        self.t = 0.0
        self.q = []
        self.seq = 0

    def at(self, t, fn, *args):
        self.seq += 1
        heapq.heappush(self.q, (t, self.seq, fn, args))

    def run(self, until):
        while self.q and self.q[0][0] <= until:
            t, _, fn, args = heapq.heappop(self.q)
            self.t = t
            fn(*args)
        self.t = until


class Timer:
    __slots__ = ('k', 'req', 'resp', 'fpt', 'thresh', 'attempts', 'responses',
                 'burst', 'lastSend', 'due', 'gen')

    def __init__(self, k):
        self.k = k
        self.req = deque()
        self.resp = set()
        self.fpt = 1.0
        self.thresh = float('inf')
        self.attempts = 0
        self.responses = 0
        self.burst = 0
        self.lastSend = 0.0
        self.due = None
        self.gen = 0


class Legacy:
    """libca LEGACY search timers of one CA client context"""

    def __init__(self, sim, name, send, connected, rtte, perDg):
        self.sim = sim
        self.name = name
        self.send = send              # send(names, (timer, burst)) -> network
        self.connected = connected    # connected(pv) -> owner
        self.mean, self.dev = rtte, 0.0
        self.perDg = perDg
        self.timers = [Timer(k) for k in range(N_TIMERS)]
        self.where = {}               # pv -> (timer index, token)
        self.token = 0
        self.namesSent = 0
        for tm in self.timers:
            self.schedule(tm, self.sim.t + self.period(tm))

    def rtte(self):
        return self.mean + 4.0 * self.dev

    def updateRtte(self, measured):
        measured = min(max(measured, MIN_RTT), MAX_RTT)
        err = measured - self.mean
        self.mean += 0.125 * err
        self.dev += 0.25 * (abs(err) - self.dev)

    def period(self, tm):
        p = (1 << tm.k) * self.rtte()
        return p if MAX_PERIOD is None else min(p, MAX_PERIOD)

    def schedule(self, tm, t):
        tm.gen += 1
        tm.due = t
        self.sim.at(t, self.expire, tm, tm.gen)

    def install(self, pv, k=0):
        # waiting entries are (pv, token); stale ones are skipped
        self.token += 1
        self.where[pv] = (k, self.token)
        self.timers[k].req.append((pv, self.token))

    def uninstall(self, pv):
        w = self.where.pop(pv, None)
        if w is None:
            return None
        self.timers[w[0]].resp.discard(pv)
        return w[0]

    def popReq(self, tm):
        while tm.req:
            pv, tok = tm.req.popleft()
            if self.where.get(pv) == (tm.k, tok):
                return pv
        return None

    def expire(self, tm, gen):
        if gen != tm.gen:
            return
        now = self.sim.t
        # unanswered: to the next timer
        nxt = min(tm.k + 1, N_TIMERS - 1)
        for pv in tm.resp:
            self.install(pv, nxt)
        tm.resp = set()
        tm.lastSend = now
        # boost waiting channels after some success
        if tm.responses and tm.k > BOOST_IDX:
            while True:
                pv = self.popReq(tm)
                if pv is None:
                    break
                self.install(pv, BOOST_IDX)
        if tm.attempts:
            if tm.responses == tm.attempts:
                if tm.fpt < MAX_FRAMES:
                    if tm.fpt < tm.thresh:
                        tm.fpt = min(2 * tm.fpt, tm.thresh)
                    else:
                        tm.fpt += 1.0 / tm.fpt
            else:
                tm.thresh = tm.fpt / 2.0
                tm.fpt = 1.0
        tm.attempts = tm.responses = 0
        tm.burst += 1
        # send up to framesPerTry full datagrams (see searchTimer::expire)
        names, frames, inDg = [], 0, 0
        while True:
            if inDg == self.perDg:
                frames += 1
                inDg = 0
                if not frames < tm.fpt:
                    break
            pv = self.popReq(tm)
            if pv is None:
                break
            names.append(pv)
            tm.resp.add(pv)
            inDg += 1
        tm.attempts = len(names)
        if names:
            self.namesSent += len(names)
            self.send(names, (tm.k, tm.burst))
        self.schedule(tm, now + self.period(tm))

    def hasWaiting(self, tm):
        while tm.req:
            pv, tok = tm.req[0]
            if self.where.get(pv) == (tm.k, tok):
                return True
            tm.req.popleft()
        return False

    def reply(self, pv, ref):
        w = self.where.get(pv)
        if w is None:
            return                     # connected already, or gone
        k = w[0]
        tm = self.timers[k]
        self.uninstall(pv)
        if ref == (k, tm.burst):       # reply to the timer's latest burst
            self.updateRtte(self.sim.t - tm.lastSend)
            tm.responses += 1
            if tm.responses == tm.attempts and self.hasWaiting(tm):
                self.schedule(tm, self.sim.t)
        self.connected(pv)

    def beaconAnomaly(self):
        # searchTimerSet::beaconAnomalyNotify: slow timers' channels to the
        # beacon anomaly timer
        b = BOOST_IDX
        for tm in self.timers[b + 1:]:
            for pv in list(tm.resp):
                tm.attempts = max(0, tm.attempts - 1)
                self.install(pv, b)
            tm.resp = set()
            while True:
                pv = self.popReq(tm)
                if pv is None:
                    break
                self.install(pv, b)

    def disconnect(self, pv):
        # via the disconnect governor to timer 0
        nxt = math.floor(self.sim.t / GOVERNOR + 1.0) * GOVERNOR
        self.sim.at(nxt, self.install, pv, 0)

    def destroy(self, pv):
        self.uninstall(pv)


RING_SIZE = 30
COHORT_SPLIT = 100
TICK, FAST_TICK, INITIAL_DELAY, SLOT = 1.0, 0.2, 0.01, 0.032
MAX_BURST = 64
NAMES_PER_DG_W = 32            # window units (searchPacer::namesPerDatagram)
MIN_WINDOW = NAMES_PER_DG_W
MAX_WINDOW = 4 * MAX_BURST * NAMES_PER_DG_W
HISTORY = 256
IDLE_MIN_RATE = 100.0    # names/s, 0: no idle rate limit
IDLE_PERIOD = 300.0      # EPICS_CA_MAX_SEARCH_PERIOD


class Pacer:
    """searchPacer: window of names in flight"""
    def __init__(self):
        self.window = float(MIN_WINDOW)
        self.threshold = float(MAX_WINDOW)
        self.ratioAvg = 1.0
        self.delayMean = self.delayDev = 0.0
        self.lastReduction = -1e30
        self.inFlight = 0
        self.slots = {}              # id -> [time, names, replies, lastReply, evaluated]
        self.order = deque()         # slot ids, oldest first
        self.rttSampled = False

    def budget(self, awaiting=0):
        backlog = min(max(awaiting - self.window / 2.0, 0.0), self.window / 2.0)
        room = self.window - self.inFlight - backlog
        return int(room) if room > 0 else 0

    def slotSent(self, sid, t, names):
        if len(self.order) == HISTORY:
            old = self.slots.pop(self.order.popleft())
            if not old[4]:
                self.inFlight -= old[1] - old[2]
        self.slots[sid] = [t, names, 0, t, False]
        self.order.append(sid)
        self.inFlight += names

    def delaySample(self, d):
        if self.delayMean == 0.0:
            self.delayMean, self.delayDev = d, d / 2.0
            return
        err = d - self.delayMean
        self.delayMean += 0.125 * err
        self.delayDev += 0.25 * (abs(err) - self.delayDev)

    def reply(self, sid, now):
        s = self.slots.get(sid)
        if s is None:
            return
        if s[2] < s[1]:
            s[2] += 1
            if not s[4]:
                self.inFlight -= 1
        self.rttSampled = True
        if now > s[3]:
            s[3] = now
        if s[4]:
            self.delaySample(now - s[0])

    def horizon(self, minH):
        if not self.rttSampled:
            return 1.0
        return min(max(self.delayMean + 4.0 * self.delayDev, minH), 5.0)

    def evaluate(self, now, age):
        for sid in self.order:
            s = self.slots[sid]
            if s[4] or now - s[0] < 0.9 * age:
                continue
            s[4] = True
            self.inFlight -= s[1] - s[2]
            if s[2]:
                self.delaySample(s[3] - s[0])
            ratio = s[2] / s[1]
            if ratio >= 0.875 * self.ratioAvg - 1.0 / 64.0:
                if self.window < self.threshold:
                    self.window = min(self.window + s[1], self.threshold)
                else:
                    self.window += NAMES_PER_DG_W * s[1] / self.window
                self.window = min(self.window, MAX_WINDOW)
            elif s[0] >= self.lastReduction:
                self.window = max(self.window / 2.0, MIN_WINDOW)
                self.threshold = self.window
                self.lastReduction = now
            self.ratioAvg += (ratio - self.ratioAvg) / 8.0


INITIAL, DUE = -1, -2


class Ring:
    """RING search strategy of one CA client context"""

    def __init__(self, sim, name, send, connected, rtte, perDg):
        self.sim, self.name = sim, name
        self.send, self.connected, self.perDg = send, connected, perDg
        self.buckets = [set() for _ in range(RING_SIZE)]
        self.initial = []
        self.due = deque()           # (pv, token)
        self.node = {}               # pv -> [bucket or INITIAL/DUE, origin, backoff, token]
        self.token = 0
        self.cursor = 0
        self.fastLeft = 0
        self.initialArmed = self.pacing = False
        self.pacer = Pacer()
        self.slotId = 0
        self.namesSent = 0
        self.idleCredit = 0.0
        self.idleLast = sim.t
        self.tickGen = 0
        self.sim.at(sim.t + TICK, self.tick, self.tickGen)

    # channel installation
    def install(self, pv, k=0):
        # new channel (gateway upstream channel)
        self.node[pv] = [INITIAL, None, 0, 0]
        self.initial.append(pv)
        if not self.initialArmed:
            self.initialArmed = True
            self.sim.at(self.sim.t + INITIAL_DELAY, self.initialExpire)

    def installBackoff(self, pv, bucket, backoff):
        self.node[pv] = [bucket, None, backoff, 0]
        self.buckets[bucket].add(pv)

    def installAtCursor(self, pv):
        self.node[pv] = [self.cursor, None, 0, 0]
        self.buckets[self.cursor].add(pv)

    def disconnect(self, pv):
        nxt = math.floor(self.sim.t / GOVERNOR + 1.0) * GOVERNOR
        self.sim.at(nxt, self.installAtCursor, pv)

    def uninstall(self, pv):
        n = self.node.pop(pv, None)
        if n is None:
            return False
        if n[0] >= 0:
            self.buckets[n[0]].discard(pv)
        elif n[0] == INITIAL:
            try:
                self.initial.remove(pv)
            except ValueError:
                pass
        return True                  # due entries are skipped lazily

    def destroy(self, pv):
        self.uninstall(pv)

    def makeDue(self, pv, origin):
        self.token += 1
        n = self.node[pv]
        n[0], n[1], n[3] = DUE, origin, self.token
        self.due.append((pv, self.token))

    def initialExpire(self):
        self.initialArmed = False
        for pv in self.initial:
            if pv in self.node:
                self.makeDue(pv, INITIAL)
        self.initial = []
        self.startPacing()

    def tick(self, gen):
        if gen != self.tickGen:
            return
        drained = self.buckets[self.cursor]
        self.buckets[self.cursor] = set()
        origin = (self.cursor, bool(self.fastLeft))
        for pv in drained:
            self.makeDue(pv, origin)
        self.cursor = (self.cursor + 1) % RING_SIZE
        if self.fastLeft:
            self.fastLeft -= 1
        self.startPacing()
        self.sim.at(self.sim.t + (FAST_TICK if self.fastLeft else TICK),
                    self.tick, gen)

    def beaconAnomaly(self):
        if self.fastLeft:
            return
        self.fastLeft = RING_SIZE
        self.tickGen += 1
        self.sim.at(self.sim.t + FAST_TICK, self.tick, self.tickGen)

    def startPacing(self):
        if not self.pacing and self.due:
            self.pacing = True
            self.sim.at(self.sim.t, self.paceExpire)

    def reinsert(self, pv):
        n = self.node[pv]
        origin = n[1]
        last = (self.cursor + RING_SIZE - 1) % RING_SIZE
        if origin == INITIAL:
            target = self.cursor
        elif origin[1]:
            target = origin[0]       # fast revolution: same bucket
        else:
            n[2] = min(n[2] + 1, RING_SIZE)
            target = (last + n[2]) % RING_SIZE
            nxt = (target + 1) % RING_SIZE
            if len(self.buckets[target]) > len(self.buckets[nxt]) + COHORT_SPLIT:
                target = nxt
        n[0] = target
        self.buckets[target].add(pv)

    def paceExpire(self):
        now = self.sim.t
        self.pacer.evaluate(now, self.pacer.horizon(SLOT))
        budget = self.pacer.budget(0)
        if IDLE_MIN_RATE:
            # searchBuckets::paceExpire: idle rate limit
            rate = max(IDLE_MIN_RATE, len(self.node) / IDLE_PERIOD)
            self.idleCredit = min(self.idleCredit + rate * (now - self.idleLast),
                                  max(rate * SLOT, 2.0 * NAMES_PER_DG_W))
            self.idleLast = now
            if self.pacer.ratioAvg < 1.0 / 64.0 and not self.fastLeft:
                # full datagrams only
                budget = 0 if self.idleCredit < NAMES_PER_DG_W \
                    else min(budget, int(self.idleCredit))
        names = []
        maxNames = min(budget, MAX_BURST * self.perDg)
        while self.due and len(names) < maxNames:
            pv, tok = self.due.popleft()
            n = self.node.get(pv)
            if n is None or n[0] != DUE or n[3] != tok:
                continue
            names.append(pv)
            self.reinsert(pv)
        if IDLE_MIN_RATE:
            self.idleCredit = max(self.idleCredit - len(names), 0.0)
        if names:
            self.slotId += 1
            self.pacer.slotSent(self.slotId, now, len(names))
            self.namesSent += len(names)
            self.send(names, self.slotId)
        # stale entries at the head do not count as due
        while self.due:
            pv, tok = self.due[0]
            n = self.node.get(pv)
            if n is not None and n[0] == DUE and n[3] == tok:
                break
            self.due.popleft()
        if self.due:
            self.sim.at(now + SLOT, self.paceExpire)
        else:
            self.pacing = False

    def reply(self, pv, ref):
        if not self.uninstall(pv):
            return
        self.pacer.reply(ref, self.sim.t)
        self.connected(pv)


class Iocs:
    def __init__(self, sim, lat):
        self.sim, self.lat, self.up = sim, lat, False

    def search(self, names, client, ref):
        if self.up:
            for pv in names:
                self.sim.at(self.sim.t + jit(self.lat), client.reply, pv, ref)


CONNECTING, DEAD, INACTIVE, ACTIVE, DISCONNECTED = range(5)


class Gateway:
    def __init__(self, sim, name, upstream, lat, connectTo, deadTo, inactiveTo,
                 rtte, perDg, react, algo=None):
        self.sim, self.name, self.upstream, self.lat = sim, name, upstream, lat
        self.connectTo, self.deadTo, self.inactiveTo = connectTo, deadTo, inactiveTo
        self.react = react  # upstream reply -> PV connected in the gateway
        self.pvs = {}      # pv -> [state, since, [(client, ref), ...]]
        self.connecting = deque()   # (pv, since) in creation order
        self.ca = (algo or Legacy)(sim, name + '.ca',
                         lambda names, ref: upstream.search(names, self.ca, ref),
                         lambda pv: sim.at(sim.t + jit(self.react),
                                           self.upstreamConnected, pv),
                         rtte, perDg)
        self.down = None   # downstream client context (Legacy)
        self.timedOut = self.created = self.async_ = self.immediate = 0
        sim.at(math.floor(sim.t) + 1.0, self.connectCleanup)
        sim.at(sim.t + min(deadTo, inactiveTo), self.inactiveDeadCleanup)

    def search(self, names, client, ref):
        now = self.sim.t
        for pv in names:
            e = self.pvs.get(pv)
            if e is None:
                self.pvs[pv] = [CONNECTING, now, [(client, ref)]]
                self.connecting.append((pv, now))
                self.ca.install(pv, 0)
                self.created += 1
            elif e[0] in (INACTIVE, ACTIVE):
                self.immediate += 1
                self.sim.at(now + jit(self.lat), client.reply, pv, ref)
            elif e[0] == CONNECTING:
                e[2].append((client, ref))

    def upstreamConnected(self, pv):
        e = self.pvs.get(pv)
        if e is None:
            return
        if e[0] == CONNECTING:
            for client, ref in e[2]:
                self.async_ += 1
                self.sim.at(self.sim.t + jit(self.lat), client.reply, pv, ref)
        e[0], e[1], e[2] = INACTIVE, self.sim.t, []
        if isinstance(self.upstream, Gateway):
            self.upstream.clientAttached(pv)

    def clientAttached(self, pv):
        e = self.pvs.get(pv)
        if e is not None and e[0] == INACTIVE:
            e[0] = ACTIVE

    def connectCleanup(self):
        # whole seconds (time_t), checked when a new second starts: a PV
        # created late in a second times out at the start of the next one
        now = self.sim.t
        while self.connecting and \
                math.floor(now) - math.floor(self.connecting[0][1]) >= self.connectTo:
            pv, since = self.connecting.popleft()
            e = self.pvs.get(pv)
            if e is not None and e[0] == CONNECTING and e[1] == since:
                e[0], e[1], e[2] = DEAD, now, []
                self.timedOut += 1
        self.sim.at(now + self.connectTo, self.connectCleanup)

    def inactiveDeadCleanup(self):
        now = self.sim.t
        gone = [pv for pv, e in self.pvs.items()
                if (e[0] == DEAD and now - e[1] >= self.deadTo) or
                   (e[0] in (INACTIVE, DISCONNECTED) and now - e[1] >= self.inactiveTo)]
        for pv in gone:
            del self.pvs[pv]
            self.ca.destroy(pv)
        self.sim.at(now + min(self.deadTo, self.inactiveTo), self.inactiveDeadCleanup)

    def upstreamLost(self):
        # upstream gone: PVs disconnected, and the downstream channels
        # (this gateway's own channels are disconnected by its upstream)
        now = self.sim.t
        for pv, e in self.pvs.items():
            if e[0] in (INACTIVE, ACTIVE):
                e[0], e[1] = DISCONNECTED, now
                self.down.disconnect(pv)


class Client:
    def __init__(self, sim, nPvs, rtte, perDg, first, algo=None):
        self.sim = sim
        self.connectTimes = []
        self.connectedSet = set(range(nPvs))
        self.first = first
        self.ca = (algo or Legacy)(sim, 'client',
                         lambda names, ref: first.search(names, self.ca, ref),
                         self.onConnected, rtte, perDg)

    def onConnected(self, pv):
        self.connectedSet.add(pv)
        self.connectTimes.append(self.sim.t)
        # channel created on the first gateway: the PV is in use there
        self.first.clientAttached(pv)


class Meter:
    """search names per second sent by a Legacy instance"""
    def __init__(self, sim, ca, step):
        self.sim, self.ca, self.step, self.last, self.rows = sim, ca, step, 0, []
        sim.at(sim.t + step, self.tick)

    def tick(self):
        self.rows.append((self.sim.t, (self.ca.namesSent - self.last) / self.step))
        self.last = self.ca.namesSent
        self.sim.at(self.sim.t + self.step, self.tick)


def outageDistribution(nPvs, seconds, rtte, perDg):
    """LEGACY timers without any reply (validated against measurements)"""
    n = [0] * N_TIMERS
    n[0] = nPvs
    per = [(1 << k) * rtte if MAX_PERIOD is None else min((1 << k) * rtte, MAX_PERIOD)
           for k in range(N_TIMERS)]
    ev = [(per[k], k) for k in range(N_TIMERS)]
    heapq.heapify(ev)
    while ev:
        t, k = heapq.heappop(ev)
        if t > seconds:
            break
        m = min(perDg, n[k])
        if k < N_TIMERS - 1:
            n[k] -= m
            n[k + 1] += m
        heapq.heappush(ev, (t + per[k], k))
    return n


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--pvs', type=int, default=150000)
    ap.add_argument('--algo', default='LEGACY', help='client: LEGACY or RING')
    ap.add_argument('--gwalgo', default='LEGACY', help='gateways: LEGACY or RING')
    ap.add_argument('--gateways', type=int, default=3)
    ap.add_argument('--down', type=float, default=1200.0, help='outage (s)')
    ap.add_argument('--warmup', type=float, default=1800.0,
                    help='for long outages: simulate only this long before the '
                         'restart in detail (client timers from the outage model)')
    ap.add_argument('--observe', type=float, default=3600.0)
    ap.add_argument('--rtte', type=float, default=0.043, help='client RTT estimate')
    ap.add_argument('--gwrtte', type=float, default=0.043)
    ap.add_argument('--perdg', type=int, default=42, help='names per datagram')
    ap.add_argument('--lat', type=float, default=0.0005, help='per hop (s)')
    ap.add_argument('--cap', type=float, default=0.0,
                    help='LEGACY: cap periods at EPICS_CA_MAX_SEARCH_PERIOD (e.g. 300), '
                         '0: uncapped (as before the cap was added)')
    ap.add_argument('--idlerate', type=float, default=100.0,
                    help='RING: minimum idle search rate (names/s), 0: no idle limit '
                         '(as before the limit was added)')
    ap.add_argument('--seed', type=int, default=1,
                    help='random jitter (latencies, reaction times +-50%%) '
                         'and restart phase within the second; 0: none')
    ap.add_argument('--startdist', default='',
                    help='client LEGACY timers at the start of the warmup, '
                         'e.g. "7:68488,8:35016" (default: from the outage model)')
    ap.add_argument('--timers', action='store_true',
                    help='print the client LEGACY timers every minute around the restart')
    ap.add_argument('--react', type=float, default=0.01,
                    help='gateway: from upstream search reply to PV connected (s)')
    ap.add_argument('--connect', type=float, default=1.0)
    ap.add_argument('--dead', type=float, default=120.0)
    ap.add_argument('--inactive', type=float, default=7200.0,
                    help='gateway inactive/disconnect timeout (default as ca-gateway)')
    a = ap.parse_args()

    global MAX_PERIOD, JITTER, IDLE_MIN_RATE
    IDLE_MIN_RATE = a.idlerate
    MAX_PERIOD = a.cap if a.cap > 0 else None
    if a.seed > 0:
        random.seed(a.seed)
        JITTER = 0.5
        a.down += random.random()
    algos = {'LEGACY': Legacy, 'RING': Ring}
    sim = Sim()
    detailed = a.down <= a.warmup + a.inactive
    if not detailed:
        # start the detailed simulation shortly before the restart: all
        # objects (and their timers) must be created at that time, or
        # their stale timer events would all fire at once
        sim.t = a.down - a.warmup
    iocs = Iocs(sim, a.lat)
    tiers = []
    up = iocs
    for k in range(a.gateways, 0, -1):
        gw = Gateway(sim, 'gw%d' % k, up, a.lat, a.connect, a.dead, a.inactive,
                     a.gwrtte, a.perdg, a.react, algos[a.gwalgo.upper()])
        tiers.insert(0, gw)
        up = gw
    client = Client(sim, a.pvs, a.rtte, a.perdg, tiers[0], algos[a.algo.upper()])
    for i, gw in enumerate(tiers):
        gw.down = tiers[i - 1].ca if i > 0 else client.ca

    if detailed:
        # all connected, then the IOCs shut down at t = 0
        for gw in tiers:
            for pv in range(a.pvs):
                gw.pvs[pv] = [ACTIVE, 0.0, []]
        for gw in reversed(tiers):
            gw.upstreamLost()
        for pv in range(a.pvs):
            tiers[-1].ca.disconnect(pv)
        client.connectedSet.clear()
        tStart = 0.0
    else:
        # gateways' state long gone; client timers from the outage model
        tStart = sim.t
        if isinstance(client.ca, Ring):
            # steady state: backoff saturated, spread over the buckets
            for pv in range(a.pvs):
                client.ca.installBackoff(pv, pv % RING_SIZE, RING_SIZE)
        else:
            if a.startdist:
                n = [0] * N_TIMERS
                for kv in a.startdist.split(','):
                    k, c = kv.split(':')
                    n[int(k)] = int(c)
                n[N_TIMERS - 1] += a.pvs - sum(n)
            else:
                n = outageDistribution(a.pvs, tStart, a.rtte, a.perdg)
            pv = 0
            for k, cnt in enumerate(n):
                for _ in range(cnt):
                    client.ca.install(pv, k)
                    pv += 1
            print('client timers %.0fs into the outage: %s' % (tStart, n))
        client.connectedSet.clear()

    mClient = Meter(sim, client.ca, 60.0)
    mIoc = Meter(sim, tiers[-1].ca, 60.0)

    def restart():
        iocs.up = True
        # the IOCs' beacons: an anomaly for the gateway next to them
        sim.at(sim.t + 0.05, tiers[-1].ca.beaconAnomaly)
    sim.at(a.down, restart)

    def showTimers():
        ca = client.ca
        if isinstance(ca, Legacy):
            cnt = [0] * N_TIMERS
            for k, _ in ca.where.values():
                cnt[k] += 1
            print('%+6.0f %s' % (sim.t - a.down, ' '.join(
                '%d:%d/%.1f' % (k, cnt[k], ca.timers[k].fpt)
                for k in range(N_TIMERS) if cnt[k])))
        if sim.t < a.down + 1300:
            sim.at(sim.t + 60.0, showTimers)
    if a.timers:
        sim.at(a.down - 4.0, showTimers)
    sim.run(a.down + a.observe)

    times = sorted(t - a.down for t in client.connectTimes if t >= a.down)
    print('outage %.0fs, %d PVs, %d gateways, client %s, gateways %s' %
          (a.down, a.pvs, a.gateways, a.algo, a.gwalgo))
    for pct in (10, 50, 90, 99, 100):
        need = math.ceil(a.pvs * pct / 100.0)
        print('t%d after restart: %s' % (pct, '%.1fs' % times[need - 1]
                                          if len(times) >= need else 'never'))
    print('connected at end: %d / %d' % (len(times), a.pvs))

    def rate(rows, t0, t1):
        v = [r for t, r in rows if t0 < t <= t1]
        return sum(v) / len(v) if v else 0.0
    print('search names/s, last 5 min of outage: client %.0f, IOC tier %.0f' %
          (rate(mClient.rows, a.down - 300, a.down), rate(mIoc.rows, a.down - 300, a.down)))
    print('search names/s, first 5 min after restart: client %.0f, IOC tier %.0f' %
          (rate(mClient.rows, a.down, a.down + 300), rate(mIoc.rows, a.down, a.down + 300)))
    for gw in tiers:
        print('%s: created %d immediate %d async %d timed out %d' %
              (gw.name, gw.created, gw.immediate, gw.async_, gw.timedOut))


if __name__ == '__main__':
    main()
