# RepMultiThreads for Win64

[简体中文](#简体中文) · [Example code](https://github.com/mickiedd/RepMultiThreads-Plugin/tree/main/Tests/Host) · [Support](https://github.com/mickiedd/RepMultiThreads-Plugin/issues)

Use a C++ project, a dedicated server, and a separate process for each client. One process owns one session. The plugin uses Unreal's IP driver and native actor channels. Listen servers, multiplayer in a single PIE process and Iris are unsupported. Use identical plugin builds on the server and clients.

## Install and check the project

1. For a Fab installation, install the plugin into the matching engine version from the Epic Games Launcher library. Open **Edit → Plugins**, enable **RepMultiThreads**, then restart. Keep only one copy. For a source checkout instead, put the descriptor, `Source`, `Config`, `Resources` and `Docs` in `Plugins/RepMultiThreads` under the project and enable it in the project descriptor.
2. Add `"RepMultiThreads"` to your module's dependency list in `.Build.cs`. Use a public dependency if module headers expose plugin types. Rebuild the editor target and each runtime target.
3. Merge the following into the project's `Config/DefaultEngine.ini`. The clear operation removes inherited net drivers. Restore any other definitions your game needs, such as beacons. If you already have a game instance, derive it from `UTsGameInstanceBase` and select that subclass.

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

4. After saving and restarting, choose **Tools → Validate RepMultiThreads Setup**. For log output only, enter `RepMultiThreads.ValidateSetup` in the editor console. Resolve the reported errors and check any warnings. The validator reads configuration for the current platform. It does not bind sockets, change files or predict launch overrides.
5. Test a dedicated server and separate clients. Default UDP ports are 7777 for the game and 9527 for the router. The worker uses loopback on the actual game port plus 10000. Keep the game port at or below 55535, avoid collisions, and enable IPv6 dual-stack socket support on the server even for IPv4 clients. Override the router with `-TsRepRouterPort=PORT`. Remote clients need reachability to both the game and router ports. Keep the worker port local.

For a link-local IPv6 bind, supply the interface index separately. For example, use `-TsRepPrimaryIPv6 -Multihome=fe80::1 -TsRepPrimaryScope=7` with the address and index of your network adapter. Windows needs a plain numeric address in Unreal's `-Multihome` option. Omit the scope for loopback and global addresses.

## Add a server-spawned actor

This example uses `SpawnActor` at runtime. Actors loaded from a map do not use this `PostActorCreated` path. For struct properties, the native `NetSerialize` implementation must be able to run with a null package map.

Derive a native actor from `ATsActorBase` and set `bReplicates = true` in its constructor. Include `TsActorBase.h` in its header and `TsRep.h` in the implementation. Register fields in the same order on every peer. Leave plugin fields out of `GetLifetimeReplicatedProps`.

```cpp
// Actor header, inside AMyActor
UPROPERTY()
int32 Sequence = 0;

UFUNCTION()
void OnRep_Sequence();

UFUNCTION(NetMulticast, Reliable)
void Announce(int32 Value);

virtual void PostActorCreated() override;
```

```cpp
void AMyActor::PostActorCreated()
{
    REGISTER_ASYNC_PUBLIC_PROPERTY(Sequence);
    Super::PostActorCreated();
}

void AMyActor::OnRep_Sequence()
{
    UE_LOG(LogTemp, Display, TEXT("Received %d"), Sequence);
}

void AMyActor::Announce_Implementation(int32 Value)
{
    UE_LOG(LogTemp, Display, TEXT("Announcement %d"), Value);
}
```

On the server game thread, once clients know the actor, change `Sequence` and call `RPC_ONE_PARAMS(this, Announce, Sequence);` from an actor method. The receiver processes the property and RPC independently. Pass values needed by the RPC explicitly. Use `REGISTER_ASYNC_PRIVATE_PROPERTY` to limit updates to the owner. A `_NO_COMPARE` field needs `PUSH_ASYNC_PROPERTY(this, FieldName);` after subsequent server changes. See `ARmtProbe` and `ARmtController` in the example for both RPC directions, ownership checks and explicit pushes.

## Deployment limits

- The dedicated driver scans **all native actors at 1 Hz** after its initial pass. Spawns, native fields and relevancy changes can wait for that pass. The default worker property interval is 100 ms. Set `tsrep.MaxTsPendingTickRate=0` for each published frame. Serialization and sending run on workers. Gameplay callbacks run on the game thread.
- Use the separate RmtHost example with an engine installation. Its README covers a local test. The public [verification runner](https://github.com/mickiedd/RepMultiThreads-Plugin#run-the-verification-project) creates a separate source project. Avoid having a duplicate engine and project plugin when using that runner.
- The optional WebSocket statistics listener is disabled by default. On trusted development machines, enable `tsrep.WsDebug.Enable=1` and the relevant capture switch. Use `tsrep.IsTsRepThreadStatEnabled=1` on the server or `tsrep.ClientBandwidthProfile.Enable=1` on the client. Non-Shipping builds listen on IPv4 loopback only, without application authentication. The default TCP ports are 9876 for a server and 9877 for a client. Assign distinct ports when running multiple listeners.
- The secondary transport uses engine-bundled LZ4 when peers agree. Windows socket options depend on engine-internal BSD socket headers. Revalidate every engine update. The repository's local loopback measurements are workload specific. Confirm latency, CPU, bandwidth and packet loss on your deployment network.

## 简体中文

使用 Win64 C++ 项目、独立专用服务器和各自独立的客户端进程。每个进程仅运行一个游戏会话。服务器和客户端应安装同一版本的插件。不支持监听服务器、单进程多人 PIE 和 Iris。

1. 从 Fab 安装时，在 Epic Games 启动器中将插件安装到对应版本的引擎，在编辑器的 **编辑 → 插件** 中启用 RepMultiThreads 并重启。使用源码时，将描述文件、`Source`、`Config`、`Resources` 和 `Docs` 放入项目的 `Plugins/RepMultiThreads` 并启用插件。引擎和项目中只保留一份。
2. 在游戏模块的 `.Build.cs` 中添加 `"RepMultiThreads"` 依赖。按照上方示例合并 `DefaultEngine.ini`，保留项目需要的其他网络驱动。自定义游戏实例应继承 `UTsGameInstanceBase`。重新编译编辑器和运行时目标。
3. 在 **Tools → Validate RepMultiThreads Setup** 中检查设置，或在编辑器控制台输入 `RepMultiThreads.ValidateSetup`。检查器只读取配置，不会修改文件、绑定端口或检查命令行覆盖项。
4. 上方示例适用于服务端通过 `SpawnActor` 动态生成的 Actor。直接从地图加载的 Actor 不会走这个 `PostActorCreated` 注册流程。服务端和客户端应以相同顺序注册属性。不要再通过原生复制列表发送同一属性。结构体的原生 `NetSerialize` 必须支持空的 PackageMap。RPC 所需的数据应作为参数传递，不能假定相应的属性已先到达。
5. 游戏和路由器的默认 UDP 端口分别为 7777 和 9527。工作线程使用实际游戏端口加 10000 的本机回环端口。确保三个端口互不冲突，游戏端口不超过 55535。即使只连接 IPv4 客户端，服务端也需要支持双栈套接字。

绑定 IPv6 链路本地地址时，请将网卡索引单独传入，例如 `-TsRepPrimaryIPv6 -Multihome=fe80::1 -TsRepPrimaryScope=7`。请替换为本机的地址和网卡索引。Windows 下的 `-Multihome` 只接受纯数字地址。回环地址和全局地址无需指定网卡索引。

专用服务器对全部原生 Actor 的扫描频率为每秒一次，可能影响生成、原生属性和网络相关性变化。工作线程默认每 100 毫秒处理一次属性。设置 `tsrep.MaxTsPendingTickRate=0` 可按发布帧处理。游戏逻辑回调仍在游戏线程执行。WebSocket 统计默认关闭，仅在非 Shipping 构建中监听本机 IPv4 回环地址。请在目标部署环境中重新测量性能。
