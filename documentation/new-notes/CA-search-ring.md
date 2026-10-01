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
Going beyond the specification, the search requests are paced,
adapting the number of datagrams per round trip to the replies received,
so that small IOCs and the client's own receive buffer
are not overwhelmed by bursts.
`EPICS_CA_MAX_SEARCH_PERIOD` only applies to the `LEGACY` algorithm.

The new API call `ca_search_hurry_up()` lets an application ask for
an expedited search of all unresolved channels, e.g. after creating
a large batch of channels.
It is advisory; with `RING`, calls within 30 seconds of the previous one
are ignored.
