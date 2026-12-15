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

The first command creates a minimal project from [Tests/Host](Tests/Host), copies the plugin, compiles the Development Editor target with unity builds disabled and builds the optional Win64 Shipping game target. It runs the `RepMultiThreads.` automation suite, then starts a headless server and two clients on IPv4 loopback. The second command reuses that build for IPv6. Use a fresh directory to test source changes. `-Stage Automation` and `-Stage Network` rerun an existing build.

The network test checks eight distinct server worker IDs, a receive worker per client, and six acknowledged rounds per client. It verifies automatic and explicit pushes, exact 64-bit values, Unicode and empty strings, owner filtering, notification counts, and reliable server and multicast RPCs. The runner fails on missing success markers, timeouts, assertions, ensures or abnormal process exits. Logs are in the generated project's `Saved/Verification` directory.

The runtime test uses `UnrealEditor.exe -server` and `-game` with the null renderer. The Shipping check compiles and links the game target. It does not cook or launch a packaged game. Verification covers Win64 loopback. Other platforms and internet latency are untested. The socket implementation uses UE 5.8's private BSD socket headers for platform-specific bind options, so check those headers when upgrading Unreal.
