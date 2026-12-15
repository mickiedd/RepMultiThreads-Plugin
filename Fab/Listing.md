# RepMultiThreads — Multithreaded Network Replication

## Short description

Move property serialization and RPC delivery onto worker threads for Win64 dedicated servers. A C++ API, editor setup check and multiplayer example help you integrate and test the plugin.

## Description

Give frequently changing properties and RPCs their own network path. RepMultiThreads keeps Unreal actor channels for spawning and network identities. Your game thread publishes changes, workers prepare and send the data over UDP, and the receiving game thread applies properties and runs callbacks.

Choose which fields to register. Send a public score to relevant clients, keep private values on the owning client, or exclude the owner from a multicast. For infrequent changes, use an explicit push instead of comparing values each frame.

- Configure a custom IP NetDriver and use **Tools → Validate RepMultiThreads Setup** to check saved settings.
- Use the native C++ registration and RPC macros. No scripting runtime or separate router executable is required.
- Test initial snapshots, property notifications, client reports, reliable and unreliable RPCs, and session recovery in the example project.
- Inspect the [Win64 test methodology and results](https://github.com/mickiedd/RepMultiThreads-Plugin/blob/main/Tests/Results/UE58-Win64-60Clients.md) before choosing a replication cadence.

## Technical details

| Item | Details |
| --- | --- |
| Tested engines | UE 5.8.4 and UE 5.9.0 on Windows |
| Code modules | RepMultiThreads (Runtime), RepMultiThreadsEditor (Editor) |
| Platform | Windows x64 for development and runtime |
| Networking | Dedicated server and a separate process per client. Requires dual-stack sockets on the server. |
| Integration | C++ project, custom driver and game instance, matching plugin versions on all peers |
| Engine dependencies | Includes Unreal's bundled OnlineSubsystemUtils and LZ4 codec |
| Default cadence | One native actor scan per second after the initial scan, 100 ms worker property interval |
| Supported fields | Booleans, numbers, enums, strings and native NetSerialize structs that support a null package map |
| Exclusions | Iris, listen servers, single-process multiplayer PIE, arbitrary arrays and object references on the native macro property path |
| Documentation | [English and Simplified Chinese](https://github.com/mickiedd/RepMultiThreads-Plugin/blob/main/Docs/GettingStarted.md) |
| Verification | [Package test results and server configuration](https://github.com/mickiedd/RepMultiThreads-Plugin/blob/main/Tests/Results/Fab-Preflight.md) |
| Support | [GitHub Issues](https://github.com/mickiedd/RepMultiThreads-Plugin/issues) |

**Check the 1 Hz tradeoff before adopting this driver.** It affects all native replicated actors, including spawns, movement and ordinary replicated fields. Registered worker fields and RPCs have their own schedules. The UDP router and game port must be reachable by your clients.

The gallery benchmark used 60 headless clients on the same Windows PC as the server under UE 5.8.4. At 100 active actors, per-tick workers raised server tick rate and reduced outbound UDP payload and RPC p95. Total server CPU cycles per second rose and mean client tick rate fell. The results describe this particular workload. They do not measure rendering or internet performance.

## 简体中文简介

RepMultiThreads 面向 Win64 专用服务器。插件将已注册属性的序列化和 RPC 分发交给工作线程，保留虚幻引擎原有的 Actor 通道用于生成和网络标识。接收端在游戏线程中应用属性并执行回调。插件提供 C++ 宏接口、编辑器配置检查和独立的多人示例项目。

使用该驱动后，服务器在首次扫描后每秒只扫描一次原生 Actor，可能影响生成、移动和普通属性复制。插件属性默认每 100 毫秒处理一次，也可以逐帧处理。服务端需要双栈套接字，每个客户端需要独立进程。不支持 Iris、监听服务器或单进程多人 PIE。基准数据来自本机无渲染测试。请在自己的项目中同时评估服务端总 CPU 开销和客户端帧率。
