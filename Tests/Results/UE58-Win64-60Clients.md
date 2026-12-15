# Sixty uncapped clients on one UE 5.8.4 dedicated server

**The per-tick workers used less outbound bandwidth and delivered faster RPC callbacks at all three loads. Whole-server CPU cycles per second remained higher than stock Unreal.** At 20 and 100 active actors, outbound payload fell by 56.7% and 60.9%, and RPC p95 fell by 43.4% and 32.1%. Whole-server cycles per second rose by 5.7% and 26.7%. Each of those comparisons went in the same direction in both passes.

The server spent 83.0% fewer cycles per frame at 20 actors and 86.6% fewer at 100. It ran more frames and spent more CPU per gameplay update. At 100 actors the server averaged 326.8 FPS with workers versus 33.9 with stock. Mean client FPS dropped from 91.1 to 70.9. At 300 actors the worker server sustained the 10 Hz workload while the stock server averaged 7.11 steps per second.

All four runs passed. Clients returned **504,000 of 504,000 reliable echoes** and verified the final state of every actor. Workers delivered 99.70% of distinct property timestamps at 100 actors and 100% at 20 and 300 actors. All 3,585 unseen intermediate values were in the first worker pass. This test allows property changes to coalesce, so the counts alone cannot establish packet loss.

## Dedicated server cost and outbound traffic

Process includes the game thread, replication workers, router and other dedicated server threads. Mcycles/s measures millions of CPU cycles per second. A step updates all active actors and sends one reliable multicast for every group of up to 20 actors. The step cost accounts for different rates of completing those updates.

| Actors | Mode | Process Mcycles/s | Game thread Mcycles/s | Mcycles/frame | Mcycles/step | kB/s | kB/step | Steps/s |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 20 | Stock | 2,536.8 | 2,474.9 | 40.16 | 253.7 | 449.3 | 44.93 | 10.00 |
| 20 | Workers | 2,681.9 | 2,083.9 | 6.81 | 268.2 | 194.6 | 19.47 | 10.00 |
| 100 | Stock | 2,559.9 | 2,515.2 | 75.66 | 256.2 | 2,032.6 | 203.45 | 9.99 |
| 100 | Workers | 3,242.6 | 2,101.6 | 10.16 | 324.5 | 795.3 | 79.59 | 9.99 |
| 300 | Stock | 2,580.9 | 2,554.0 | 363.25 | 363.3 | 4,275.5 | 601.42 | 7.11 |
| 300 | Workers | 4,543.6 | 1,974.7 | 20.94 | 454.4 | 2,090.9 | 209.11 | 10.00 |

## Game frame rates

All 61 processes used the null renderer. FPS measures real game-world ticks during the same time window on each process. The slowest client column reports the lowest whole-window average across both passes. Network flush time is included in world time.

| Actors | Mode | Server FPS | Mean client FPS | Slowest client FPS | World mean ms | Flush mean ms | Native scans/s |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 20 | Stock | 64.54 | 81.92 | 72.99 | 14.22 | 11.89 | 64.54 |
| 20 | Workers | 396.16 | 81.26 | 69.79 | 1.48 | 0.40 | 1.00 |
| 100 | Stock | 33.92 | 91.13 | 83.45 | 27.84 | 24.36 | 33.92 |
| 100 | Workers | 326.80 | 70.94 | 68.81 | 1.87 | 0.54 | 1.00 |
| 300 | Stock | 7.11 | 89.67 | 82.57 | 138.31 | 124.57 | 7.11 |
| 300 | Workers | 226.07 | 46.92 | 37.70 | 2.64 | 0.93 | 1.00 |

## Delivery and latency

Clients validate all final property values and every reliable call. A changed property can replace a previous value before serialization. The observed count tracks distinct timestamps across both passes. RPC and property p95 are medians of client p95 callback times. Echo p95 measures the round trip back to the dedicated server.

| Actors | Mode | Observed / offered | Property p95 ms | RPC p95 ms | Echo p95 ms | Echoes inside window / final | Longest drain ms |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 20 | Stock | 240,000 / 240,000 | 34.26 | 34.09 | 48.24 | 12,000 / 12,000 | 96.3 |
| 20 | Workers | 240,000 / 240,000 | 19.87 | 19.28 | 43.44 | 12,000 / 12,000 | 84.5 |
| 100 | Stock | 1,200,000 / 1,200,000 | 48.34 | 39.28 | 68.43 | 60,000 / 60,000 | 96.5 |
| 100 | Workers | 1,196,415 / 1,200,000 | 42.92 | 26.65 | 55.32 | 60,000 / 60,000 | 121.2 |
| 300 | Stock | 3,600,000 / 3,600,000 | 100.62 | 97.30 | 168.62 | 179,985 / 180,000 | 132.1 |
| 300 | Workers | 3,600,000 / 3,600,000 | 71.47 | 48.15 | 88.95 | 180,000 / 180,000 | 86.6 |

## Repeatability

Pairs ran in opposite orders. Each row below compares the whole server against stock on that pass. Negative values indicate lower costs or shorter delays with workers.

| Actors | Pass | CPU cycles/s | Cycles/frame | Outbound kB/s | RPC p95 | Echo p95 |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| 20 | 1 | +7.6% | -86.2% | -55.6% | -56.7% | -32.5% |
| 20 | 2 | +3.9% | -78.8% | -57.7% | -26.0% | +17.9% |
| 100 | 1 | +30.7% | -85.1% | -61.2% | -26.9% | -9.8% |
| 100 | 2 | +22.6% | -88.2% | -60.6% | -37.3% | -28.1% |
| 300 | 1 | +82.2% | -93.1% | -49.6% | -39.2% | -37.6% |
| 300 | 2 | +69.8% | -95.4% | -52.5% | -63.0% | -57.2% |


## What accounts for the CPU and bandwidth differences

At 100 actors the game thread saved about 414 million cycles/s. The four property workers together consumed about 359 million cycles/s and the main send worker about 305 million cycles/s. Those two groups alone exceeded the game-thread saving. The process total also includes the RPC, variable and profiling workers, routing, and other engine work. The primary remaining costs are per-recipient property processing and packet assembly. The active worker server still runs game ticks continuously between network updates.

The new encoder uses narrower integer representations and negotiates byte shuffling and delta encoding before LZ4 for suitable packets. These runs saved about 77% of the eligible packet bodies, including setup and warm-up. The driver coalesces idle primary ACKs for up to 50 ms. The receiver reuses validated object mappings, avoids redundant buffer copies and forwards property ACKs directly to the owning worker. Queue capacity now accommodates a complete 60 × 300 snapshot plus recovery. The comparison measures the combined result of these changes.

## Default 100 ms property interval

One [additional run](UE58-Win64-60Clients-default.csv) used `-Modes Workers -Pairs 1` with the default property interval. It returned every one of 126,000 reliable echoes within the measurement windows. It ran separately with less competing CPU activity. The longer interval gives intermediate changes more opportunity to coalesce. This run is excluded from the paired comparison.

| Actors | Mcycles/s | kB/s | Server FPS | Mean client FPS | Observed | Property p95 ms | RPC p95 ms | Echo p95 ms |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 20 | 2,743.60 | 177.43 | 346.85 | 81.78 | 98.00% | 107.53 | 15.82 | 36.31 |
| 100 | 3,026.80 | 725.48 | 359.16 | 82.07 | 98.75% | 109.59 | 17.09 | 37.54 |
| 300 | 3,888.97 | 1,962.90 | 287.37 | 69.38 | 98.73% | 129.00 | 34.56 | 55.98 |

## Network verification

The IPv4 and IPv6 suites each ran six rounds on a dedicated server with 60 independent clients. Each suite verified 360 distinct reports, 21,600 actor snapshots and 54,000 client RPC deliveries. Those deliveries comprised 18,000 full multicasts, 17,700 skip-owner multicasts, 300 directed replies and 18,000 unreliable pulses. Worker traces covered four property tiers, global and private values, RPC dispatch, send, receive and profiling. All 60 client receive threads were active.

An earlier IPv4 attempt missed two unreliable pulses on one client during an eight-probe fanout. With 60 clients the final functional tests published four probes per 160 ms batch and still required every pulse exactly once. UDP can drop unreliable calls during bursts or network loss. The functional test pacing and startup affinity checks changed after the paired runs. The timed benchmark uses a separate game mode and scheduler.

All 283 UE automation tests and eight analysis tests passed. Development Editor, Development Game and Shipping Game built successfully. The runtime checks used Development binaries.

## Method and limits

- Win64 Development on Windows 11, 14 physical cores, 20 logical processors and 64 GiB RAM. One editor dedicated server and 60 staged game clients used IPv4 loopback. The server ran on logical processors 0–5. The clients shared processors 6–19 at BelowNormal process priority. Every process logged a zero effective frame limit. VSync and the server tick cap were disabled.
- Stock used `UIpNetDriver`, Iris off, native lifetime properties and Unreal RPCs. The per-tick worker mode used `UGameNetDriver`, eight replication workers, `tsrep.MaxTsPendingTickRate=0` and one native actor pass per second. All six worker phases recorded ten native passes each. Stock ran one native pass per server frame. Native channels establish identity, ownership and relevancy. Game-thread comparison and callbacks remain part of the measured cost.
- Both modes used one owned echo probe per client. At 20 active actors, 40 additional probes stayed unchanged at 1 Hz. At 100 and 300 actors all probes were active. Actor creation finished before each two-second warm-up. Each phase published 100 steps at up to 10 Hz, with at most one per frame. Each step changed three integers and a timestamp per active actor.
- The reported rates use actual elapsed seconds. Traffic counts outbound primary and secondary UDP payloads, excluding internal forwarding, transport headers and client uplink. Server CPU and traffic exclude the final wait for client completion. Callback times include that wait when applicable. The [phase CSV](UE58-Win64-60Clients.csv) records each drain and the number of echoes received within the window.
- Windows process CPU-time samples disagree with cycle counts on this crowded host. One worker phase reported under 3% of one CPU despite consuming over 2.7 billion cycles/s. The tables therefore use process and thread cycle counters. The raw percentages remain in the CSV. The counters cover the dedicated server process, excluding the 60 clients.
- The two passes used fresh processes in reverse order. Reported phase rates and latencies are medians across the passes. [Background CPU samples](UE58-Win64-60Clients-activity.csv) show more competing activity during the first worker run. The second pair had similar background activity in both modes. The 20-actor echo p95 improvement reversed in that pair. These are headless loopback measurements on one shared computer.
- See the [per-worker breakdown](UE58-Win64-60Clients-worker-cycles.csv), [packet totals](UE58-Win64-60Clients-compression.csv) and [verification commands](../../README.md#compare-stock-unreal-replication-with-the-plugin). To reproduce the paired comparison use `-Modes Native,WorkersTick -Pairs 2 -Uncapped -StagedClients -ClientCount 60 -Loads '20,100,300' -Hz 10 -Seconds 10 -ServerCpuMask 63 -ClientCpuMask 1048512` on this processor layout.
