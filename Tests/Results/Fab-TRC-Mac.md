# RepMultiThreads 2.0 technical review on Mac

Reviewed the supplied one-page UE Full TRC against the local submission materials. The reviewer marked media, functionality, compilation and third-party placement as failed. The PDF did not identify the rejected image or name a third-party library.

## Test scope

UE 5.8.4 on Apple Silicon, with Mac added to both allow lists in an isolated build copy. The distribution descriptors still declare Win64. The test host used the UE 5.8 example descriptor, a Development Editor build with precompiled headers disabled, and separate headless processes. Editor usage analytics were disabled for the run after an engine analytics startup crash with the minimal test host.

- AutomationTool BuildPlugin passed Editor Development, Game Development and Game Shipping for arm64 and x86_64. Verified both universal module binaries, the Nova Core sources and GettingStarted.md in the output. The engine reported a missing MetalShaderConverter include directory for both game builds. The build environment also reported deprecated UBA settings.
- All 10 Python tests passed with PowerShell available, including both engine packaging variants.
- All 284 runtime tests and three editor tests passed. The editor setup validator passed.
- IPv4 and IPv6 loopback each passed six rounds with one dedicated server, two separate clients, eight workers and one same-process reconnect.
- Earlier Windows results in [Fab-Preflight.md](Fab-Preflight.md) predate these changes. Retest both supported engines on Windows before submission.

## Checklist

| PDF item | Local result and remaining checks |
| --- | --- |
| Text accuracy and relevance | Reviewed the draft against the API, host and recorded benchmark. Performance claims describe the earlier Windows runs. |
| English text | English draft exported successfully, including technical fields. |
| Repeat resubmissions | Publisher history unavailable. |
| Media accuracy | Replaced the abstract cover with three property registrations checked against RmtGameMode.cpp. Reviewed the worker diagram, benchmark and sampled replay frames. Confirm the actual portal images before resubmitting. |
| Technical fields complete | Draft includes modules, versions, platforms, setup, limitations, examples and support. Portal fields unverified. |
| Dependencies and prerequisites | Draft identifies C++, the driver, game instance, OnlineSubsystemUtils, engine LZ4 and dual-stack requirements. |
| Single project or plugin per link | Each local archive has one root. Hosted submission links unverified. |
| Engine versions match | Separate 5.8 and 5.9 descriptor checks passed. Only 5.8.4 built locally. |
| Distribution method | Source plugin and separate example ZIPs. Verify Code Plugin selection in Fab. |
| Asset folders | Inspected source, resources, configuration and documentation locations. |
| Unused folders and assets | No game assets. The packager includes an empty Content directory for Unreal. |
| Nanite | Inapplicable. |
| Additional files | Two example ZIPs under 30 KB each. Verify the uploaded set. |
| Free documentation | GettingStarted.md included in the plugin and linked from the draft. |
| Visual asset defects | No rendered game assets. |
| Complete and working | Mac host opened and passed the tests above. Win64 rebuild remains outstanding. |
| Scale and orientation | No spatial assets. |
| Offensive content | None identified during local review. |
| Megascans | No Megascans assets in the archives. |
| Epic sample material | No sample asset packs found. Existing Epic notices preserved. Publisher must confirm source provenance. |
| EngineVersion | 5.8.0 and 5.9.0 verified in generated descriptors. |
| Platform lists | Both modules match the Win64 listing. |
| Copyright | Package tests check the publisher and year on every source file. |
| Path length | Longest plugin path 94 characters including root, below 170. |
| Build errors and warnings | Mac host rebuilt cleanly. MSVC C3859 and C1076 cited Windows paging error 1455. Both modules now disable PCH on Win64. Check available commit memory and rerun BuildPlugin on Windows. |
| Local folders | ZIP checks exclude Binaries, Build, Intermediate and Saved. |
| FilterPlugin.ini | Includes Docs recursively. |
| Third-party location | Nova Core marked tracker and receiver source moved under Source/ThirdParty/NovaCore with forwarding includes. No bundled Python packages. Engine LZ4 is referenced through Unreal. |
| Third Party Software form | Confirm rights and current declaration with the publisher. No access to the submitted form. |
| Human-readable source | ZIP tests compare the packaged source with the checkout. No external compiled libraries found. |

The PDF has no individual checks under Maps, Art, MetaHumans, Smart Assets or Audio. The product contains no assets in those categories. The preflight archives intentionally omit the Fab product ID.
