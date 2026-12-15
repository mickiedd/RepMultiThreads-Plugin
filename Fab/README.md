# Preparing a Fab submission

[Package test results](../Tests/Results/Fab-Preflight.md) · [Listing text](Listing.md) · [Thumbnail](Media/Thumbnail.png) · [Worker diagram](Media/Architecture.png) · [Benchmark](Media/Benchmark.png) · [Test replay](Media/RepMultiThreads-Demo.mp4)

## Build a candidate

From the repository root on a Windows machine with Unreal C++ prerequisites, run the following in PowerShell. Use a separate output directory for each engine version.

```powershell
$Version = '5.8'
$Root = "D:\UE_$Version"
$Output = ".\Saved\Fab\UE$($Version.Replace('.',''))"
$Files = .\Tools\Package-Fab.ps1 -EngineVersion $Version -Preflight -OutputDir $Output
$Plugin = ($Files | Where-Object { (Split-Path $_.Archive -Leaf) -like 'RepMultiThreads-*' }).Archive
.\Tools\Test-FabBuild.ps1 -EngineRoot $Root -Archive $Plugin -MaxParallelActions 8
```

`Package-Fab.ps1` packages a single source plugin and a separate example. It sets the target engine version on the packaged descriptors, checks the publisher headers and plugin icon, filters the file trees, and reads the ZIP entries back for verification. The example requires RepMultiThreads to be installed in the engine. It includes no project plugin copy.

Extract each build into a new folder. The ZIPs use fixed timestamps to make repeated packaging reproducible. Extracting over a previously built project can cause UnrealBuildTool to reuse stale binaries. The example explicitly enables the engine's animation compression library and local online subsystem. UE 5.9 also needs the bundled Cascade plugin during cooking.

`Test-FabBuild.ps1` extracts a trusted archive built from this checkout, runs AutomationTool's `BuildPlugin` for Win64, checks the three targets and inspects the output. It waits for the engine build lock, limits parallelism for the child process, and restores the previous environment. Successful runs save the archive hash, log location and binary output directory in `Saved/FabBuilds/<run>/Verified.json`. Use that binary build only for testing.

## Verify the example

### Isolated check before a Launcher installation

Use the `Verified.json` path from the successful build directory. Run this on your own trusted packages only. The destination must be a new directory.

```powershell
$BuildRecord = Read-Host 'Path to Verified.json'
$Example = ($Files | Where-Object { (Split-Path $_.Archive -Leaf) -like 'RmtHost-*' }).Archive
$Destination = Join-Path $env:TEMP ("RmtExample-" + [guid]::NewGuid().ToString('N').Substring(0,8))
.\Tools\Test-FabExample.ps1 -EngineRoot $Root -Verification $BuildRecord -Example $Example -Destination $Destination
```

This builds Development Editor and Game without precompiled headers using an external source copy. It restores the original project descriptor, sets aside project-built plugin DLLs and uses Unreal's process-local `UE_ADDITIONAL_PLUGIN_PATHS` to load the AutomationTool binaries. It checks the loaded paths and hashes, runs the runtime and editor suites, verifies five clients with reconnect on IPv4 and IPv6, then tests a 225 ms loss burst and 35 ms of injected delay. Results go to `VerifiedExample.json` and the example's `Saved` folder.

### Check the distribution channel separately

1. Use the matching engine and install the built plugin in its engine plugin directory in an isolated test installation. Ensure there is only one copy.
2. Extract the RmtHost ZIP separately. Follow its README to build and start the example, run the editor validator, and launch the server and clients.
3. For additional checks the source repository's test runner can use this already-built project with `-Stage Automation` and `-Stage Network`. Use the engine version and the extracted RmtHost directory as `-EngineRoot` and `-ProjectDir`.
4. On an engine with Win64 Development Server support, create a separate test host with `Tests/Run.ps1 -Stage Build -StagedServer` and stage the clients with `Tests/StageClients.ps1`. Then run `Tests/Run.ps1 -Stage Network -StagedServer -StagedClients` against the same project. A launcher installation without the Server target can run the editor dedicated server tests. Document which server executable you used.

## Prepare the listing

- Review the [current technical requirements](https://www.fab.com/o/technical-requirements) and [publisher setup](https://dev.epicgames.com/documentation/fab/publisher-get-started-in-fab). Confirm publisher verification, distribution rights, support details, pricing and license choices. The repository includes preserved legacy notices and uses Unreal's bundled dependencies. Check for any additional third-party material before each upload.
- Create a Code Plugin draft. Take the product ID from the publisher portal. Copy the proposed text from [Listing.md](Listing.md), complete the required fields and add the example download link for each version. Include only engine versions tested against the final source. New listings must include the latest engine version.
- Mark the use of generative AI accurately. AI assistance was used for development, documentation and promotional materials. The video visualizes a recorded five-client test. Its order follows the logs and its timing is illustrative. The benchmark graphic reports a specific headless UE 5.8.4 run.
- Run the following in place of the preflight step for each version. Paste the real product ID when prompted. Check the generated `FabURL` against the draft. The script checks GUID syntax locally and cannot confirm that a product belongs to the publisher.

```powershell
$Id = Read-Host 'Fab product ID'
$Files = .\Tools\Package-Fab.ps1 -EngineVersion $Version -FabProductId $Id -OutputDir $Output
$Plugin = ($Files | Where-Object { (Split-Path $_.Archive -Leaf) -like 'RepMultiThreads-*' }).Archive
.\Tools\Test-FabBuild.ps1 -EngineRoot $Root -Archive $Plugin
```

Upload each verified **source ZIP** to its own accessible project file link. Host each **example ZIP** separately. Check access to the documentation, support and example links without signing in. Keep preflight archives, Unreal build products and internal logs out of the submission. Review [Fab's listing workflow](https://dev.epicgames.com/documentation/en-us/fab/publishing-assets-for-sale-or-free-download-in-fab) before submitting.

## Rebuild the media

The diagrams use original vector artwork. The numeric fixture for the video omits paths, endpoints and session tokens. The renderer uses Windows fonts and Node.js. Video encoding requires FFmpeg on PATH.

```powershell
npm install --prefix Saved/Art --no-fund --no-audit @resvg/resvg-js@2.6.2
node Tools/Art/Render.cjs
node Tools/Art/Demo.cjs
```

The video is written to `Saved/Fab/RepMultiThreads-Demo.mp4`. Check it and the gallery against the [media specifications](https://dev.epicgames.com/documentation/fab/asset-file-format-and-structure-requirements-in-fab).
