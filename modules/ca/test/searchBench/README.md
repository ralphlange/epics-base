# CA search benchmark

Compares the CA client search algorithms (`EPICS_CA_SEARCH_ALGORITHM`
`LEGACY` and `RING`) in a set of scenarios, entirely on the loopback
interface (Linux only, as it needs all of 127.0.0.0/8 on `lo`).

If possible, the driver runs itself in a private network namespace
(`unshare -rn`, needs unprivileged user namespaces), so that concurrent
runs do not see each other, and the loopback interface is a plain one
even where the system diverts traffic to 127.0.0.1 (WSL2 in mirrored
networking mode does, at times).

    make                          # builds searchBenchIoc, searchBenchClient
    perl searchBench.pl --list    # scenarios
    perl searchBench.pl --quick   # all scenarios, scaled down (~45 min)
    perl searchBench.pl --scenario small-iocs,huge --out report.md
    perl searchBench.pl --scenario gateway-chain --gwalgo RING --repeat 3
    perl searchBench.pl --scenario many-iocs --set iocs=10,time=20

The full run takes about an hour and a quarter. The programs are not run by
`make runtests`.

## Components

- `searchBenchIoc` simulates many IOCs in one process, IOC *k* serving
  the PVs `sb<k>:0` ... on its own address 127.0.x.y.
  Search requests are broadcast to 127.255.255.255 and reach every IOC,
  like on a subnet. The IOCs reply like RSRV (optionally delayed), send
  beacons to the CA repeater, and serve TCP channel creation.
  Small IOCs are simulated by a bounded queue for incoming datagrams
  served at a limited rate (`-Q`, `-R`, `-N`: serving a datagram takes
  1/R + names/N seconds), dropping datagrams when full; `-S` applies
  this to some of the IOCs only (e.g. every 5th: `-S 0-99/5`).
  IOCs can start late or reboot (`-e start:...`, `-e down:...`).
  A passive observer records the search load.
  With `-G` it simulates a CA gateway instead: a server whose upstream
  side is a real CA client context. As the CA gateway, it answers a
  search immediately only for PVs connected upstream; for others it
  creates the upstream channel and replies when that connects
  (asynchronous pvExistTest). PVs not connected within the connect
  timeout (`-C`, 1s) are dead: pending replies are discarded and
  searches are not answered until the PV connects or is forgotten
  after the dead timeout (`-D`, 120s).
- `searchBenchClient` creates the channels and records connection
  changes in 100ms bins.
- `searchBench.pl` runs each scenario once per algorithm with a private
  caRepeater on its own ports (`--port`, default 25064/25065) and prints
  a Markdown comparison. Scenarios with `chain` put simulated gateways
  between client and IOCs, tier k using ports P+2k and P+2k+1 with its
  own caRepeater; `--gwalgo` selects the gateways' search algorithm.
  `--repeat N` reports the run with the median t90.

## Real CA gateways

`realGateways.pl` reproduces reconnection through real CA gateways after
a long IOC outage:

    client -> gateway 1 -> gateway 2 -> gateway 3 -> 20 softIocs (150k PVs)

The client (`searchBenchClient -f`) connects all PVs, then all IOCs are
shut down for longer than the gateways' time constants (`--down`, the
gateways' inactive/disconnect timeout is scaled down by `--inactive`),
then they all restart at once (`--observe`). It needs `ca-gateway`
(`--gateway`, built against this EPICS base to run RING in the
gateways: `--gwalgo RING`), runs in a private network namespace (with a
dummy interface, as the gateways' CA server needs one that broadcasts),
and reports how the client reconnects and the search load at the
client and at the IOCs (`searchBenchIoc -n 0` observers). `--casw`
logs the beacons seen at each tier. A system suspend invalidates a
run and is flagged.

    perl realGateways.pl --algo LEGACY --down 1200 --observe 1800

## Model

`caChainModel.py` is a discrete-event model of the same chain (LEGACY
and RING search, CA gateway PV states and timeouts), calibrated and
validated with `realGateways.pl` (see its header). It predicts outages
of days, which the real setup can't run:

    python3 caChainModel.py --down 259200 --observe 14400

## Metrics

- *tN*: time until N% of the PVs of the IOCs concerned are connected,
  measured from client start, IOC start, or IOC restart.
- *search names/s*, *datagrams/s*: search load on the network,
  i.e. what every IOC has to process.
- *UDP datagrams lost in receive buffers*: system-wide drops during the
  run (`RcvbufErrors` in `/proc/net/snmp`), mostly search replies lost
  at the client.
- *datagrams dropped*: search requests dropped by small IOCs.
- with gateways: the search load is the one the first gateway sees;
  per gateway, the searches answered immediately and asynchronously,
  and the PVs that timed out upstream.

Real networks add latency, loss and switch buffers, and real IOCs take
longer to process requests, so absolute numbers only indicate trends.
