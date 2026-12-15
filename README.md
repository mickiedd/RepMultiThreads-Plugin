# RepMultiThreads for Unreal Engine 5.8

RepMultiThreads is a source plugin for native C++ replication over IP. Unreal's actor channels handle actor creation and NetGUIDs. The plugin sends registered properties and RPCs over a separate UDP transport. With default settings the dedicated server uses eight replication workers, plus the router. Each client runs a receive worker. Property assignment, notification functions and RPC implementations run on the game thread.

The runtime depends only on Unreal modules, including the engine's bundled `OnlineSubsystemUtils` for `UIpNetDriver`, and the platform socket libraries. The original `Ts` names are retained for C++ compatibility. There is no scripting runtime, external game module, custom engine patch or separate router application to install.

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
.\Tests\Run.ps1 -EngineRoot D:\UE_5.8 -ProjectDir C:\Temp\RmtHost -Shipping
.\Tests\Run.ps1 -EngineRoot D:\UE_5.8 -ProjectDir C:\Temp\RmtHost -Stage Network -IPv6
```

The first command creates a minimal project from [Tests/Host](Tests/Host), copies the plugin, compiles the Development Editor target with unity builds disabled and builds the optional Win64 Shipping game target. It runs the `RepMultiThreads.` automation suite, then starts one dedicated server and **five independent clients** on IPv4 loopback. The second command reuses that build for IPv6. Use a fresh directory to test source changes. `-Stage Automation` and `-Stage Network` rerun an existing build. Use `-ClientCount` to run with 2–12 clients. Five or more exercise all four property workers with at least one shared worker.

Each client owns one probe actor and observes every other probe. The initial snapshot and five updates produce 150 actor checks across five clients. A round advances only after the server validates all five session identities, owner stamps and checksums. The final multicast triggers a second check of the last state and notification counts.

- Actor fields cover change detection, explicit pushes, 64-bit values, Unicode and empty strings, owner-only, skip-owner and never-replicated data. The game instance separately checks one global value and one private value per client.
- RPC checks cover reliable client reports, directed replies, full and skip-owner multicasts, a parameterless finish call and an unreliable multicast pulse. The pulse check assumes lossless loopback. Unreliable delivery is not guaranteed on a lossy network.
- Development runs use `-RmtTraceWorkers` to record the first successful operation on each path. The runner matches live thread IDs to per-player serialization on four workers, global and private variable dispatch, RPC dispatch, network sends and receives, and RPC statistics. Each client's receiver must process both properties and RPCs. These trace points compile out of Shipping builds.

The runner fails on missing or duplicate reports, inconsistent player identities, missing worker activity, timeouts, assertions, ensures, network process errors or abnormal exits. Per-process logs are in the generated project's `Saved/Verification` directory.

The runtime test uses `UnrealEditor.exe -server` and `-game` with the null renderer. The Shipping check compiles and links the game target. It does not cook or launch a packaged game. Verification covers Win64 loopback. Other platforms and internet latency are untested. The socket implementation uses UE 5.8's private BSD socket headers for platform-specific bind options, so check those headers when upgrading Unreal.

## Compare stock Unreal replication with the plugin

See the [UE 5.8.4 Win64 comparison](Tests/Results/UE58-Win64.md) for the five-client results, the frequency limiter checks and the 300-actor failures.

Build a fresh Win64 test host with the sources from this revision. The benchmark uses the same headless Development Editor binary and map for every run, with one dedicated server and five independent clients.

```powershell
.\Tests\Run.ps1 -Stage Build -EngineRoot D:\UE_5.8 -ProjectDir C:\Temp\RmtBench
.\Tests\Benchmark.ps1 -ProjectDir C:\Temp\RmtBench -Modes WorkersTick,Native,Workers -Pairs 2 -Loads '20,100' -Hz 10 -Seconds 10
$Results = Get-ChildItem C:\Temp\RmtBench\Saved\Benchmarks -Directory | Sort-Object Name -Descending | Select-Object -First 1
python .\Tests\SummarizeBenchmark.py $Results.FullName
```

| Mode | Actor properties and reliable RPCs | Server scheduling |
| --- | --- | --- |
| Native | Stock `UIpNetDriver`, `DOREPLIFETIME` and Unreal RPCs, Iris off | 30 Hz server |
| Workers | RepMultiThreads macros, eight workers | Default 100 ms pending interval |
| WorkersTick | Same plugin and macros | `tsrep.MaxTsPendingTickRate=0` permits a pass each server tick |

The scheduling override applies only to the selected benchmark processes. No changes to the project defaults are required. The native run asserts the actual driver and the absence of active replication workers. The plugin runs also check the worker count. The benchmark disables plugin profiling, caps clients at 60 FPS, and records actual server FPS, per-connection network speed, and background CPU activity.

For a separate check of how the property frequency limiter affects intermediate updates, run the same benchmark with `-Modes Workers -DisableFrequencyLimit`. This leaves the pending interval at 100 ms and applies `tsrep.IsReplicationFrequencyLimitationEnabled=0` to the benchmark processes.

For every load, the server prepares always-relevant actors in batches of eight per tick. Each client verifies its owned actor and the initial state of the whole set before a two-second warm-up. Every update changes three 32-bit integers and one 64-bit timestamp per actor. The server also multicasts one reliable message per group of up to 20 actors. Each client validates the payload and returns a reliable echo through its own actor. The server keeps sending at the requested rate independently of those replies. The clients check all final field values and the benchmark requires every reliable message and echo.

For a separate stress test, use `-Loads '20,100,300'`. Add `-SetupBatch 4095` to create each increment in a single tick. At 300 actors we observed a worker endpoint retirement under sustained traffic, and reliable sequence gaps during burst setup. A failed run stays in its timestamped directory and the summarizer rejects it. Each run uses fresh processes, with reversed mode ordering on even passes.

Read `report.md`, `runs.csv` and `summary.csv` together. Compare the fraction of distinct timestamp updates seen by clients before interpreting lower CPU or bandwidth as a performance gain. A client can receive the final state while intermediate changes coalesce. Server world time includes network flush time, so the two timings overlap. Rates cover the timed window. Latency includes delivery and callback scheduling, including any final drain. The shared Windows performance counter is suitable for this same-machine test only.

Measurement code lives in [RmtBenchmark.cpp](Tests/Host/Source/RmtHost/RmtBenchmark.cpp) and [RmtBenchMetrics.cpp](Tests/Host/Source/RmtHost/RmtBenchMetrics.cpp). The plugin counts outgoing UDP payloads only when the Development server starts with `-RmtBenchmark`. The host also counts Unreal IP sends after packet handling. OS headers, internal routing and uplink bytes are excluded.
