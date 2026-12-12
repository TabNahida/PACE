# Cross-worker wake requests and delivery latency

`pace_profile_wakeups` models a network worker handing a sequence of packet descriptors to a second worker,
which checks their order and returns credits. Both workers run an event loop. Each invocation selects one
profile and writes one JSON object.

```sh
xmake f -m release --components=y --profiling=n --sanitizers=n -y
xmake pace_profile_wakeups
xmake run pace_profile_wakeups throughput
xmake run pace_profile_wakeups low-memory
xmake run pace_profile_wakeups low-power
xmake run pace_profile_wakeups balanced
```

Use the same build and I/O backend for every profile. Run multiple trials sequentially, rotating the order on
an otherwise idle host. Compare medians and the spread of individual trials. Record the machine, OS, compiler
and commit with the results.

## Workload

Each of 128 rounds starts with a 5 ms timer on the source worker. All previous traffic has drained and both
workers are free to block. The source posts one probe and waits for its acknowledgement. It then forwards
1,024 more descriptors with at most 32 outstanding. Each acknowledgement returns one credit. Each handoff in
either direction uses `io_context::post`. The producer and consumer run concurrently during a burst.

The expected total is 262,400 callbacks, counting both directions and excluding timers. The program checks
the sequence at both endpoints and fails on incomplete delivery. A ten-second watchdog bounds the run.
The descriptor consists of a sequence number and timestamp. Packet copying, kernel networking and protocol
processing are outside this workload.

## Reading the metrics

| JSON field | Scope |
|---|---|
| `wall_ns` | From scheduling the first quiet interval through the last acknowledgement. Includes all 128 quiet intervals. Excludes startup, shutdown, sorting and output. |
| `cpu_ns` | Combined process user and system CPU time across the same phase, sampled with `getrusage(RUSAGE_SELF)` at microsecond precision and converted to nanoseconds. |
| `voluntary_cs`, `involuntary_cs` | Process context switch deltas reported by `getrusage` (`ru_nvcsw`, `ru_nivcsw`). Interpret within one OS. |
| `interrupt_wakeups` | On macOS, the process interrupt wakeup delta from `proc_pid_rusage` (`ri_interrupt_wkups`). Linux reports `null` here. |
| `inbox_wake_requests` | Both workers' total inbox requests to wake the poller. No startup callbacks use the inbox. Timer and shutdown wakeups are excluded. Several posts can share a request. |
| `latency_p50_ns`, `latency_p99_ns` | One-way elapsed time from just before each post through sequence validation in its callback, pooled across all 262,400 posts. Includes enqueue and queue residence. |
| `idle_p99_ns` | The 128 forward probes after a quiet interval. Excludes the quiet interval and probe acknowledgements. |
| `busy_p99_ns` | All 262,144 handoffs in the pipelined phase, in both directions. |

Percentiles use nearest ranks. Missing system counters are `null`, including CPU and context switch counts on
Windows. An inbox request can reach an already running worker. The OS interrupt counter also includes events
such as timers. Compare these counters independently alongside CPU time and tail latency. Device energy savings
require a separate energy measurement.
