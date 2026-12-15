# Twenty clients on one UE 5.8.4 dedicated server

**Both worker modes ran exactly 10 native actor passes per 10-second phase while the dedicated server held close to 30 FPS.** Stock Unreal ran 299 or 300 passes per phase. All 18 phases completed. All 20 clients verified every final field, received every reliable multicast and returned all 252,000 expected echoes across the six runs.

At **100 actors**, stock Unreal and per-tick workers both delivered all 400,000 timestamped updates. Per-tick workers reduced mean world time by 66% and game-thread cycles by 60%. The whole server used 2.09 times as many cycles and sent 66% more bytes. Property p95 rose from 20.37 to 88.58 ms. Per-tick workers freed game-thread time. Stock Unreal had lower latency and overall server cost on this host.

## What runs once per second

[UGameNetDriver::ServerReplicateActors](../../Source/RepMultiThreads/Private/GameNetDriver.cpp) gates the dedicated worker driver's native actor scan. The first pass runs immediately. Unreal receives the accumulated simulation delta on later passes. A hitch never triggers a burst of catch-up scans. Both worker modes use this driver, with no forced actor updates in the worker workload. The control uses the stock IP driver with Iris off, native lifetime properties and Unreal RPCs.

The native pass still opens actor channels, establishes actor identity and updates relevancy. Spawns, movement and ordinary Unreal properties can wait until a subsequent pass. Connection flushing, acknowledgments and plugin processing continue between passes. Unreal RPCs can still send outside the scan. Automatic comparisons, property application, notifications and RPC implementations still use the game thread.

The [server counters](../Host/Source/RmtHost/RmtBenchMetrics.cpp) measure the change in Unreal's replication frame number inside each network flush. This excludes increments caused by gameplay RPCs opening channels outside the flush. The test checks those counts against the plugin's pass counter or the number of stock server frames. See [all 18 measured phases](UE58-Win64-20Clients.csv).

## Delivery and callback latency

The `Workers` mode uses the default 100 ms pending interval. `WorkersTick` sets `tsrep.MaxTsPendingTickRate=0` to allow processing each server tick. Both run eight replication workers. Each timestamp identifies one distinct actor update on one client. Intermediate property changes can coalesce, so this percentage alone cannot measure packet loss.

| Actors | Mode | Timestamps observed | Property p95 (ms) | RPC p95 (ms) | Round trip p95 (ms) |
| ---: | --- | ---: | ---: | ---: | ---: |
| 20 | Native | 80,000 / 80,000 (100.00%) | 18.08 | 17.98 | 34.08 |
| 20 | Workers | 38,500 / 80,000 (48.12%) | 137.08 | 142.39 | 169.22 |
| 20 | WorkersTick | 79,600 / 80,000 (99.50%) | 90.54 | 53.83 | 83.51 |
| 100 | Native | 400,000 / 400,000 (100.00%) | 20.37 | 19.97 | 34.41 |
| 100 | Workers | 195,000 / 400,000 (48.75%) | 135.73 | 133.39 | 167.77 |
| 100 | WorkersTick | 400,000 / 400,000 (100.00%) | 88.58 | 51.86 | 68.08 |
| 300 | Native | 1,200,000 / 1,200,000 (100.00%) | 30.47 | 25.80 | 36.22 |
| 300 | Workers | 584,947 / 1,200,000 (48.75%) | 148.12 | 136.03 | 168.13 |
| 300 | WorkersTick | 1,199,470 / 1,200,000 (99.96%) | 106.52 | 52.56 | 69.52 |

A separate diagnostic kept the default worker interval and disabled only the property frequency limiter. Clients observed 95.00%, 97.25% and 93.35% of offered timestamps at 20, 100 and 300 actors respectively. All 42,000 reliable calls and echoes passed. Each phase again recorded ten native passes. This single run is excluded from the paired results. Repeat with `-Modes Workers -Pairs 1 -DisableFrequencyLimit`.

## Dedicated server timing and traffic

| Actors | Mode | FPS | Native Hz | World mean (ms) | World p95 (ms) | Flush mean (ms) | Game thread (Mcycles/s) | Process (Mcycles/s) | Outbound (kB/s) |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 20 | Native | 29.96 | 29.961 | 2.345 | 3.864 | 1.758 | 206.5 | 225.5 | 137.0 |
| 20 | Workers | 29.59 | 0.998 | 1.280 | 1.839 | 0.630 | 119.0 | 334.7 | 117.7 |
| 20 | WorkersTick | 29.67 | 0.999 | 1.289 | 2.167 | 0.571 | 130.0 | 440.3 | 225.8 |
| 100 | Native | 29.87 | 29.871 | 4.571 | 8.328 | 3.804 | 375.8 | 395.2 | 655.3 |
| 100 | Workers | 29.97 | 0.999 | 1.818 | 3.335 | 0.911 | 184.9 | 694.2 | 550.1 |
| 100 | WorkersTick | 29.97 | 0.999 | 1.536 | 2.511 | 0.754 | 151.6 | 824.6 | 1,088.0 |
| 300 | Native | 29.98 | 29.977 | 11.090 | 24.050 | 9.670 | 884.9 | 908.0 | 1,983.7 |
| 300 | Workers | 29.94 | 0.998 | 2.892 | 6.332 | 1.582 | 281.9 | 1415.1 | 1,620.7 |
| 300 | WorkersTick | 29.96 | 0.999 | 2.445 | 5.139 | 1.342 | 230.5 | 1795.5 | 3,249.3 |

At 300 actors, per-tick workers reduced mean world time by 8.64 ms and game-thread cycles by 74%. They used 98% more server process cycles and 64% more outbound bandwidth. Clients saw 530 fewer intermediate timestamps out of 1.2 million, with all final values correct. The default interval coalesced roughly half the changes across the three loads, which accounts for some of its lower traffic.

## Network regression

The first 20-client test stalled on six clients during the second round. Packet merging now accounts for all bunch headers and assigns reliability IDs according to the complete packet. Interleaved RPC processing charges recipients for their own work and respects the shared deadline. Continuous writes preserve the original pending property's age. The send worker drains its bounded queue between serialization passes.

Early 300-actor tests also exposed disconnects. Later reliable packets could overtake earlier RPCs, and deferred recovery could count new traffic as part of an old gap. Fresh reliable IDs now stay in one router queue after assignment. Deferred recovery uses the range seen at admission. The final runs retained the original delivery assertions and recovery limits.

All 264 automation tests passed. The IPv4 and IPv6 network tests each used a fresh server and 20 clients for six rounds. Each test verified 120 unique owner reports, 2,400 actor states, 2,000 reliable multicasts, 2,000 unreliable pulses, 1,900 skip-owner calls and 100 owner-only calls. Trace checks matched actual operations to eight server workers and all 20 client receive workers. Unreliable delivery on loopback gives no guarantee on a lossy network.

The [separate diagnostic captures](UE58-Win64-20Clients-Diagnostics.csv) include the frequency limiter run and two additional burst runs. With `-Modes WorkersTick,Workers -Pairs 1 -SetupBatch 4095`, the server created the final 200 actors in one tick. Both worker modes completed all three loads with all 20 clients, 84,000 reliable deliveries and 84,000 echoes in total. The burst runs are excluded from the timing comparison.

## Method and limits

- [Reproduction instructions](../../README.md#compare-stock-unreal-replication-with-the-plugin). Captured on 2026-12-15 with UE 5.8.4 build 58902052, Win64 Development Editor, Windows 11, 14 physical cores, 20 logical processors and 64 GiB RAM. Win64 Shipping also compiled and linked. All runtime checks used the Development Editor with the null renderer.
- Each run used one fresh headless dedicated server and 20 independent headless game processes on the same machine over IPv4 loopback. The benchmark capped the server at 30 FPS and clients at 60 FPS. It disabled plugin profiling, set each connection to 2,000,000 bytes/s and verified unique peer indices, driver, worker count and clean exits across 126 logs.
- The first pass ran Workers, Native and WorkersTick. The second reversed this order. Each run increased the actor count from 20 to 100 to 300, adding up to eight per tick. Clients verified ownership and initial state before a two-second warmup. Each timed phase changed three integers and one 64-bit timestamp per actor at 10 Hz for ten seconds. Every step sent one reliable multicast per group of 20 actors and each client returned a reliable echo through its owned actor.
- Counts sum both passes. Other metrics use the median of the two phase results. Each phase uses the median of individual client p95 values. Echo p95 covers all replies. Latency starts at the server update and includes scheduling through delivery, including any final drain. Only observed states contribute.
- World timing includes network flush. Windows CPU cycles include other work in that server process and vary with clock frequency. The second default Workers pass overlapped compiler activity, with one sample of competing activity reaching 16.68% of machine CPU. Both passes are included. These short shared-host measurements cannot establish production capacity.
- Outbound traffic includes primary and secondary UDP payloads after packet handling. IP and UDP headers, internal forwarding and uplink are excluded. One kB is 1,000 bytes.
- The [earlier five-client measurements](UE58-Win64.md) used a different revision that ran the native actor pass every frame in both modes. Use the results above to compare modes at a fixed client count.
