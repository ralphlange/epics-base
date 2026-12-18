# CA search benchmark

Compares the CA client search algorithms (`EPICS_CA_SEARCH_ALGORITHM`
`LEGACY` and `RING`) in a set of scenarios, entirely on the loopback
interface (Linux only, as it needs all of 127.0.0.0/8 on `lo`).

If the system diverts loopback traffic to 127.0.0.1 (WSL2 in mirrored
networking mode does), the driver runs itself in a private network
namespace (`unshare -rn`, needs unprivileged user namespaces).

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
