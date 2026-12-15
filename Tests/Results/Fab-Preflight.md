# RepMultiThreads 2.0 Win64 package tests

The test machine ran Windows 11. All peers used loopback and a null renderer. Each server was a separate `UnrealEditor.exe -server` process. The public [benchmark](UE58-Win64-60Clients.md) measures a separate UE 5.8.4 performance run. These checks measure correctness.

## December 15, 2026

| Win64 check | UE 5.8.4 | UE 5.9.0 |
| --- | --- | --- |
| AutomationTool BuildPlugin | 3/3 targets | 3/3 targets |
| Separate example, Development Editor and Game | Both built | Both built |
| Runtime tests | 283/283 | 283/283 |
| Editor tests and live setup validation | 3/3, valid | 3/3, valid |
| Example README, two clients and one reconnect | 6/6 rounds | 6/6 rounds |
| Five clients with same-process reconnect, IPv4 and IPv6 | 6/6 per family | 6/6 per family |
| Clients showing retransmission during loss test | 5/5 | 5/5 |
| Reliable replies after loss and delay injection | 300/300 | 300/300 |
| 60 uncapped clients, IPv4 | 6/6 rounds | 6/6 rounds |
| 60 uncapped clients, IPv6 | 6/6 rounds | 6/6 rounds |

The [per-run counts](Fab-Win64-60Clients.csv) come from four independent runs. Each used one dedicated server process, eight server workers and 60 staged Development clients. Each client checked 60 actors in the initial snapshot and five updates. Each run verified 21,600 actor observations, 360 reliable reports and 54,000 client RPC deliveries across the update rounds. Those deliveries included 18,000 multicasts, 300 owner-only calls, 17,700 skip-owner calls and 18,000 unreliable pulses. The runner also checked the worker thread IDs, owner and observer values, and notification counts.

### Build and runtime details

- BuildPlugin compiled Development Editor, Development Game and Shipping Game. The final source builds used unity compilation with precompiled headers and adaptive unity disabled. The UE 5.9 toolchain reported a dependency warning in Epic's bundled Fab plugin concerning ToolsetRegistry. The RepMultiThreads modules compiled without warnings.
- The example project ships separately. It explicitly enables Unreal's ACL assets and local online subsystem. UE 5.9 also needs Cascade for the renderer settings queried during cook. The UE 5.9 client cook completed with zero errors and zero warnings. UE 5.8 used the existing minimal test host cook. In each case the staged executable matched the rebuilt Development Game executable.
- Both [RmtHost downloads](../../Fab/README.md#download-the-multiplayer-example) were extracted into fresh folders and built for Development Editor and Game. The validator and network tests used the corresponding external plugin binaries from BuildPlugin. The downloads contain the same source, configuration and project descriptors as the preflight examples. Only the local preflight warning was removed from each README. The 60-client rows above refer to the separate staged runs.
- The IPv6 scope test passes an unscoped literal to the engine and restores the numeric interface index with `-TsRepPrimaryScope`. Network runs used loopback. They do not demonstrate connectivity over a physical link-local network.

## Reproduce the checks

Follow the [packaging guide](../../Fab/README.md) to build the source ZIP and run the isolated example. The example test checks both DLL hashes and the paths loaded by the editor. The host is compiled with an external plugin source folder. Its temporary descriptor change is then reverted and the editor loads the packaged modules using `UE_ADDITIONAL_PLUGIN_PATHS`. Only one copy is active.

The recovery test uses a 225 ms loss burst and 35 ms of injected delay on the plugin transport. The reconnect check requires a fresh player and session, retirement of the old route and successful replication after rejoining. The separate [60-client instructions](UE58-Win64-60Clients.md) cover the staged client configuration.

The Launcher engine installations lack a Win64 Development Server target. A cooked standalone Server executable, installation through Fab, public internet transport and rendered frame rates remain unverified. The Shipping result covers compilation and linking.
