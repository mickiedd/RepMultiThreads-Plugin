# RepMultiThreads — Multithreaded Network Replication

## Short description

Move property serialization and RPC delivery to worker threads on Win64 dedicated servers. Includes a C++ API, an editor setup check and a multiplayer example.

## Description

RepMultiThreads gives selected properties and RPCs a separate path over UDP. Register fields in C++ and choose who receives them. For example, send a score to every relevant client, keep inventory counts private to the owner, or multicast an event to everyone except the owner.

The game thread publishes changes, workers serialize and send updates, and the receiving game thread applies properties and runs callbacks. For infrequent changes, you can push updates explicitly. Unreal's actor channels still handle spawning and network identities.

**Check the native update rate before integrating.** After the first scan, the custom driver scans native replicated actors once per second by default. This can delay spawns, movement and ordinary property updates. Worker properties have a separate 100 ms default interval and can also run every tick.

Run **Tools → Validate RepMultiThreads Setup** in the editor, then try the separate RmtHost example. It demonstrates initial snapshots, property notifications, client reports, reliable and unreliable RPCs, and reconnects. The video replays events from a five-client test with illustrative timing.

In a [UE 5.8.4 benchmark](https://github.com/mickiedd/RepMultiThreads-Plugin/blob/main/Tests/Results/UE58-Win64-60Clients.md) with 60 clients and 100 active actors, per-tick workers raised the server tick rate from 33.9 to 326.8 ticks per second. Outbound UDP payload fell 60.9% and the 95th percentile RPC callback time fell from 39.28 ms to 26.65 ms. Total server CPU cycles per second rose 26.7% and the mean client tick rate fell from 91.1 to 70.9. All processes ran on one Windows PC with rendering disabled.

## Technical details

| Item | Details |
| --- | --- |
| Tested engines | UE 5.8.4 and UE 5.9.0 on Windows |
| Code modules | RepMultiThreads (Runtime), RepMultiThreadsEditor (Editor) |
| Platform | Windows x64 for development and runtime |
| Networking | Dedicated server and a separate process per client. The server needs dual-stack sockets. Clients must be able to reach both the game and router UDP ports. |
| Integration | C++ project, custom driver and game instance, matching plugin versions on all peers |
| Engine dependencies | Uses Unreal's bundled OnlineSubsystemUtils plugin and LZ4 codec. No external scripting runtime or separate router executable is required. |
| Default cadence | One native actor scan per second after the initial scan, 100 ms worker property interval |
| Supported fields | Booleans, numbers, enums, strings and native NetSerialize structs that support a null package map |
| Exclusions | Iris, listen servers, single-process multiplayer PIE, arbitrary arrays and object references on the native macro property path |
| Documentation | [Setup guide in English and Simplified Chinese](https://github.com/mickiedd/RepMultiThreads-Plugin/blob/main/Docs/GettingStarted.md) |
| UE 5.8 example | [Download RmtHost for UE 5.8](https://raw.githubusercontent.com/mickiedd/RepMultiThreads-Plugin/main/Fab/Examples/RmtHost-2.0-UE5.8.zip) |
| UE 5.9 example | [Download RmtHost for UE 5.9](https://raw.githubusercontent.com/mickiedd/RepMultiThreads-Plugin/main/Fab/Examples/RmtHost-2.0-UE5.9.zip) |
| Example requirements | Install the matching plugin first. Each example contains the C++ project and instructions for a local dedicated server and two clients. |
| Verification | [Package test results and server configuration](https://github.com/mickiedd/RepMultiThreads-Plugin/blob/main/Tests/Results/Fab-Preflight.md) |
| Support | [GitHub Issues](https://github.com/mickiedd/RepMultiThreads-Plugin/issues) |

## Suggested tags

Multiplayer, Networking, Replication, C++, Dedicated Server, Multithreading, RPC

## AI disclosure

Generative AI assisted with plugin development, documentation and promotional materials.
