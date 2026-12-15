# RepMultiThreads for Unreal Engine 5.8

RepMultiThreads is a source plugin for native C++ replication over IP. Unreal's actor channels handle actor creation and NetGUIDs. The plugin sends registered properties and RPCs over a separate UDP transport. With default settings the dedicated server uses eight replication workers, plus the router. Each client runs a receive worker. Property assignment, notification functions and RPC implementations run on the game thread.

The runtime depends only on Unreal modules, including the engine's bundled `OnlineSubsystemUtils` for `UIpNetDriver`, and the platform socket libraries. The original `Ts` names are retained for C++ compatibility. There is no scripting runtime, external game module, custom engine patch or separate router application to install.

**Native actor replication runs once per second on the dedicated worker driver.** `UGameNetDriver::ServerReplicateActors` lets the first pass run immediately and schedules subsequent passes on a one-second clock. This affects all stock actor channels using that driver, including initial spawns, relevancy, movement and ordinary lifetime properties. A channel may take up to another native pass to appear. Use the plugin macros for higher-frequency gameplay data. Connection flushing, game-thread property comparison, callback delivery and the replication worker clocks remain independent of this limit. Native RPCs can still send outside the periodic actor scan.

## Install

1. Copy `RepMultiThreads.uplugin` and `Source` to `<Project>/Plugins/RepMultiThreads/`. Enable `RepMultiThreads` in the project. The descriptor enables the bundled IP driver dependency.
2. Add `"RepMultiThreads"` to your game module's dependencies in `.Build.cs`. Use a public dependency if public headers expose the plugin's types.
3. Merge the following settings into `Config/DefaultEngine.ini`. The sample clears inherited net driver definitions. Restore other definitions your project needs, such as a beacon driver. If the project already has a game instance, derive it from `UTsGameInstanceBase` and select that subclass.

```ini
[/Script/EngineSettings.GameMapsSettings]
GameInstanceClass=/Script/RepMultiThreads.TsGameInstanceBase

[/Script/Engine.GameEngine]
!NetDriverDefinitions=ClearArray
+NetDriverDefinitions=(DefName="GameNetDriver",DriverClassName="/Script/RepMultiThreads.GameNetDriver",DriverClassNameFallback="/Script/RepMultiThreads.GameNetDriver")

[/Script/RepMultiThreads.GameNetDriver]
NetConnectionClassName=/Script/RepMultiThreads.GameNetConnection

[SystemSettings]
net.Iris.UseIrisReplication=0
```

4. Build the project with UE 5.8. Use a **dedicated server and a separate process per client**. The transport owns one active game session per process. Listen servers, single-process multiplayer PIE and Iris are unsupported.

The default primary UDP port is 7777. The worker binds a loopback UDP port equal to the actual game port plus 10000. The router binds UDP 9527 by default and advertises its port to clients. Use `-TsRepRouterPort=<port>` to override it. Choose three distinct ports and keep the game port at or below 55535. For IPv6, see the `-IPv6` launch settings in [Tests/Run.ps1](Tests/Run.ps1).

## Scheduling and packet compression

The game thread publishes the property frame after comparing values. Each tier detaches pending values in FIFO order, and producers signal the send worker at the end of a batch. The default `tsrep.MaxTsPendingTickRate=0.1` allows a property pass every 100 ms. Set it to `0` to allow a pass each published frame. The property frequency limiter separately tracks time since the last serialization for each recipient. Both settings keep the native actor scan at 1 Hz.

Dedicated RPC workers can handle published calls every frame regardless of the property interval. Between native scans the RPC worker can start during property comparison. On scan frames the driver finishes actor registration and channel synchronization first. A single combined worker retains the shared interval. Client receive workers wait for socket readability, with a timed fallback for maintenance. Gameplay callbacks still run on the game thread.

Within a worker pass, clients with the same filtered change mask can reuse the encoded bytes for small updates. Each recipient keeps independent relevancy, ownership, frequency, reliability and queue state. Small property records enter the send queue in batches of up to 32 per recipient, with each record charged against the existing limits.

When the same process owns the registered router and dedicated server, ordinary gameplay messages can bypass the internal loopback UDP hop. Client traffic still uses UDP. The in-process path validates the registration and route, limits the inbound queue to 8,192 records, and counts overflow as a forwarding failure. The router starts waking the consumer during bursts. Each property acknowledgment goes directly to the player's assigned worker when the route is known. The router shares its global and per-client byte budgets across all wakeups in a 10 ms window. Remote routes retain UDP forwarding.

Live clients advertise optional LZ4 support during connection setup. The server uses the engine's bundled codec for full packets of at least 64 payload bytes when the encoded form saves at least 16 bytes including the compression header. Replays, divided packets and clients without that capability use the original format. Peers that also negotiate byte shuffling can transpose similar property records and delta encode adjacent values before LZ4 compression. Each packet decodes independently. Set `tsrep.PacketCompression=0` on the server to disable encoding. Changing this setting requires no change to the receiver.

The dedicated driver can defer a loss-free, empty primary acknowledgment until 50 ms after its last send. Bunches, packet loss, pending output and forced flushes bypass this delay. Set `tsrep.IdleAckInterval=0` to disable it.

The outgoing queue allows 1,024 records or 512 KiB per peer and 65,536 records or 64 MiB overall, whichever limit is reached first. A 300-actor snapshot for 60 peers can enqueue 18,000 individual records. The main worker drains up to 4,096 records per tick with round-robin scheduling and a separate byte budget. The maximum queue age remains five seconds.

## Replicate a spawned actor

Derive from `ATsActorBase` in `TsActorBase.h` and set `bReplicates = true` in the constructor. Declare reflected fields and optional local, parameterless notification functions. Leave the plugin-managed fields out of Unreal's normal lifetime property list to avoid sending them twice.

```cpp
// Inside your actor declaration
UPROPERTY()
int32 Sequence = 0;

UPROPERTY()
uint64 Stamp = 0;

UFUNCTION()
void OnRep_Sequence();

virtual void PostActorCreated() override;
```

Include `TsRep.h` and register the same fields on the server and clients before the base class registers the instance.

```cpp
void AMyActor::PostActorCreated()
{
    REGISTER_ASYNC_PUBLIC_PROPERTY(Sequence);
    REGISTER_ASYNC_PUBLIC_PROPERTY_NO_COMPARE(Stamp);
    Super::PostActorCreated();
}
```

The plugin takes an initial snapshot of both fields. For later changes, assign `Sequence` on the server and let the plugin compare it automatically. After assigning `Stamp`, call `PUSH_ASYNC_PROPERTY(this, Stamp);` on the server game thread. A client receives its first notification even when the value equals its constructor default. Identical retries do not repeat the notification.

| Registration macro | Recipients |
| --- | --- |
| `REGISTER_ASYNC_PUBLIC_PROPERTY` | All relevant clients |
| `REGISTER_ASYNC_PRIVATE_PROPERTY` | Owning client |
| `REGISTER_ASYNC_SIMULATED_PROPERTY` | Relevant clients except the owner |
| `REGISTER_ASYNC_NOTREPLICATE_PROPERTY` | None |

Each macro also has a `_NO_COMPARE` variant. The native property path handles booleans, numeric scalars, enums, `FString`, and structs with a native `NetSerialize` implementation that can run without a package map. Arrays and arbitrary object references are outside this property path.

For RPCs, declare a reflected network function such as `UFUNCTION(NetMulticast, Reliable)`, provide the usual `_Implementation` method, and invoke it with the matching macro, for example `RPC_THREE_PARAMS(this, AnnounceRound, Sequence, Stamp, Label);`. Use an owned actor or player controller for client-to-server RPCs. See the [test declarations](Tests/Host/Source/RmtHost/RmtGameMode.h) and [implementation](Tests/Host/Source/RmtHost/RmtGameMode.cpp) for a working example in both directions.

## Run the verification project

On Windows, use a UE 5.8 installation with C++ build tools and an empty or new project directory. From the repository root, run the following commands in PowerShell.

```powershell
.\Tests\Run.ps1 -EngineRoot D:\UE_5.8 -ProjectDir C:\Temp\RmtHost -ClientCount 20 -Shipping
.\Tests\Run.ps1 -EngineRoot D:\UE_5.8 -ProjectDir C:\Temp\RmtHost -Stage Network -ClientCount 20 -IPv6
```

The first command creates a minimal project from [Tests/Host](Tests/Host), copies the plugin, compiles the Development Editor target with unity builds disabled and builds the optional Win64 Shipping game target. It runs the `RepMultiThreads.` automation suite, then starts one dedicated server and **20 independent clients** on IPv4 loopback. The second command reuses that build for IPv6. Use a fresh directory to test source changes. `-Stage Automation` and `-Stage Network` rerun an existing build. Both runners accept `-ClientCount` from 2 through 60 and default to five. The server URL sets `MaxPlayers` for that session only.

Each client owns one probe actor and observes every other probe. The initial snapshot and five updates produce 2,400 actor checks across 20 clients or 21,600 across 60. A round advances only after the server validates every client's session identity, owner stamp and checksum. The final multicast triggers a second check of the last state and notification counts.

- Actor fields cover change detection, explicit pushes, 64-bit values, Unicode and empty strings, owner-only, skip-owner and never-replicated data. A three-byte native `NetSerialize` struct alternates between nonzero data and an all-zero reset. The clients check both fields and count every notification. The game instance separately checks one global value and one private value per client.
- RPC checks cover reliable client reports, directed replies, full and skip-owner multicasts, a parameterless finish call and an unreliable multicast pulse. The pulse check assumes lossless loopback. Unreliable delivery is not guaranteed on a lossy network.
- Development runs use `-RmtTraceWorkers` to record the first successful operation on each path. The runner matches live thread IDs to per-player serialization on four workers, global and private variable dispatch, RPC dispatch, network sends and receives, and RPC statistics. Each client's receiver must process both properties and RPCs. These trace points compile out of Shipping builds.

The runner fails on missing or duplicate reports, inconsistent player identities, missing worker activity, timeouts, assertions, ensures, network process errors or abnormal exits. Per-process logs are in the generated project's `Saved/Verification` directory.

By default the runtime test uses `UnrealEditor.exe -server` and `-game` with the null renderer. The Shipping check compiles and links the game target. It does not cook or launch a packaged game. Verification covers Win64 loopback. Other platforms and internet latency are untested. The socket implementation uses UE 5.8's private BSD socket headers for platform-specific bind options, so check those headers when upgrading Unreal.

## Compare stock Unreal replication with the plugin

See the [uncapped 60-client comparison](Tests/Results/UE58-Win64-60Clients.md) and the [20-client performance and FPS report](Tests/Results/UE58-Win64-Performance.md) for server CPU, game frame rates, RPC latency and delivery. The [previous optimization](Tests/Results/UE58-Win64-Optimized.md) includes the compression comparison. The [original 20-client run](Tests/Results/UE58-Win64-20Clients.md) used the same 1 Hz native pass. The [earlier five-client run](Tests/Results/UE58-Win64.md) ran the native actor pass every server frame in both modes.

Build a fresh Win64 test host with the sources from this revision. All modes use the same map, dedicated server executable and client configuration. For larger tests use staged Development game clients to reduce memory usage. The following commands include both network suites and two benchmark passes in opposite orders.

```powershell
.\Tests\Run.ps1 -Stage Build -EngineRoot D:\UE_5.8 -ProjectDir C:\Temp\RmtBench
.\Tests\StageClients.ps1 -ProjectDir C:\Temp\RmtBench
.\Tests\Run.ps1 -Stage Automation -ProjectDir C:\Temp\RmtBench
$Peers = @{ ProjectDir = 'C:\Temp\RmtBench'; ClientCount = 60; StagedClients = $true; Uncapped = $true }
.\Tests\Run.ps1 @Peers -Stage Network
.\Tests\Run.ps1 @Peers -Stage Network -IPv6
.\Tests\Benchmark.ps1 @Peers -Modes WorkersTick,Native,Workers -Pairs 2 -Loads '20,100,300' -Hz 10 -Seconds 10
$Results = Get-ChildItem C:\Temp\RmtBench\Saved\Benchmarks -Directory | Sort-Object Name -Descending | Select-Object -First 1
python .\Tests\SummarizeBenchmark.py $Results.FullName
```

| Mode | Actor properties and reliable RPCs | Server scheduling |
| --- | --- | --- |
| Native | Stock `UIpNetDriver`, `DOREPLIFETIME` and Unreal RPCs, Iris off | One native pass per server frame |
| Workers | RepMultiThreads macros, eight workers | 1 Hz native actor pass, default 100 ms property interval, RPCs each published frame |
| WorkersTick | Same plugin and macros | 1 Hz native actor pass, `tsrep.MaxTsPendingTickRate=0` permits worker processing each server tick |

The `-Uncapped` option disables the client and server FPS limits, server tick cap and frame smoothing for the test. The game processes log their effective limits. The 10 Hz workload clock and 1 Hz native actor scan on the worker driver stay independent of FPS. Optional `-ServerCpuMask` and `-ClientCpuMask` values can place the server and clients on separate logical CPUs. Choose masks appropriate to your machine. Run all comparisons with identical masks.

The pending interval override applies only to the selected benchmark processes. The benchmark verifies the driver and worker count, records native actor passes using Unreal's replication frame counter during each flush, and cross-checks the plugin driver's own count. The stock IP driver must make one pass per server frame. The worker driver must average 0.8–1.2 native passes/s in a ten-second measurement. The benchmark disables plugin profiling and records network speed and background CPU activity.

By default the server targets 30 FPS and the clients target 60 FPS. Both run with `-nullrhi`, so FPS measures game-world ticks with rendering disabled. Each client records world tick end times and counts frames in the exact server measurement window using the shared Windows clock. The report includes server FPS, mean client FPS, and the slowest client's phase average. The minimum is taken over whole phase averages, so it does not measure individual frame hitches.

The [60-client report](Tests/Results/UE58-Win64-60Clients.md) uses `-Modes Native,WorkersTick -Pairs 2` and an additional `-Modes Workers -Pairs 1` run. In `runs.csv`, `timed_echoes` counts replies inside the measurement window and `drain_ms` records the extra wait for all clients to finish. For a separate check of how the property frequency limiter affects intermediate updates, run the same benchmark with `-Modes Workers -DisableFrequencyLimit`. This leaves the pending interval at 100 ms and applies `tsrep.IsReplicationFrequencyLimitationEnabled=0` to the benchmark processes.

To isolate packet compression, repeat with `-Modes WorkersTick -Pairs 1 -DisableCompression`. The summarizer writes `worker-cycles.csv` with timed CPU cycles by worker group and `compression.csv` with full-packet payload sizes across the entire run, including setup. Use `runs.csv` for timed traffic across both transports. Older captures without the new diagnostic log lines remain readable.

The server prepares always-relevant actors in batches of eight before measurement. For more than 20 clients batches start at least 160 ms apart. When there are fewer active actors than clients, both drivers keep one owned probe per client for reliable echoes. At 20 active actors with 60 clients, the remaining 40 probes stay unchanged at 1 Hz. Each client verifies its owned actor and the initial state of the whole set before a two-second warm-up. Every update changes three 32-bit integers and one 64-bit timestamp per actor. The server also multicasts one reliable message per group of up to 20 actors. Each client validates the payload and returns a reliable echo through its own actor. The server keeps sending at the requested rate independently of those replies. The clients check all final field values and the benchmark requires every reliable message and echo.

The 300-actor phase tests sustained load with all clients connected. To stress initial channel creation separately, add `-SetupBatch 4095` to create each increment in a single tick. Each run starts fresh processes. Even passes reverse the order of modes. The summarizer rejects failed or incomplete runs and leaves the original logs in place.

Read `report.md`, `runs.csv` and `summary.csv` together. Compare the fraction of distinct timestamp updates seen by clients before interpreting lower CPU or bandwidth as a performance gain. A client can receive the final state while intermediate changes coalesce. Server world time includes network flush time, so the two timings overlap. Rates cover the timed window. Latency includes delivery and callback scheduling, including any final drain. The shared Windows performance counter is suitable for this same-machine test only.

Measurement code lives in [RmtBenchmark.cpp](Tests/Host/Source/RmtHost/RmtBenchmark.cpp) and [RmtBenchMetrics.cpp](Tests/Host/Source/RmtHost/RmtBenchMetrics.cpp). The plugin counts outgoing UDP payloads only when the Development server starts with `-RmtBenchmark`. The host also counts Unreal IP sends after packet handling. OS headers, internal routing and uplink bytes are excluded.
