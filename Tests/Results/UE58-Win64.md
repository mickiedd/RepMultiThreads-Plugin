# Five-client replication benchmarks on UE 5.8.4

> Historical results from the build before the 1 Hz native actor limit. The [20-client rerun](UE58-Win64-20Clients.md) covers the updated driver, transport fixes and 300-actor regression test.

**Native Unreal delivered the lowest latency and used the fewest server CPU cycles at both tested loads.** At 100 actors, running RepMultiThreads every server tick saved 0.23 ms per world tick (15%) and about 10% of game-thread cycles. The whole server process used 2.19 times as many cycles and sent 65% more data than native. At 20 actors even the world tick took longer with per-tick workers.

The default plugin passed final-state and reliable RPC checks, but clients saw only 1.36% of the timestamped changes at 100 actors. Its low traffic reflects substantially fewer intermediate updates. Compare **Native** with **WorkersTick** for equal observed update counts.

## Measured delivery

| Actors | Mode | Distinct timestamps observed | Property p95 (ms) | RPC to client p95 (ms) | RPC round trip p95 (ms) |
| ---: | --- | ---: | ---: | ---: | ---: |
| 20 | Native | 20,000 / 20,000 | 16.79 | 16.71 | 34.35 |
| 20 | Workers | 280 / 20,000 | 238.32 | 209.73 | 250.54 |
| 20 | WorkersTick | 20,000 / 20,000 | 115.59 | 79.82 | 100.99 |
| 100 | Native | 100,000 / 100,000 | 14.38 | 14.04 | 34.10 |
| 100 | Workers | 1,364 / 100,000 | 285.19 | 209.50 | 249.99 |
| 100 | WorkersTick | 100,000 / 100,000 | 117.38 | 82.17 | 101.01 |

Each mode completed two passes. Together the six runs verified all 18,000 reliable client deliveries and 18,000 server echoes, with no duplicates. All clients verified all four fields on every actor at the end of each phase. A timestamp counts one distinct actor state seen by a client. Replicated properties can combine intermediate changes, so this percentage does not measure packet loss.

## Dedicated server cost

| Actors | Mode | World mean (ms) | World p95 (ms) | Flush mean (ms) | Game thread (Mcycles/s) | Process (Mcycles/s) | Outbound (kB/s) |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 20 | Native | 0.813 | 1.316 | 0.448 | 85.3 | 103.1 | 34.2 |
| 20 | Workers | 0.810 | 1.256 | 0.462 | 86.6 | 173.8 | 5.1 |
| 20 | WorkersTick | 0.891 | 1.560 | 0.501 | 94.3 | 227.9 | 57.0 |
| 100 | Native | 1.569 | 3.034 | 1.119 | 145.9 | 162.9 | 163.2 |
| 100 | Workers | 1.446 | 2.536 | 1.043 | 141.4 | 272.4 | 11.7 |
| 100 | WorkersTick | 1.339 | 2.096 | 0.962 | 131.2 | 357.3 | 269.2 |

World ticks include the network flush. The server ran near its 30 FPS cap throughout. The elapsed time saved per tick does not establish a higher maximum player count. Windows process and game-thread cycle counters include other work in that process and vary with CPU frequency. The [individual phase data](UE58-Win64.csv) also contains Windows CPU time percentages, which have coarse resolution on these short runs.

## Separate diagnostic runs

With the 100 ms pending interval unchanged, disabling the property frequency limiter increased observed timestamps from 1.36% to **95.0% and 93.8%** at 100 actors. All echoes returned. Property p95 remained 229 and 207 ms. These runs isolate an important contributor to the coalescing. The benchmark leaves the plugin defaults unchanged.

The [change tracker](../../Source/RepMultiThreads/Public/TsRepArchive.h#L295) refreshes the timestamp when a pending property becomes dirty again. The [frequency check](../../Source/RepMultiThreads/Private/TsRepArchive.cpp#L3461) tests the age of that change. When each pending pass sees a fresh value, the age can stay below the threshold until updates stop. This is consistent with the final values arriving during the drain.

## 300-actor stress test

The server stepped from 20 to 100 to 300 actors, setting up eight actors per tick before warmup. The following results cover the last phase only. Neither failed run contributed timing or traffic estimates.

| Mode | Completed attempts | Observed timestamps | Reliable echoes | Property / RPC p95 (ms) | World mean (ms) | Process (Mcycles/s) | Outbound (kB/s) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Native | 1 / 1 | 150,000 / 150,000 | 7,500 / 7,500 | 17.85 / 17.22 | 3.609 | 331.5 | 493.2 |
| Workers | 1 / 1 | 2,100 / 150,000 | 7,500 / 7,500 | 220.64 / 220.10 | 2.904 | 489.4 | 29.0 |
| WorkersTick | 0 / 2 | Incomplete | Incomplete | — | — | — | — |

The first WorkersTick attempt retired an overloaded endpoint. Four clients finished. On retry the server closed a connection after a reliable sequence gap of 305. Other CPU activity reached 19.68% earlier in that retry. In a separate burst test, adding all 200 new actors in one tick triggered reliable sequence gaps in both plugin modes. The underlying transport failure remains unresolved. These observations do not establish a universal actor limit.

The default-mode burst logs show why the reported gap needs care. A client expected sequence 1021, saw 1040 and eventually processed 1021. By the time the [server handled the report](../../Source/RepMultiThreads/Private/TsRepThread_Reliability.cpp#L2267), its sequence had reached 1225. It calculated a backlog of 205 and closed the connection. This example shows out-of-order delivery. The backlog alone cannot establish how many packets were lost.

## Method and scope

- Captured 2026-12-15 on Windows 11 Pro, UE 5.8.4 build 58902052, 14 physical cores, 20 logical processors and 64 GiB of installed memory. One headless Development Editor dedicated server and five independent clients shared the machine over IPv4 loopback. Clients ran with a 60 FPS cap and 2,000,000 bytes/s per connection.
- Native used Unreal's IP driver, lifetime properties and Unreal RPCs with Iris off. Workers used the plugin macros and eight workers with the default 100 ms pending interval. WorkersTick allowed a pending pass each tick. Worker profiling was off. The harness verified the actual driver and worker count.
- Each phase used a two-second warmup and 10 seconds at 10 changes/s per always-relevant actor. Each step changed three 32-bit integers and one 64-bit timestamp per actor, with one reliable multicast per group of up to 20 actors. Every client echoed each event through its own actor.
- Counts sum both passes. Timings and rates use the median of the two phase measurements. Client latency uses the median of the five client percentiles in each phase. RPC round trips cover all replies on the server. Latency includes scheduling from the server step to the callback and covers observed samples only. The final drain can extend past the measured server window.
- Outbound bytes combine primary payloads after packet handling with successful secondary sends to clients. IP and UDP headers, internal forwarding and client uplink are excluded. One kB equals 1,000 bytes.
- The first pass ran WorkersTick, Native and Workers. The second reversed that order. We replaced one Workers run whose sampled background CPU exceeded 15% after startup (peak 28.25%). The standalone replacement peaked at 8.52%. The other selected runs peaked at or below 9.46%. Background snapshots are estimates. Two short passes on a shared machine describe this workload only.

See the [runner instructions](../../README.md#compare-stock-unreal-replication-with-the-plugin) to repeat the comparison, disable the limiter or reproduce the stress workload. The CSV separates the main comparison, limiter checks and completed stress phases. Its source column identifies the capture directory.
