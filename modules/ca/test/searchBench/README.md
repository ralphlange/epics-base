# CA search benchmark

Compares the CA client search algorithms (`EPICS_CA_SEARCH_ALGORITHM`
`LEGACY` and `RING`) in a set of scenarios, entirely on the loopback
interface (Linux only, as it needs all of 127.0.0.0/8 on `lo`).

    make                          # builds searchBenchIoc, searchBenchClient
    perl searchBench.pl --list    # scenarios
    perl searchBench.pl --quick   # all scenarios, scaled down (~35 min)
    perl searchBench.pl --scenario small-iocs,huge --out report.md

The full run takes about an hour. The programs are not run by
`make runtests`.

## Components

- `searchBenchIoc` simulates many IOCs in one process, IOC *k* serving
  the PVs `sb<k>:0` ... on its own address 127.0.x.y.
  Search requests are broadcast to 127.255.255.255 and reach every IOC,
  like on a subnet. The IOCs reply like RSRV (optionally delayed), send
  beacons to the CA repeater, and serve TCP channel creation.
  Small IOCs are simulated by a bounded queue for incoming datagrams
  served at a limited rate (`-Q`, `-R`), dropping datagrams when full.
  IOCs can start late or reboot (`-e start:...`, `-e down:...`).
  A passive observer records the search load.
- `searchBenchClient` creates the channels and records connection
  changes in 100ms bins.
- `searchBench.pl` runs each scenario once per algorithm with a private
  caRepeater on its own ports (`--port`, default 25064/25065) and prints
  a Markdown comparison.

## Metrics

- *tN*: time until N% of the PVs of the IOCs concerned are connected,
  measured from client start, IOC start, or IOC restart.
- *search names/s*, *datagrams/s*: search load on the network,
  i.e. what every IOC has to process.
- *UDP datagrams lost in receive buffers*: system-wide drops during the
  run (`RcvbufErrors` in `/proc/net/snmp`), mostly search replies lost
  at the client.
- *datagrams dropped*: search requests dropped by small IOCs.

Real networks add latency, loss and switch buffers, and real IOCs take
longer to process requests, so absolute numbers only indicate trends.
