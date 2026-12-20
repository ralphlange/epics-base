### New search algorithm for the CA client library

The CA client library can now schedule its name resolution (search) requests
using the algorithm of the
[PV Name Resolution specification](https://docs.epics-controls.org/en/latest/pv-access/PV-Name-Resolution.html)
that is used by pvAccess.
It is selected at run time by setting the new environment variable
`EPICS_CA_SEARCH_ALGORITHM` to `RING`;
the default `LEGACY` keeps the existing algorithm.

With `RING`, unresolved channels are kept in a ring of 30 buckets,
one of which is drained every second.
Channels created within 10 milliseconds of each other are searched for
together in shared datagrams, then again after 1, 2, 4, 7, 11, ... seconds
(linear backoff), reaching a fixed period of 30 seconds after about 7 minutes.
When a beacon anomaly shows that a server has (re)started,
all unresolved channels are searched for once more within about 6 seconds,
without resetting their backoff.
Going beyond the specification, the search requests are paced:
like TCP's congestion window, a window adapted to the replies received
limits the number of names searched for but neither answered nor
given up on yet.
Small IOCs and the client's own receive buffer are not overwhelmed
by bursts, and replies that CA gateways send late (once they have
connected the PV upstream) are not taken for losses,
which makes chains of gateways much faster when they use `RING` too.
A backlog of channels found but not yet connected slows the search down,
so that it does not outrun the client's own channel creation.
While (hardly) none of the searches are answered, e.g. during a long outage,
the search rate is limited to what it takes to search for every unresolved
channel once per `EPICS_CA_MAX_SEARCH_PERIOD` (but at least 100 names per
second), except during the fast search after a beacon anomaly: searching
faster would find nothing, and CA gateways would multiply that load on the
way to the IOCs.

The new API call `ca_search_hurry_up()` lets an application ask for
an expedited search of all unresolved channels, e.g. after creating
a large batch of channels.
It is advisory; with `RING`, calls within 30 seconds of the previous one
are ignored.
