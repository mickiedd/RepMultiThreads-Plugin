# Twenty-client replication optimization on UE 5.8.4

**At 300 actors the per-tick plugin used 25.7% fewer server cycles, sent 37.8% fewer outbound bytes and reduced property p95 by 51.3% relative to the [previous build](UE58-Win64-20Clients.md).** It delivered all 1,200,000 offered timestamps. RPC p95 fell 39% at 20 actors and 37% at 100 actors. At 300 actors the difference was under 1% for both RPC callbacks and round trips.

**Stock Unreal still had lower total CPU and one-way latency.** In the new comparison at 300 actors the plugin used 15.1% more server cycles and 2.0% more outbound payload bandwidth. Its property and RPC callbacks arrived 6.9 and 10.9 ms later at p95. It reduced game-thread cycles by 80.2% and mean world time from 14.98 to 2.38 ms. The plugin sent 4,897 packets/s against stock's 2,364. Compression reduced payload size while leaving most packet processing, routing and callback scheduling in place.

## Results on one dedicated server with 20 clients

Use `tsrep.MaxTsPendingTickRate=0` for the per-tick results. The default remains 0.1 seconds. Both worker modes used eight replication workers, with **exactly ten native actor scans per ten-second phase**. The stock control ran one scan per frame. All 18 phases verified every final property, every reliable multicast and all 252,000 expected echoes.

“Before” uses both measured passes from commit `061770f`. “After” and stock use the new two-pass comparison. Observed is the percentage of distinct client timestamps. CPU columns are millions of cycles per second.

| Actors | Mode | Observed | Property p95 ms | RPC p95 ms | Echo p95 ms | World mean ms | Game thread | Process | kB/s |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 20 | Stock | 100.00% | 17.5 | 17.4 | 34.0 | 2.61 | 229.3 | 250.5 | 137.2 |
| 20 | Per tick, before | 99.50% | 90.5 | 53.8 | 83.5 | 1.29 | 130.0 | 440.3 | 225.8 |
| 20 | Per tick, after | 100.00% | 34.0 | 32.9 | 74.4 | 1.37 | 131.5 | 377.4 | 152.7 |
| 20 | 100 ms, before | 48.12% | 137.1 | 142.4 | 169.2 | 1.28 | 119.0 | 334.7 | 117.7 |
| 20 | 100 ms, after | 97.31% | 118.1 | 112.8 | 135.4 | 1.22 | 125.4 | 347.6 | 147.4 |
| 100 | Stock | 100.00% | 22.1 | 21.4 | 34.6 | 5.49 | 449.9 | 471.8 | 656.2 |
| 100 | Per tick, before | 100.00% | 88.6 | 51.9 | 68.1 | 1.54 | 151.6 | 824.6 | 1,088.0 |
| 100 | Per tick, after | 100.00% | 33.3 | 32.6 | 67.9 | 1.67 | 164.7 | 704.2 | 690.4 |
| 100 | 100 ms, before | 48.75% | 135.7 | 133.4 | 167.8 | 1.82 | 184.9 | 694.2 | 550.1 |
| 100 | 100 ms, after | 98.41% | 116.8 | 111.0 | 135.3 | 1.84 | 182.0 | 666.7 | 677.9 |
| 300 | Stock | 100.00% | 44.9 | 41.3 | 71.8 | 14.98 | 1133.8 | 1160.1 | 1,981.7 |
| 300 | Per tick, before | 99.96% | 106.5 | 52.6 | 69.5 | 2.45 | 230.5 | 1795.5 | 3,249.3 |
| 300 | Per tick, after | 100.00% | 51.8 | 52.2 | 69.2 | 2.38 | 224.5 | 1334.8 | 2,021.6 |
| 300 | 100 ms, before | 48.75% | 148.1 | 136.0 | 168.1 | 2.89 | 281.9 | 1415.1 | 1,620.7 |
| 300 | 100 ms, after | 98.04% | 132.0 | 116.6 | 135.4 | 2.49 | 238.5 | 1127.3 | 1,987.9 |

With the default 100 ms interval, 300-actor coverage rose from 584,947 to 1,176,530 of 1,200,000 timestamps. Total bandwidth rose 22.7% as the clients received roughly twice as many updates. For the same offered workload, dividing all traffic by observed states gives about 55 versus 34 bytes per observed state. Whole-process cycles per observed state fell by about 60%. These ratios include RPCs and primary traffic.

## Measured costs and controls

[All phase measurements](UE58-Win64-Optimized.csv) · [Worker cycles](UE58-Win64-Optimized-worker-cycles.csv) · [Compression totals](UE58-Win64-Optimized-compression.csv) · [Additional captures](UE58-Win64-Optimized-Diagnostics.csv)

The four property workers together were the largest measured worker cost. The table compares the original plugin rerun with the same benchmark instrumentation against both final passes. Values are Mcycles/s at 300 actors in per-tick mode.

| Build | Property workers | Send worker | RPC worker | Variables and profiling | Whole process |
| --- | ---: | ---: | ---: | ---: | ---: |
| Original rerun | 794.3 | 301.3 | 17.7 | 23.8 | 1,765.9 |
| Final pass 1 | 483.2 | 210.6 | 13.9 | 22.9 | 1,169.4 |
| Final pass 2 | 592.4 | 290.8 | 19.2 | 30.3 | 1,500.2 |

The original per-tick rerun delivered 99.65% of timestamps at 300 actors with 103.8 ms property p95 and 52.7 ms RPC p95. It confirms the direction of the CPU and property improvements. The individual changes to scheduling, lookup and allocation were tested together, so these measurements cannot assign each change a separate percentage.

With `-DisableCompression`, all 42,000 echoes passed and 99.992% of the 300-actor timestamps arrived. Outbound payloads at 300 actors rose from 2,022 to 3,254 kB/s. Across the four final worker runs, compression reduced the bytes in full packets from 215,381,471 to 133,209,305. The log counted 248,360 compressed packets out of 329,487. The compression-off run overlapped substantial background work, so it gives a useful byte comparison but a poor estimate of codec CPU cost.

The diagnostic CSV also contains the intermediate implementation before the last router and archive changes, with compression both enabled and disabled. These exploratory runs and the two single-run controls are excluded from the paired results. The benchmark source and metrics were identical on the two hosts. Only the final smoke-test host includes the new native struct.

## Variation across the two final passes at 300 actors

| Mode | Pass | FPS | Server Mcycles/s | Property p95 ms | RPC p95 ms | Echo p95 ms | Other CPU, median % |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Stock | 1 | 29.64 | 970 | 33.1 | 30.4 | 55.4 | 1.21 |
| Stock | 2 | 27.86 | 1,350 | 56.7 | 52.2 | 88.2 | 4.26 |
| Per tick | 1 | 29.95 | 1,169 | 45.0 | 49.1 | 68.2 | 0.29 |
| Per tick | 2 | 29.87 | 1,500 | 58.7 | 55.2 | 70.2 | 4.08 |
| 100 ms | 1 | 29.89 | 1,190 | 140.7 | 112.5 | 134.8 | 4.40 |
| 100 ms | 2 | 29.95 | 1,064 | 123.3 | 120.6 | 136.0 | 2.71 |

Other CPU is the median share of machine CPU used by other processes across the entire run, excluding samples shorter than two seconds. Other Unreal sessions and builds overlapped parts of the test. Both stock and per-tick worker measurements were slower on pass two. Their echo latency ordering changed between passes. Two samples cannot establish a consistent advantage in round-trip latency.

The CPU comparisons use Windows process and thread cycle counters. The separate kernel and user time counters in the CSV can report zero for active short bursts. At 300 actors their per-tick median rose from 3.90% to 5.15% of a logical processor despite fewer counted cycles. The measurements support a reduction in cycles, with no precise claim about CPU utilization.

## What was costing time and bytes

- **Scheduling.** The driver published its frame before comparison finished. A worker could consume the frame before its inputs arrived. The old property frequency gate then started its delay at the first change, even for an idle property. [The driver](../../Source/RepMultiThreads/Private/GameNetDriver.cpp) now publishes after comparison and channel synchronization. [The workers](../../Source/RepMultiThreads/Private/TsRepThread.cpp) wake on published frames and completed send batches, with timed waits for maintenance. Frequency checks now use the recipient's last serialization time. The default 100 ms gate can still combine changes.
- **Router delay.** When the same process owned the public router, it polled for incoming packets before submitting the local batch. The batch then had to wait for the next 10 ms router iteration. [The router](../../Source/RepMultiThreads/Private/TsRepRouter.cpp) now submits first so the normal validation and egress scheduler can run in the same iteration. The queue budgets and session checks still apply.
- **Repeated work.** Four workers prepare updates for different recipients. [Archive writes](../../Source/RepMultiThreads/Private/TsRepArchive.cpp) now resolve a scalar key once, update recipient dirty bits in place and reuse small serialized deltas with matching filtered property masks within a single traversal. Each recipient retains its own ACK state and policy checks. Small values and common messages use inline storage. The sender [drains up to 32 items per lock](../../Source/RepMultiThreads/Public/TsRepClientFlowControl.h) in round-robin order. Disabled profiling and reader traces skip diagnostic string formatting. Recovery indexes discard their oldest entries without shifting the entire history on every eviction.
- **Wire overhead.** The secondary transport carries its own actor IDs, schema, change masks, framing and reliability metadata alongside Unreal's primary connection. Repeated layouts compress well in this workload. [The optional LZ4 block](../../Source/RepMultiThreads/Private/TsRepPacketCompression.h) uses UE's bundled codec. A session-validated live peer must advertise support. Only full packets of at least 160 payload bytes qualify, and the complete encoded form must save at least 16 bytes. CRC covers the wire bytes. Decoding checks the declared size and block length. Divided packets, replays and peers without the feature retain their original formats.

## Verification

- The Win64 Development Editor build used a clean generated UE 5.8.4 project and disabled unity compilation. All 275 automation tests passed. Tests cover filtered delta reuse, packet and handshake validation, queue ordering, rate limiting, writer storage, deferred strings and native structs. The Win64 Shipping game target also compiled and linked. Shipping runtime behavior was not tested.
- IPv4 and IPv6 each ran one dedicated server with 20 separate game clients. Each family passed six rounds, 120 distinct client reports and 2,400 actor-state checks. The 6,000 checked RPCs per family comprised 2,000 reliable multicasts, 2,000 unreliable pulses, 1,900 skip-owner calls and 100 owner-only calls. The logs showed all eight server workers and each client's receive worker handling live traffic. Both runs recorded zero resends.
- The [network probe](../Host/Source/RmtHost/RmtGameMode.h) now alternates a three-byte native struct between nonzero and all-zero data. Previously a valid zero reset could be lost and allocator padding could make an unchanged payload look dirty. Each client checked both values and the exact notification count. Native retries compare decoded object state. A deferred string now retains its own text until registration.
- The [benchmark driver](../Host/Source/RmtHost/RmtBenchMetrics.cpp) verifies native passes using Unreal's replication frame counter during each flush and the plugin's own counter. The worker driver still gates all ordinary actor channels at 1 Hz. This can delay spawning, relevancy, movement and normal lifetime properties. Only fields and calls using the plugin take the worker path. Comparison, final assignment and callbacks still run on the game thread.

## How to reproduce and read the numbers

Use the [benchmark commands](../../README.md#compare-stock-unreal-replication-with-the-plugin). The run used UE 5.8.4 build 58902052 on Windows 11 with 14 physical cores, 20 logical processors and 64 GiB RAM. Each run started a fresh headless dedicated server and 20 headless clients on IPv4 loopback. All runtime checks used the Development Editor. Server and client caps were 30 and 60 FPS. Each connection used a 2,000,000 byte/s speed setting. Stock used `UIpNetDriver`, native lifetime properties and RPCs with Iris off.

The first pass ran per-tick workers, stock and default workers. The second pass reversed that order. Each run increased the actor count in batches of eight. After verifying initial state, each phase warmed up for two seconds, then ran for ten seconds at 10 updates/s. Each update changed three integers and a 64-bit timestamp per actor, and sent a reliable multicast per group of 20 actors. Each recipient validated the call and echoed it through its owned actor.

Counts cover both passes. Other values are medians of the two phase measurements. Each phase's property and RPC p95 is the median of individual client p95s. Echo p95 covers all replies. Latency starts when the server generates the change and includes callback scheduling and final drain. Only observed timestamps contribute. The observed percentage measures intermediate state coverage and can fall through coalescing. Final state and reliable delivery are separate requirements.

World time includes flush time. Windows cycle counts vary with CPU frequency and include unrelated server tasks. The process column includes the router and game thread. Worker group counters cover only the eight workers, sampled at phase boundaries. Traffic counts primary and secondary outbound UDP payloads after packet handling. It excludes IP and UDP headers, internal loopback forwarding and uplink. One kB is 1,000 bytes. The compression log uses a different window and includes full-packet payloads from setup and warmup.

This is a short shared-host comparison on lossless loopback. Unreliable delivery, WAN latency, bandwidth savings on less repetitive data and production capacity require separate measurements.
