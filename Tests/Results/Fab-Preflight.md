# RepMultiThreads 2.0 Win64 package tests

The test machine ran Windows 11. All peers used loopback and a null renderer. Each server was a separate `UnrealEditor.exe -server` process. The public [benchmark](UE58-Win64-60Clients.md) measures a separate UE 5.8.4 performance run. These checks measure correctness.

## UE 5.8.4

| Check | Result |
| --- | --- |
| AutomationTool BuildPlugin | Passed Development Editor, Development Game and Shipping Game |
| Separate RmtHost example | Development Editor and Game built without precompiled headers |
| Runtime and editor automation | 283 runtime tests and 3 editor tests passed. The setup command accepted the example settings. |
| Five clients, eight server workers | IPv4 and IPv6 each passed six rounds after client 1 disconnected and rejoined in the same process |
| Transport recovery | All five clients triggered retransmission. All 300 reliable replies arrived and the final property values matched. |
| Example README | Two clients, one reconnect and six rounds passed |
| Larger regression test | 60 staged Development clients passed on IPv4 and IPv6 separately |

The 60-client runs used the minimal [test host](../Host) and the plugin source. Each run verified 21,600 actor observations, 54,000 client-side RPC deliveries across the five update rounds and 360 client reports. Checks cover owner and skip-owner filtering, notifications, worker thread IDs and routing. The interactive example additionally enables Unreal's built-in ACL assets and local online subsystem to avoid editor startup warnings.

## Reproduce the checks

Follow the [packaging guide](../../Fab/README.md) to build the source ZIP and run the isolated example. The example test checks both DLL hashes and the paths loaded by the editor. The host is compiled with an external plugin source folder. Its temporary descriptor change is then reverted and the editor loads the packaged modules using `UE_ADDITIONAL_PLUGIN_PATHS`. Only one copy is active.

The recovery test uses a 225 ms loss burst and 35 ms of injected delay on the plugin transport. The reconnect check requires a fresh player and session, retirement of the old route and successful replication after rejoining. The separate [60-client instructions](UE58-Win64-60Clients.md) cover the staged client configuration.

The Launcher engine installations lack a Win64 Development Server target. A cooked standalone Server executable, installation through Fab, public internet transport and rendered frame rates remain unverified. The Shipping result covers compilation and linking.
