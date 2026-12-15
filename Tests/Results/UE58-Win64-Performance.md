# Replication performance and game FPS on UE 5.8.4

**At 300 actors the per-tick workers beat stock Unreal on server CPU cycles and RPC callback p95 in all three comparisons.** Median process cost fell from 874 to 763 million cycles/s (12.7% lower) and RPC p95 from 25.99 to 18.16 ms (30.1% lower). The return trip took about 35.6 ms in both modes. Property p95 was 1.06 ms higher and outbound payload traffic was 2.0% higher with the plugin. Both modes delivered all 2,520,000 timestamps across the three loads and passes.

**The CPU advantage depends on load.** In the quietest pass the whole server averaged 438.5 million cycles/s with per-tick workers and 464.2 with stock, a 5.5% saving. This weights the three loads by measured time. At 20 actors median CPU cost was 16.7% higher with the plugin. At 100 actors it was 35.7% lower by median, but the quietest pass had a 5.5% cost increase. Other work on the host overlapped the second and third native runs. Treat the 100-actor CPU difference as inconclusive. RPC p95 improved at 100 and 300 actors in every pass. At 20 actors the difference changed direction.

Use `tsrep.MaxTsPendingTickRate=0` for the per-tick behavior. The default remains 0.1 seconds. That mode saw 2,456,385 of 2,520,000 timestamps. It kept RPC p95 below 18 ms at each load while intermediate property values coalesced. Relative to [the prior build](UE58-Win64-Optimized.md), per-tick CPU and RPC p95 at 300 actors fell 42.9% and 65.2% respectively. Those historical runs had different background loads, so use the new paired measurements to judge the gap to Unreal.

## Results with 20 clients on one dedicated server

The CPU columns show millions of cycles per second. Process includes all server threads and the router. Game thread is a subset. RPC p95 measures time from the server step to the client callback. Echo p95 includes the trip back to the server. Observed counts distinct intermediate timestamps. Traffic combines both outbound transports.

| Actors | Mode | Process | Game thread | RPC p95 ms | Echo p95 ms | Property p95 ms | Observed | kB/s |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 20 | Stock | 198.09 | 179.88 | 17.52 | 34.03 | 17.64 | 100.00% | 137.04 |
| 20 | Per tick | 231.26 | 93.96 | 16.83 | 34.39 | 17.33 | 100.00% | 150.98 |
| 20 | 100 ms | 224.00 | 94.92 | 16.67 | 34.29 | 111.28 | 97.23% | 147.34 |
| 100 | Stock | 621.49 | 593.16 | 21.48 | 34.80 | 22.85 | 100.00% | 655.98 |
| 100 | Per tick | 399.57 | 119.03 | 16.64 | 34.45 | 19.43 | 100.00% | 691.21 |
| 100 | 100 ms | 346.88 | 120.44 | 16.95 | 34.53 | 98.66 | 97.66% | 671.74 |
| 300 | Stock | 873.80 | 852.38 | 25.99 | 35.63 | 28.28 | 100.00% | 1,980.20 |
| 300 | Per tick | 762.67 | 170.93 | 18.16 | 35.62 | 29.34 | 100.00% | 2,019.27 |
| 300 | 100 ms | 676.76 | 182.82 | 17.72 | 35.16 | 109.67 | 97.43% | 1,962.55 |

## Game frame rates

The server targeted 30 FPS and clients targeted 60 FPS. All 21 processes ran with `-nullrhi`. FPS counts game-world ticks with rendering disabled. World time measures work inside the server tick, including network flush. A lower world time leaves more time for other gameplay under a frame cap.

| Actors | Mode | Server FPS | Mean client FPS | Slowest client FPS | World mean ms | World p95 ms | Flush mean ms | Native scans/s |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 20 | Stock | 29.96 | 59.98 | 59.83 | 2.03 | 2.92 | 1.48 | 29.96 |
| 20 | Per tick | 29.73 | 59.99 | 59.89 | 0.92 | 1.55 | 0.42 | 1.00 |
| 20 | 100 ms | 29.74 | 60.00 | 59.94 | 0.92 | 1.52 | 0.41 | 1.00 |
| 100 | Stock | 29.92 | 59.96 | 59.84 | 7.22 | 15.23 | 5.88 | 29.92 |
| 100 | Per tick | 29.98 | 59.98 | 59.90 | 1.20 | 1.97 | 0.58 | 1.00 |
| 100 | 100 ms | 29.92 | 59.99 | 59.94 | 1.22 | 2.00 | 0.58 | 1.00 |
| 300 | Stock | 30.02 | 59.67 | 58.71 | 10.64 | 22.33 | 9.30 | 30.02 |
| 300 | Per tick | 29.88 | 60.01 | 59.94 | 1.77 | 3.49 | 0.90 | 1.00 |
| 300 | 100 ms | 29.86 | 60.00 | 59.92 | 1.93 | 3.46 | 0.99 | 1.00 |

Each client [records world tick end times](../Host/Source/RmtHost/RmtBenchmark.cpp) and counts frames in the same half-open time window as the server. The server sends the window boundaries during the drain. All clients use the same Windows performance counter. The mean and minimum are over 60 client phase averages per row. The minimum represents the slowest whole phase.

## Individual passes

The three load columns give **server Mcycles/s / RPC p95 ms**. The pass rate divides total measured server cycles by total measured time across the three loads. The background column is the peak sampled CPU utilization of other processes on the host after all clients joined. Samples are approximate and may include setup or shutdown.

| Pass | Mode | 20 actors | 100 actors | 300 actors | Pass Mcycles/s | Background |
| ---: | --- | ---: | ---: | ---: | ---: | ---: |
| 1 | Per tick | 217 / 16.8 | 389 / 13.9 | 710 / 17.5 | 438.5 | 0.39% |
| 1 | Stock | 190 / 15.0 | 369 / 19.4 | 833 / 26.0 | 464.2 | 0.39% |
| 1 | 100 ms | 218 / 16.7 | 347 / 16.1 | 737 / 17.7 | 433.9 | 0.97% |
| 2 | 100 ms | 224 / 16.7 | 339 / 17.1 | 677 / 17.9 | 413.4 | 0.49% |
| 2 | Stock | 277 / 19.4 | 621 / 21.5 | 874 / 25.7 | 590.9 | 6.79% |
| 2 | Per tick | 235 / 16.9 | 400 / 16.6 | 789 / 18.4 | 474.2 | 0.57% |
| 3 | Per tick | 231 / 16.8 | 404 / 17.0 | 763 / 18.2 | 465.9 | 0.47% |
| 3 | Stock | 198 / 17.5 | 655 / 24.8 | 1226 / 44.2 | 693.3 | 7.82% |
| 3 | 100 ms | 227 / 16.7 | 349 / 16.9 | 669 / 17.7 | 415.4 | 0.63% |

## Where the time went

At 300 actors the per-tick workers spent a median 244 million cycles/s on object properties, 159 million on the main send and receive worker, 10 million on the RPC worker and 12 million on variable and profiling workers. At 20 actors the main worker still required 34 million cycles/s. The separate router, secondary transport and worker scheduling add overhead even at light load. Group medians need not add to the process median.

- **RPC scheduling.** The [driver](../../Source/RepMultiThreads/Private/GameNetDriver.cpp) lets the RPC worker start before property comparison on frames between native scans. On native scan frames it publishes after registration and channel synchronization. Dedicated RPC work can run every frame even with the default 100 ms property interval. The [client worker](../../Source/RepMultiThreads/Private/TsRepThread_Client.cpp) waits for socket readability and detaches receive batches in FIFO order. Gameplay callbacks remain on the game thread.
- **Transport.** The [router](../../Source/RepMultiThreads/Private/TsRepRouter.cpp) transfers ordinary gameplay messages in process when the local registration matches. This removes an internal UDP hop in each direction. The public connection still uses UDP. The router validates routes, bounds incoming local storage at 1,024 frames and shares its global and per-client byte limits across wakeups in each 10 ms interval. Other dedicated servers retain the UDP path.
- **Property processing.** The [server workers](../../Source/RepMultiThreads/Private/TsRepThread_Server.cpp) detach raw values in one operation, reuse archive lookups across consecutive fields and gather whole-world keys once per pass. They submit up to 32 small records per player under one queue lock. Each record retains individual admission, priority, schema, session and reliability checks. The sender validates the live route once when promoting each record and again before transmission. Idle maintenance and disabled profiling do less work.

## Verification and interpretation

- Win64 Development Editor built without unity compilation. All 279 UE automation tests and five Python summary tests passed. The Shipping game executable compiled and linked. Runtime validation used Development Editor.
- IPv4 and IPv6 each passed six rounds on a dedicated server with 20 separate client processes. Each run verified 120 distinct reports, 2,400 actor-state checks and 6,000 client RPC callbacks. Those comprised 2,000 reliable multicasts, 2,000 unreliable pulses, 1,900 skip-owner calls and 100 owner-only calls. Live traces recorded the eight server workers and the client receive workers. Final object mutation and callback execution remained on the game thread.
- Both worker modes used `UGameNetDriver`. Every ten-second phase performed exactly ten native replication passes. This setting can delay ordinary Unreal properties and actor channel creation. The stock control used `UIpNetDriver`, native lifetime properties and native RPCs with Iris off. It ran one native pass per server frame.
- Each benchmark phase verified all final fields, reliable multicasts and echoes on every client. The nine reported runs completed 378,000 echoes. Intermediate property values may coalesce. Only observed stamps contribute to property latency.
- The [benchmark commands](../../README.md#compare-stock-unreal-replication-with-the-plugin) use UE 5.8.4 build 58902052, Windows 11, 14 physical cores, 20 logical processors and 64 GiB of RAM. Each run starts fresh processes on IPv4 loopback with a 2,000,000 byte/s connection speed. Each phase warms up for two seconds, then updates three integers and a timestamp per actor at 10 Hz for ten seconds. The server sends one reliable multicast per 20 actors per step. Every client checks the payload and echoes it through its owned actor.
- Counts sum the three passes. Client latency is the median of the 20 individual client percentiles for a phase. Echo percentiles cover all replies. The table takes the median of the three phase values for each mode and load. Latency includes scheduling and final drain. Traffic excludes IP and UDP headers, internal relay traffic and uplink. One kB is 1,000 bytes.
- Process cycles come from Windows `QueryProcessCycleTime` and include unrelated engine work. CPU frequency, background work and process scheduling affect the results. The CSV also retains `GetProcessTimes` CPU percentages, which were noisy for short bursts. These are shared-host loopback results. They do not establish performance over a WAN or in a rendered game.

## Capture selection

The first pass ran per-tick workers, stock, then default workers. A separate compiler job overlapped the reverse pass, reaching 31.58% background CPU in a sample. The [original measurements](UE58-Win64-Performance-original.csv) retain both passes. We repeated the entire reverse order with the same settings and used that repeat as pass two. Other Unreal activity overlapped portions of the second and third stock runs. We kept the repeated pass and added a third complete pass in the original order. Use `-Pairs 3` to reproduce the reported order. The only source change between the reported passes enclosed a statistics macro in braces so it compiled when Shipping stripped that macro. A preliminary run before this series failed the clean-exit check after one native client closed its log. The benchmark now staggers client exits after all timings have stopped.

[Phase data](UE58-Win64-Performance.csv) · [Worker cycles](UE58-Win64-Performance-worker-cycles.csv) · [Compression totals including setup](UE58-Win64-Performance-compression.csv) · [Previous build](UE58-Win64-Optimized.md)
