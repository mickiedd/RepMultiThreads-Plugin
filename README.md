# RepMultiThreads for Unreal Engine 5.8 and 5.9

**English** · [简体中文](#简体中文)

[Setup guide](Docs/GettingStarted.md) · [Example downloads](Fab/README.md#download-the-multiplayer-example) · [Package tests](Tests/Results/Fab-Preflight.md) · [Five-client test replay](Fab/Media/RepMultiThreads-Demo.mp4) · [Support](https://github.com/mickiedd/RepMultiThreads-Plugin/issues)

RepMultiThreads is a source plugin for native C++ replication over IP. Unreal's actor channels handle actor creation and NetGUIDs. The plugin sends registered properties and RPCs over a separate UDP transport. With default settings the dedicated server uses eight replication workers, plus the router. Each client runs a receive worker. Property assignment, notification functions and RPC implementations run on the game thread.

The runtime depends only on Unreal modules, including the engine's bundled `OnlineSubsystemUtils` for `UIpNetDriver`, and the platform socket libraries. The original `Ts` names are retained for C++ compatibility. There is no scripting runtime, external game module, custom engine patch or separate router application to install.

**Native actor replication runs once per second on the dedicated worker driver.** `UGameNetDriver::ServerReplicateActors` lets the first pass run immediately and schedules subsequent passes on a one-second clock. This affects all stock actor channels using that driver, including initial spawns, relevancy, movement and ordinary lifetime properties. A channel may take up to another native pass to appear. Use the plugin macros for higher-frequency gameplay data. Connection flushing, game-thread property comparison, callback delivery and the replication worker clocks remain independent of this limit. Native RPCs can still send outside the periodic actor scan.

## Latest benchmark with 60 clients

**At 100 active actors, server FPS rose from 33.9 to 326.8.** Per-tick workers cut outbound traffic by 60.9% and RPC p95 latency by 32.1%. The whole server used 26.7% more CPU cycles per second, and mean client FPS fell from 91.1 to 70.9.

Two paired runs compared stock Unreal with eight replication workers on UE 5.8.4 for Windows. One dedicated server and 60 clients ran uncapped on the same machine over loopback. FPS counts game-world ticks with rendering disabled. The worker driver used `tsrep.MaxTsPendingTickRate=0` and kept Unreal’s native actor scan at 1 Hz.

| Active actors | Mode | Server FPS | Mean client FPS | Outbound kB/s | RPC p95 (ms) | Server Mcycles/s |
| ---: | --- | ---: | ---: | ---: | ---: | ---: |
| 20 | Stock | 64.54 | 81.92 | 449.3 | 34.09 | 2,536.8 |
| 20 | Per tick | **396.16** | 81.26 | 194.6 | 19.28 | 2,681.9 |
| 100 | Stock | 33.92 | 91.13 | 2,032.6 | 39.28 | 2,559.9 |
| 100 | Per tick | **326.80** | 70.94 | 795.3 | 26.65 | 3,242.6 |
| 300 | Stock | 7.11 | 89.67 | 4,275.5 | 97.30 | 2,580.9 |
| 300 | Per tick | **226.07** | 46.92 | 2,090.9 | 48.15 | 4,543.6 |

Server Mcycles/s counts millions of CPU cycles per second across all server threads. At 300 actors, workers sustained the target of 10 updates per second while stock averaged 7.11. At 20 active actors, both modes kept 40 additional actors idle so every client could send echoes.

Clients verified every final property value and returned **504,000 of 504,000 reliable echoes**. With per-tick workers they observed 99.70% of distinct property timestamps at 100 actors and 100% at 20 and 300 actors.

<details>
<summary>Default 100 ms property interval</summary>

The plugin defaults to `tsrep.MaxTsPendingTickRate=0.1`. A separate run with this setting returned all 126,000 reliable echoes. It ran under lighter background load and is excluded from the paired comparison.

| Active actors | Server FPS | Mean client FPS | Outbound kB/s | RPC p95 (ms) | Property p95 (ms) | Server Mcycles/s |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 20 | 346.85 | 81.78 | 177.4 | 15.82 | 107.53 | 2,743.6 |
| 100 | 359.16 | 82.07 | 725.5 | 17.09 | 109.59 | 3,026.8 |
| 300 | 287.37 | 69.38 | 1,962.9 | 34.56 | 129.00 | 3,889.0 |

</details>

[Full benchmark report](Tests/Results/UE58-Win64-60Clients.md) · [Paired results (CSV)](Tests/Results/UE58-Win64-60Clients.csv) · [Default interval (CSV)](Tests/Results/UE58-Win64-60Clients-default.csv) · [Run the benchmark](#compare-stock-unreal-replication-with-the-plugin)

## Install

The repository descriptor targets UE 5.8. For a 5.9 source install, set `EngineVersion` to `5.9.0` in the project copy of `RepMultiThreads.uplugin`. The [packaging script](Fab/README.md) and test runner set this automatically in their generated copies.

1. For a source install, copy `RepMultiThreads.uplugin`, `Source`, `Config`, `Resources` and `Docs` to `<Project>/Plugins/RepMultiThreads/`. For an engine installation through Fab, select the matching engine in Epic Games Launcher and leave the project plugin folder empty. Enable `RepMultiThreads` in **Edit → Plugins** and restart the editor. Keep one copy per project. The descriptor enables the bundled IP driver dependency.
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

4. Build the project with UE 5.8 or 5.9. Use a **dedicated server and a separate process per client**. The transport owns one active game session per process. Listen servers, single-process multiplayer PIE and Iris are unsupported.

The default primary UDP port is 7777. The worker binds a loopback UDP port equal to the actual game port plus 10000. The router binds UDP 9527 by default and advertises its port to clients. Use `-TsRepRouterPort=<port>` to override it. Choose three distinct ports and keep the game port at or below 55535. For IPv6, see the `-IPv6` launch settings in [Tests/Run.ps1](Tests/Run.ps1). For a link-local address use `-Multihome=fe80::1 -TsRepPrimaryScope=7` with your own address and interface index. Avoid a percent suffix in the engine option.

Use **Tools → Validate RepMultiThreads Setup** or run `RepMultiThreads.ValidateSetup` in the editor console. This read-only check reports driver, connection, game instance, Iris and UDP configuration problems. It cannot check live port availability or server command-line overrides. See the [installation and integration guide](Docs/GettingStarted.md) and [architecture diagram](Fab/Media/Architecture.png).

Win64 servers require dual-stack sockets even for IPv4 clients. The socket implementation uses internal Unreal BSD socket headers for platform options and IPv6 scope information. Rebuild and recheck each engine version. The optional statistics WebSocket listener is disabled by default, local to `127.0.0.1` and excluded from Shipping. Use it only on trusted development machines.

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

Use Windows, Unreal C++ build tools and a new project directory. Run the commands below in PowerShell from the repository root. For 5.9, use `-EngineRoot D:\UE_5.9` on every step, including staging and benchmarking. Use separate project folders for the two engine versions.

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

By default the runtime test uses `UnrealEditor.exe -server` and `-game` with the null renderer. The Shipping check compiles and links the game target. It does not cook or launch a packaged game. Verification covers Win64 loopback. Other platforms and internet latency are untested. The socket implementation uses Unreal's private BSD socket headers for platform-specific bind options, so check those headers when upgrading Unreal.

## Test reconnects and transport recovery

After building a fresh test project, run these exercises separately. Add `-StagedClients` if you have staged Development clients. The second command uses the worker transport's simulation hooks. Its results are excluded from performance comparisons.

```powershell
.\Tests\Run.ps1 -EngineRoot D:\UE_5.8 -ProjectDir C:\Temp\RmtHost -Stage Network -ClientCount 5 -Reconnect
.\Tests\Benchmark.ps1 -EngineRoot D:\UE_5.8 -ProjectDir C:\Temp\RmtHost -LossBurst -LagMs 35
```

The first client must disconnect and rejoin the same dedicated server in the same process. The test checks a new player ID and wire session, retirement of the original route, and all six property and RPC rounds. The recovery run injects a 225 ms loss burst and delay on the secondary transport. It checks retransmissions for every client, reliable RPC delivery, and final property values. See `Saved/Recovery` under the test project.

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

---

## 简体中文

[接入指南](Docs/GettingStarted.md#简体中文) · [多人示例项目下载](Fab/README.md#download-the-multiplayer-example) · [五客户端测试回放](Fab/Media/RepMultiThreads-Demo.mp4) · [问题反馈](https://github.com/mickiedd/RepMultiThreads-Plugin/issues)

[English](#repmultithreads-for-unreal-engine-58-and-59) · **简体中文**

[安装包验证结果](Tests/Results/Fab-Preflight.md) · [发布准备](Fab/README.md)

RepMultiThreads 是一款面向虚幻引擎 5.8 和 5.9 的原生 C++ 网络复制插件，以源码形式提供。引擎的 Actor 通道负责创建 Actor 并管理 NetGUID。插件通过独立的 UDP 通道发送已注册的属性和远程过程调用（RPC）。默认情况下，专用服务器运行 8 个复制工作线程和 1 个路由线程，每个客户端运行 1 个接收线程。属性赋值、复制通知和 RPC 实现仍在游戏线程上执行。

插件在运行时仅依赖虚幻引擎模块和平台的套接字库。其中，`UIpNetDriver` 来自引擎自带的 `OnlineSubsystemUtils`。为兼容已有的 C++ 代码，插件保留了原来的 `Ts` 命名。使用时无需安装脚本运行时、外部游戏模块、定制引擎补丁或独立的路由程序。

**专用服务器使用插件的网络驱动时，引擎原生的 Actor 复制扫描每秒执行一次。** `UGameNetDriver::ServerReplicateActors` 会立即执行首次扫描，之后每秒扫描一次。该设置影响此驱动管理的所有原生 Actor 通道，包括 Actor 的初始生成、网络相关性判断、移动同步和常规复制属性。新通道可能要等到下一次原生扫描才能建立。需要高频同步的游戏数据可使用插件提供的宏。连接发送缓冲区的刷新、游戏线程上的属性比较、回调执行和复制工作线程的调度均不受此频率限制。原生 RPC 也可以在两次扫描之间发送。

### 60 客户端最新基准测试

**当活跃 Actor 数为 100 时，服务器帧率从 33.9 FPS 提升至 326.8 FPS。** 启用多线程逐帧复制后，服务器下行流量减少了 60.9%，RPC 延迟的第 95 百分位数（p95）降低了 32.1%。与此同时，服务器所有线程每秒消耗的 CPU 周期总数增加了 26.7%，客户端平均帧率从 91.1 FPS 降至 70.9 FPS。

测试使用 Windows 版 UE 5.8.4，进行了两轮配对测试，对比引擎原生复制和使用 8 个工作线程的多线程复制。1 个专用服务器进程和 60 个客户端进程在同一台机器上通过本地回环通信，均未限制帧率。测试关闭了渲染，FPS 表示游戏世界每秒更新的次数。多线程模式设置了 `tsrep.MaxTsPendingTickRate=0`，原生 Actor 扫描频率保持在 1 Hz。

| 活跃 Actor 数 | 模式 | 服务器 FPS | 客户端平均 FPS | 下行流量 kB/s | RPC 延迟 p95 (ms) | 服务器 Mcycles/s |
| ---: | --- | ---: | ---: | ---: | ---: | ---: |
| 20 | 原生 | 64.54 | 81.92 | 449.3 | 34.09 | 2,536.8 |
| 20 | 多线程逐帧 | **396.16** | 81.26 | 194.6 | 19.28 | 2,681.9 |
| 100 | 原生 | 33.92 | 91.13 | 2,032.6 | 39.28 | 2,559.9 |
| 100 | 多线程逐帧 | **326.80** | 70.94 | 795.3 | 26.65 | 3,242.6 |
| 300 | 原生 | 7.11 | 89.67 | 4,275.5 | 97.30 | 2,580.9 |
| 300 | 多线程逐帧 | **226.07** | 46.92 | 2,090.9 | 48.15 | 4,543.6 |

服务器 Mcycles/s 表示服务器所有线程每秒消耗的 CPU 周期总数，单位为百万。下行流量仅统计发往客户端的有效载荷。RPC 延迟取各客户端回调延迟 p95 的中位数。活跃 Actor 数为 300 时，多线程模式能够维持每秒 10 次的目标更新频率，原生模式平均每秒更新 7.11 次。活跃 Actor 数为 20 时，两种模式均额外保留 40 个空闲 Actor，以便每个客户端都能通过自己拥有的 Actor 回传响应。

客户端验证了所有属性的最终值，服务器收到了 **全部 504,000 个可靠 RPC 回包**。在多线程逐帧模式下，活跃 Actor 数为 100 时，客户端观测到的不同属性更新时间戳占预期总数的 99.70%。活跃 Actor 数为 20 和 300 时，该比例均为 100%。

<details>
<summary>默认的 100 毫秒属性处理间隔</summary>

插件的默认设置为 `tsrep.MaxTsPendingTickRate=0.1`。使用此设置单独测试时，服务器收到了全部 126,000 个可靠 RPC 回包。由于这次测试期间机器的后台负载较低，结果单独列出，未计入上方的配对比较。

| 活跃 Actor 数 | 服务器 FPS | 客户端平均 FPS | 下行流量 kB/s | RPC 延迟 p95 (ms) | 属性延迟 p95 (ms) | 服务器 Mcycles/s |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 20 | 346.85 | 81.78 | 177.4 | 15.82 | 107.53 | 2,743.6 |
| 100 | 359.16 | 82.07 | 725.5 | 17.09 | 109.59 | 3,026.8 |
| 300 | 287.37 | 69.38 | 1,962.9 | 34.56 | 129.00 | 3,889.0 |

</details>

[完整基准测试报告](Tests/Results/UE58-Win64-60Clients.md) · [配对测试数据（CSV）](Tests/Results/UE58-Win64-60Clients.csv) · [默认间隔测试数据（CSV）](Tests/Results/UE58-Win64-60Clients-default.csv) · [运行基准测试](#对比引擎原生复制与插件复制)

### 安装

仓库中的插件描述文件默认使用 UE 5.8。通过源码安装到 UE 5.9 时，请在项目内的 `RepMultiThreads.uplugin` 副本中将 `EngineVersion` 改为 `5.9.0`。[打包脚本](Fab/README.md)和测试脚本会自动设置生成副本的引擎版本。

1. 源码安装时，将 `RepMultiThreads.uplugin`、`Source`、`Config`、`Resources` 和 `Docs` 复制到 `<Project>/Plugins/RepMultiThreads/`。通过 Fab 安装时，在 Epic Games 启动器中选择对应的引擎版本，无需再向项目中复制插件。在 **编辑 → 插件** 中启用 `RepMultiThreads` 并重启编辑器。只保留一份插件。插件描述文件会自动启用引擎自带的 IP 驱动依赖。
2. 在游戏模块的 `.Build.cs` 中添加依赖项 `"RepMultiThreads"`。如果模块的公共头文件中使用了插件类型，请将其加入公共依赖。
3. 将以下设置合并到 `Config/DefaultEngine.ini`。示例会清空继承的网络驱动定义。如果项目还需要其他驱动（如 Beacon 驱动），请将相应定义加回去。如果项目已有自定义的游戏实例类，请让它继承 `UTsGameInstanceBase`，然后将 `GameInstanceClass` 指向该子类。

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

4. 使用 UE 5.8 或 5.9 编译项目。请使用**专用服务器，并为每个客户端启动独立进程**。每个进程只能有一个活跃的游戏会话。插件不支持监听服务器、单进程多人 PIE 或 Iris。

主连接默认使用 UDP 端口 7777。工作线程在本地回环地址上绑定的 UDP 端口号为实际游戏端口号加 10000。路由器默认绑定 UDP 端口 9527，并将端口号告知客户端。可用 `-TsRepRouterPort=<port>` 修改路由端口。三个端口必须互不相同，且游戏端口号不得超过 55535。IPv6 启动参数请参阅 [Tests/Run.ps1](Tests/Run.ps1) 中的 `-IPv6` 设置。绑定链路本地地址时可使用 `-Multihome=fe80::1 -TsRepPrimaryScope=7`，请按实际网卡替换地址和索引。请勿将百分号和索引拼入引擎的地址参数。

在 **Tools → Validate RepMultiThreads Setup** 中检查设置，或在编辑器控制台中输入 `RepMultiThreads.ValidateSetup`。该工具只读检查网络驱动、连接类、游戏实例、Iris 和 UDP 端口配置。启动参数和端口实际占用情况仍需在运行时确认。参见[安装与接入指南](Docs/GettingStarted.md#简体中文)和[架构图](Fab/Media/Architecture.png)。

即使客户端只使用 IPv4，Win64 服务端也需要双栈套接字。插件使用引擎内部 BSD 套接字头文件来配置平台选项和 IPv6 作用域，升级引擎后应重新编译并测试。WebSocket 统计监听器默认关闭，启用后仅监听 `127.0.0.1`，Shipping 构建中不包含该监听器。仅在可信开发机上启用。

### 线程调度与数据包压缩

游戏线程比较属性值后，发布当前帧的属性数据。各组属性工作线程按先进先出（FIFO）的顺序取出待处理的值，生产者在每批数据准备完毕后通知发送线程。默认设置 `tsrep.MaxTsPendingTickRate=0.1` 允许每 100 毫秒处理一次属性。设为 `0` 后，每发布一帧数据就可以处理一次。属性复制频率限制器还会为每个接收方单独记录距上次序列化经过的时间。在这两种设置下，原生 Actor 的扫描频率均为 1 Hz。

独立的 RPC 工作线程可以逐帧处理已发布的调用，不受属性处理间隔限制。在两次原生扫描之间，RPC 线程可以与属性比较并行运行。需要执行原生扫描的帧中，驱动会先完成 Actor 注册和通道同步。如果只使用一个工作线程处理属性和 RPC，两者仍共用同一处理间隔。客户端接收线程等待套接字变为可读状态，等待超时后会执行维护任务。游戏逻辑回调仍在游戏线程上执行。

在同一轮处理中，如果多个客户端经过筛选后的属性变化掩码相同，工作线程就可以为这些客户端复用小型更新的编码结果。每个接收方仍独立维护网络相关性、所有权、复制频率、可靠传输和队列状态。小型属性记录按接收方分批进入发送队列，每批最多 32 条，每条记录都计入队列限额。

如果已注册的路由器和专用服务器位于同一进程，普通游戏消息可以直接在进程内传递，省去一次本地回环 UDP 转发。与客户端之间的通信仍使用 UDP。进程内转发时，插件会验证注册信息和路由。接收队列最多容纳 8,192 条记录，溢出计为转发失败。遇到突发流量时，路由器会在接收过程中提前唤醒消费线程。路由已知时，属性确认消息会直接发给该玩家对应的工作线程。在同一个 10 毫秒窗口内，多次唤醒共用全局和各客户端的字节配额。远程路由仍通过 UDP 转发。

客户端建立实时连接时会声明是否支持 LZ4。对于有效载荷至少为 64 字节的完整数据包，服务器使用引擎自带的 LZ4 编解码器。只有在计入压缩头后仍能节省至少 16 字节时，服务器才发送压缩结果。回放、分片数据包和不支持该功能的客户端沿用原始格式。如果双方还协商启用了字节重排，发送方会在 LZ4 压缩前将相似属性记录中相同位置的字节排列在一起，并对相邻值进行差分编码。每个数据包都可独立解码。在服务器上设置 `tsrep.PacketCompression=0` 即可关闭压缩，接收端无需更改。

在没有丢包、主连接只需发送空确认包（ACK）时，专用服务器的驱动可以将发送时间推迟到上次发包后的第 50 毫秒。收到数据束（Bunch）、检测到丢包、已有数据待发送或触发强制刷新时，驱动会跳过这段等待。设置 `tsrep.IdleAckInterval=0` 可关闭此功能。

发送队列对每个接收方的限制为 1,024 条记录或 512 KiB，全局限制为 65,536 条记录或 64 MiB，任一限制先达到即生效。向 60 个客户端发送 300 个 Actor 的快照，一次可能产生 18,000 条独立记录。主工作线程采用轮询调度，每次 Tick 最多取出 4,096 条记录，同时受单独的字节配额限制。记录最长可在队列中停留 5 秒。

### 复制动态生成的 Actor

让 Actor 继承 `TsActorBase.h` 中的 `ATsActorBase`，并在构造函数里设置 `bReplicates = true`。使用反射宏声明属性，按需声明本地无参通知函数。为避免重复发送，请勿再将插件管理的字段加入引擎的常规生命周期复制属性列表。

```cpp
// 在 Actor 类中声明以下成员
UPROPERTY()
int32 Sequence = 0;

UPROPERTY()
uint64 Stamp = 0;

UFUNCTION()
void OnRep_Sequence();

virtual void PostActorCreated() override;
```

引入 `TsRep.h`。服务器和客户端都要在基类注册实例前注册相同的字段。

```cpp
void AMyActor::PostActorCreated()
{
    REGISTER_ASYNC_PUBLIC_PROPERTY(Sequence);
    REGISTER_ASYNC_PUBLIC_PROPERTY_NO_COMPARE(Stamp);
    Super::PostActorCreated();
}
```

插件会为两个字段生成初始快照。后续更新时，直接在服务器上为 `Sequence` 赋值，插件会自动比较新旧值。为 `Stamp` 赋值后，还要在服务器的游戏线程上调用 `PUSH_ASYNC_PROPERTY(this, Stamp);`。即使首次收到的值与构造函数中的默认值相同，客户端也会收到一次通知。重复收到相同的重发数据不会再次触发通知。

| 注册宏 | 接收方 |
| --- | --- |
| `REGISTER_ASYNC_PUBLIC_PROPERTY` | 所有与该 Actor 具有网络相关性的客户端 |
| `REGISTER_ASYNC_PRIVATE_PROPERTY` | 拥有该 Actor 的客户端 |
| `REGISTER_ASYNC_SIMULATED_PROPERTY` | 除所有者以外的所有相关客户端 |
| `REGISTER_ASYNC_NOTREPLICATE_PROPERTY` | 不向任何客户端复制 |

每个宏都有带 `_NO_COMPARE` 后缀的版本。原生属性复制路径支持布尔值、数值标量、枚举、`FString` 和实现了原生 `NetSerialize` 的结构体。结构体的序列化必须能在没有包映射表（Package Map）的情况下运行。此路径不支持数组或任意对象引用。

使用 RPC 时，先用 `UFUNCTION(NetMulticast, Reliable)` 等反射宏声明网络函数，照常编写对应的 `_Implementation` 方法，再通过参数数量匹配的宏调用，例如 `RPC_THREE_PARAMS(this, AnnounceRound, Sequence, Stamp, Label);`。客户端向服务器发送 RPC 时，应使用该客户端拥有的 Actor 或玩家控制器。双向调用示例见[测试声明](Tests/Host/Source/RmtHost/RmtGameMode.h)和[实现代码](Tests/Host/Source/RmtHost/RmtGameMode.cpp)。

### 运行验证项目

在 Windows 上安装 UE 5.8 或 5.9 和 C++ 构建工具，准备一个空目录。在仓库根目录打开 PowerShell，运行以下命令。使用 5.9 时，请为每条命令指定 `-EngineRoot D:\UE_5.9`，包括打包和基准测试。两个引擎版本需要单独的项目目录。

```powershell
.\Tests\Run.ps1 -EngineRoot D:\UE_5.8 -ProjectDir C:\Temp\RmtHost -ClientCount 20 -Shipping
.\Tests\Run.ps1 -EngineRoot D:\UE_5.8 -ProjectDir C:\Temp\RmtHost -Stage Network -ClientCount 20 -IPv6
```

第一条命令以 [Tests/Host](Tests/Host) 为模板创建最小测试项目，复制插件，关闭 Unity Build 后编译 Development Editor 目标，并通过可选的 `-Shipping` 参数构建 Win64 Shipping 游戏目标。随后脚本会运行 `RepMultiThreads.` 自动化测试套件，并在 IPv4 本地回环上启动 **1 个专用服务器进程和 20 个独立客户端进程**。第二条命令复用已有构建，改用 IPv6 测试。修改源码后，请使用新目录重新构建。要复用已有构建，可用 `-Stage Automation` 或 `-Stage Network` 分别重跑自动化测试或网络测试。网络测试和基准测试均支持通过 `-ClientCount` 指定 2 至 60 个客户端，默认值为 5。服务器启动 URL 中的 `MaxPlayers` 仅对当前会话生效。

每个客户端拥有一个测试用的探针 Actor，同时观察其他所有探针。初始快照加上 5 轮更新，20 个客户端共执行 2,400 次 Actor 状态校验，60 个客户端共执行 21,600 次。服务器校验所有客户端的会话身份、所有者标记和校验和后，才会进入下一轮。最后一次组播会触发对最终状态和通知次数的复核。

- **属性复制**涵盖自动变化检测、显式推送、64 位数值、Unicode 字符串、空字符串，以及仅所有者可见、跳过所有者和从不复制的字段。一个通过原生 `NetSerialize` 序列化为 3 字节的结构体会在非零数据和全零重置之间交替切换。客户端检查结构体的两个字段，并统计每次通知。游戏实例还会单独校验一个全局值和每个客户端各自的私有值。
- **RPC 测试**涵盖可靠的客户端上报、定向回复、全体组播、跳过所有者的组播、无参数的结束调用以及不可靠的组播脉冲。脉冲校验假定本地回环没有丢包。在有丢包的网络上，不可靠 RPC 无法保证送达。
- **线程验证**在 Development 构建中使用 `-RmtTraceWorkers` 记录每条处理路径首次成功执行的操作。脚本根据实际线程 ID，核对 4 个属性工作线程按玩家执行的序列化、全局和私有变量分发、RPC 分发、网络收发以及 RPC 统计。每个客户端的接收线程都必须处理属性和 RPC。Shipping 构建不包含这些跟踪点。

出现上报缺失或重复、玩家身份不一致、缺少工作线程活动、超时、断言失败、触发 `ensure`、网络进程报错或异常退出时，脚本会判定测试失败。各进程的日志位于生成项目的 `Saved/Verification` 目录。

默认情况下，运行时测试使用 `UnrealEditor.exe -server` 和 `-game`，并关闭渲染。Shipping 检查只编译和链接游戏目标，不会烘焙资源或启动打包后的游戏。验证范围限于 Win64 本地回环，其他平台及互联网环境下的延迟尚未测试。套接字实现使用了 UE 私有的 BSD 套接字头文件来设置平台特有的绑定选项，升级引擎时请检查这些头文件。

### 重连与丢包恢复测试

编译新的验证项目后，分别运行以下命令。如果已完成 Development 客户端打包，可以追加 `-StagedClients`。

```powershell
.\Tests\Run.ps1 -EngineRoot D:\UE_5.8 -ProjectDir C:\Temp\RmtHost -Stage Network -ClientCount 5 -Reconnect
.\Tests\Benchmark.ps1 -EngineRoot D:\UE_5.8 -ProjectDir C:\Temp\RmtHost -LossBurst -LagMs 35
```

第一个客户端必须在同一进程内断开并重新连接同一台专用服务器。测试会确认玩家 ID 和网络会话已更新、旧路由已失效，并验证全部六轮属性与 RPC 复制。第二条命令在插件的传输层模拟 225 毫秒的连续丢包和 35 毫秒的延迟，检查每个客户端的重传、可靠 RPC 和最终属性值。结果单独保存在验证项目的 `Saved/Recovery`，不计入性能基准。

### 对比引擎原生复制与插件复制

服务器 CPU 消耗、游戏帧率、RPC 延迟和送达情况见 [60 客户端无帧率上限对比](Tests/Results/UE58-Win64-60Clients.md)和 [20 客户端性能与帧率报告](Tests/Results/UE58-Win64-Performance.md)。[上一轮优化报告](Tests/Results/UE58-Win64-Optimized.md)还对比了数据包压缩效果。[首次 20 客户端测试](Tests/Results/UE58-Win64-20Clients.md)中，插件驱动同样以 1 Hz 执行原生扫描。[早期 5 客户端测试](Tests/Results/UE58-Win64.md)中，两种模式都在服务器的每一帧执行原生 Actor 扫描。

使用当前版本的源码重新构建 Win64 验证项目。所有模式使用同一张地图、同一个专用服务器可执行文件和相同的客户端配置。大规模测试建议用 `StageClients.ps1` 烘焙资源并准备好 Development 版游戏客户端，以降低内存占用。以下命令会运行 IPv4 和 IPv6 网络测试，并对三种模式各进行两轮基准测试，第二轮的执行顺序与第一轮相反。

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

| 模式 | Actor 属性和可靠 RPC | 服务器调度方式 |
| --- | --- | --- |
| Native | 引擎自带的 `UIpNetDriver`、`DOREPLIFETIME` 和原生 RPC，关闭 Iris | 每个服务器帧执行一次原生扫描 |
| Workers | RepMultiThreads 宏，8 个工作线程 | 原生 Actor 扫描频率为 1 Hz，属性处理间隔默认为 100 毫秒，RPC 可在每次发布新帧时处理 |
| WorkersTick | 同样的插件和宏 | 原生 Actor 扫描频率为 1 Hz，`tsrep.MaxTsPendingTickRate=0` 允许工作线程在服务器每次 Tick 时处理属性 |

`-Uncapped` 会在测试期间取消客户端和服务器的帧率上限以及服务器的 Tick 频率上限，并关闭帧率平滑。各进程会在日志中记录实际生效的限制。测试负载的目标更新频率为 10 Hz，插件驱动的原生 Actor 扫描频率为 1 Hz，两者均独立于帧率。可通过 `-ServerCpuMask` 和 `-ClientCpuMask` 将服务器和客户端分配到不同的逻辑处理器。请根据本机的处理器布局选择掩码，并在所有对比测试中使用相同的设置。

属性处理间隔的覆盖设置只对指定的基准测试进程生效。测试程序会验证网络驱动和工作线程数量，在每次刷新网络连接时通过引擎的复制帧计数器统计原生 Actor 扫描次数，再与插件驱动自身的计数交叉核对。原生 IP 驱动必须在每个服务器帧执行一次扫描。插件驱动在 10 秒测量窗口内的平均原生扫描频率必须在 0.8 至 1.2 Hz 之间。测试期间会关闭插件自身的性能分析，并记录网络速率和后台 CPU 负载。

未指定 `-Uncapped` 时，服务器默认目标帧率为 30 FPS，客户端为 60 FPS。两者均使用 `-nullrhi`，因此 FPS 衡量的是关闭渲染后游戏世界每秒更新的次数。每个客户端记录每次世界 Tick 的结束时间，并通过 Windows 共享时钟统计与服务器测量窗口完全一致的时间段内的帧数。报告列出服务器帧率、客户端平均帧率，以及该阶段平均帧率最低的客户端的结果。最低值按整个阶段的平均帧率计算，无法反映单帧卡顿。

[60 客户端报告](Tests/Results/UE58-Win64-60Clients.md)使用 `-Modes Native,WorkersTick -Pairs 2` 进行配对比较，另用 `-Modes Workers -Pairs 1` 单独测试默认间隔。在 `runs.csv` 中，`timed_echoes` 表示测量窗口内收到的回包数，`drain_ms` 表示窗口结束后等待所有客户端完成测试所用的额外时间。要单独评估属性复制频率限制器对中间更新的影响，可以使用 `-Modes Workers -DisableFrequencyLimit` 重跑测试。此时属性处理间隔仍为 100 毫秒，测试进程使用 `tsrep.IsReplicationFrequencyLimitationEnabled=0`。

要单独评估数据包压缩的影响，可以使用 `-Modes WorkersTick -Pairs 1 -DisableCompression` 重跑测试。汇总脚本将测量窗口内各组工作线程消耗的 CPU 周期写入 `worker-cycles.csv`，将包括准备阶段在内的整个运行期间的完整数据包有效载荷大小写入 `compression.csv`。查看测量窗口内两条传输通道的流量请使用 `runs.csv`。脚本也能读取缺少新增诊断日志的旧版测试数据。

测量开始前，服务器每批准备 8 个始终具有网络相关性的 Actor。当客户端超过 20 个时，相邻两批的启动时间至少相隔 160 毫秒。活跃 Actor 数少于客户端数时，两种驱动都会为每个客户端保留一个归其所有的探针 Actor，用于可靠回包。当有 60 个客户端和 20 个活跃 Actor 时，其余 40 个探针的属性保持不变，更新频率设为 1 Hz。每个客户端先验证自己拥有的 Actor 和全部 Actor 的初始状态，随后预热 2 秒。

每次更新时，服务器都会为每个活跃 Actor 修改 3 个 32 位整数和 1 个 64 位时间戳，并将活跃 Actor 按每组最多 20 个分组，每组发送一条可靠组播消息。各客户端校验消息内容后，通过自己拥有的 Actor 发送可靠回包。服务器按目标频率持续发送更新，无需等待回包。客户端会校验所有字段的最终值，所有可靠消息及其回包均须送达。

300 个 Actor 的测试阶段用于检验所有客户端保持连接时的持续负载。要单独对初次创建通道的过程进行压力测试，可加上 `-SetupBatch 4095`，让服务器在一次 Tick 内创建该阶段所有新增的 Actor。每次运行都会启动新进程，偶数轮会反转各模式的执行顺序。汇总脚本会拒绝失败或不完整的测试结果，并保留原始日志。

建议结合 `report.md`、`runs.csv` 和 `summary.csv` 阅读结果。评估 CPU 或带宽消耗下降的原因时，请先比较客户端实际观测到的不同更新时间戳占预期总数的比例。即使最终状态正确送达，中间多次变更也可能合并为一次更新。服务器的世界更新时间已包含网络刷新时间，两者不能相加。各项速率按测量窗口统计，延迟则覆盖消息传输和回调调度，包含测量结束后才完成的处理。该测试使用 Windows 共享性能计数器，仅适用于同一台机器上的进程。

测量代码位于 [RmtBenchmark.cpp](Tests/Host/Source/RmtHost/RmtBenchmark.cpp) 和 [RmtBenchMetrics.cpp](Tests/Host/Source/RmtHost/RmtBenchMetrics.cpp)。仅当 Development 版服务器以 `-RmtBenchmark` 参数启动时，插件才会统计发出的 UDP 有效载荷。验证项目还会统计引擎 IP 驱动完成数据包处理后发出的字节数。统计范围不含操作系统添加的协议头、内部路由流量和客户端上行流量。
