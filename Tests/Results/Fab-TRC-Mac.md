# RepMultiThreads 2.0 technical review on Mac

Reviewed the supplied one-page UE Full TRC against the local submission materials. The reviewer marked media, functionality, compilation and third-party placement as failed. The PDF did not identify the rejected image or name a third-party library.

## Test scope

UE 5.8.4 on Apple Silicon, with Mac added to both allow lists in an isolated build copy. The distribution descriptors still declare Win64. The test host used the UE 5.8 example descriptor, a Development Editor build with precompiled headers disabled, and separate headless processes. Editor usage analytics were disabled for the run after an engine analytics startup crash with the minimal test host.

- AutomationTool BuildPlugin passed Editor Development, Game Development and Game Shipping for arm64 and x86_64. Verified both universal module binaries, the Nova Core sources and GettingStarted.md in the output. The engine reported a missing MetalShaderConverter include directory for both game builds. The build environment also reported deprecated UBA settings.
- All 10 Python tests passed with PowerShell available, including both engine packaging variants.
- All 284 runtime tests and three editor tests passed. The editor setup validator passed.
- IPv4 and IPv6 loopback each passed six rounds with one dedicated server, two separate clients, eight workers and one same-process reconnect.
- Earlier Windows results in [Fab-Preflight.md](Fab-Preflight.md) predate these changes. Retest both supported engines on Windows before submission.

## Full review of all 30 PDF rows

Pass covers the checked repository, public links or generated archives. Partial identifies a local check with outstanding external evidence. Blocked means publisher records are required. N/A applies to features absent from the package. The PDF column records the original review.

- Exported 12 draft fields and checked 15 technical rows. All six listing URLs returned HTTP 200 without authentication. Both downloaded examples matched the published SHA-256 values and passed ZIP integrity checks.
- Recomputed the 100-actor medians from UE58-Win64-60Clients.csv. Server ticks rose from 33.92 to 326.80 per second, RPC p95 fell from 39.28 to 26.65 ms, payload fell 60.9%, CPU cycles rose 26.7% and mean client ticks fell from 91.1 to 70.9 per second. All match the draft at its stated precision.
- Decoded all three 1920×1080 PNGs, the entire 1920×1080 H.264 video and the 128×128 icon without decode errors. Visual review covered stills and sampled video frames.
- Rebuilt both source packages and examples. Each plugin has 170 entries and each example 14. Compared every retained entry byte for byte against the previous preflight archives. Only the empty plugin Content directory changed. The Mac build and gameplay evidence above comes from the prior run with identical source.
- Checked archive inventories for Unreal assets, maps, binaries, Python and extra project descriptors. Searched Source, Docs and the draft for Nanite, Quixel and Megascans references. Reviewed publisher notices separately from rights verification.

## Checklist

| # | PDF | Result | PDF item | Local result and remaining checks |
| --- | --- | --- | --- | --- |
| 1 | Pass | Pass | Text accuracy and relevance | Reviewed the draft against the API, host and recorded benchmark. Performance claims describe the earlier Windows runs. |
| 2 | Pass | Pass | English text | English draft exported successfully, including technical fields. |
| 3 | — | Blocked | Repeat resubmissions | Publisher history unavailable. |
| 4 | Fail | Partial | Media accuracy | Replaced the abstract cover with three property registrations checked against RmtGameMode.cpp. Reviewed the worker diagram, benchmark and sampled replay frames. Confirm the actual portal images before resubmitting. |
| 5 | Pass | Partial | Technical fields complete | Draft includes modules, versions, platforms, setup, limitations, examples and support. Portal fields unverified. |
| 6 | Pass | Pass | Dependencies and prerequisites | Draft identifies C++, the driver, game instance, OnlineSubsystemUtils, engine LZ4 and dual-stack requirements. |
| 7 | Pass | Partial | Single project or plugin per link | Each local archive has one root. Both linked GitHub projects verified. Private Fab upload links unverified. |
| 8 | Pass | Partial | Engine versions match | Separate 5.8 and 5.9 descriptor checks passed. Only 5.8.4 built locally. |
| 9 | Pass | Partial | Distribution method | Source plugin and separate example ZIPs. Verify Code Plugin selection in Fab. |
| 10 | Pass | Pass | Asset folders | Inspected source, resources, configuration and documentation locations. |
| 11 | Pass | Pass | Unused folders and assets | No game assets. Removed the empty Content directory from the code-only plugin. Retained it in RmtHost. |
| 12 | — | N/A | Nanite | Inapplicable. |
| 13 | Pass | Partial | Additional files | Two public example ZIPs total 53,419 bytes. Verify the uploaded set. |
| 14 | Pass | Pass | Free documentation | GettingStarted.md included in the plugin and linked from the draft. |
| 15 | — | N/A | Visual asset defects | No rendered game assets. |
| 16 | Fail | Partial | Complete and working | Mac host opened and passed the tests above. Win64 rebuild remains outstanding. |
| 17 | — | N/A | Scale and orientation | No spatial assets. |
| 18 | Pass | Pass | Offensive content | None identified during local review. |
| 19 | Pass | Pass | Megascans | No Megascans assets in the archives. |
| 20 | Pass | Partial | Epic sample material | No sample asset packs found. Existing Epic notices preserved. Publisher must confirm source provenance. |
| 21 | Pass | Pass | EngineVersion | 5.8.0 and 5.9.0 verified in generated descriptors. |
| 22 | Pass | Pass | Platform lists | Both modules match the Win64 listing. |
| 23 | Pass | Pass | Copyright | Package tests check the publisher and year on every source file. |
| 24 | Pass | Pass | Path length | Longest plugin path 94 characters including root, below 170. |
| 25 | Fail | Partial | Build errors and warnings | Mac host rebuilt cleanly. MSVC C3859 and C1076 cited Windows paging error 1455. Both modules now disable PCH on Win64. Check available commit memory and rerun BuildPlugin on Windows. |
| 26 | Pass | Pass | Local folders | ZIP checks exclude Binaries, Build, Intermediate and Saved. |
| 27 | Pass | Pass | FilterPlugin.ini | Includes Docs recursively. |
| 28 | Fail | Partial | Third-party location | Nova Core marked tracker and receiver source moved under Source/ThirdParty/NovaCore with forwarding includes. No bundled Python packages. Engine LZ4 is referenced through Unreal. |
| 29 | Pass | Blocked | Third Party Software form | Confirm rights and current declaration with the publisher. No access to the submitted form. |
| 30 | Pass | Pass | Human-readable source | ZIP tests compare the packaged source with the checkout. No external compiled libraries found. |

The PDF has no individual checks under Maps, Art, MetaHumans, Smart Assets or Audio. The product contains no assets in those categories. The preflight archives intentionally omit the Fab product ID.
