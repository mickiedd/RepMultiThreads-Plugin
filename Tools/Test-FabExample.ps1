# Copyright 2026 Mickie Zhou. All Rights Reserved.
#Requires -Version 5.1
<#
.SYNOPSIS
Test a trusted RmtHost example ZIP against the output of Test-FabBuild.ps1.
.DESCRIPTION
Uses a fresh test folder. Never installs into an engine or edits an input archive.
Builds the example from source, then runs it with the separate UAT-built modules.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $EngineRoot,
    [Parameter(Mandatory)] [string] $Verification,
    [Parameter(Mandatory)] [string] $Example,
    [Parameter(Mandatory)] [string] $Destination,
    [ValidateRange(1,128)] [int] $MaxParallelActions = 8
)
$ErrorActionPreference = 'Stop'
$EngineRoot = (Resolve-Path -LiteralPath $EngineRoot).Path
$Example = (Resolve-Path -LiteralPath $Example).Path
$ExampleHash = (Get-FileHash -LiteralPath $Example).Hash
$Tests = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..\Tests')).Path
. "$Tests\Headless.ps1"
$Build = Join-Path $EngineRoot 'Engine\Build\BatchFiles\Build.bat'
$Result = Get-Content -LiteralPath $Verification -Raw | ConvertFrom-Json
$Line = Get-RmtEngineLine $EngineRoot
if (!$Result.Engine.StartsWith("$Line.") -or (Get-FileHash -LiteralPath $Result.Archive).Hash -ne $Result.SHA256) {
    throw 'Use the matching engine and an unchanged source archive from Test-FabBuild.ps1.'
}
if (Test-Path -LiteralPath $Destination) { throw 'Choose a new path for -Destination.' }
$Root = (New-Item -ItemType Directory -Path $Destination).FullName
$ProjectDir = Join-Path $Root 'RmtHost'
$Project = Join-Path $ProjectDir 'RmtHost.uproject'
Expand-Archive -LiteralPath $Example -DestinationPath $Root
Assert-RmtHostEngine $Project $EngineRoot
if (Test-Path -LiteralPath "$ProjectDir\Plugins") { throw 'Expected a standalone example without a plugin copy.' }

# UBT needs a source plugin when building outside an engine installation.
# Keep the separate runtime package away from all build outputs.
Expand-Archive -LiteralPath $Result.Archive -DestinationPath "$Root\BuildPlugins"
$External = Join-Path $Root 'RuntimePlugins'
$Plugin = Join-Path $External 'RepMultiThreads'
$null = New-Item -ItemType Directory -Path $Plugin
foreach ($Item in 'RepMultiThreads.uplugin','Binaries','Source','Config','Resources','Docs') {
    $Path = Join-Path $Result.BuiltPlugin $Item
    if (Test-Path -LiteralPath $Path) { Copy-Item -LiteralPath $Path -Destination $Plugin -Recurse }
}
$Original = [IO.File]::ReadAllBytes($Project)
$Utf8 = [Text.UTF8Encoding]::new($false)
$PreviousPath = $env:UE_ADDITIONAL_PLUGIN_PATHS
try {
    $env:UE_ADDITIONAL_PLUGIN_PATHS = $null
    $Descriptor = Get-Content -LiteralPath $Project -Raw | ConvertFrom-Json
    $Descriptor | Add-Member -NotePropertyName AdditionalPluginDirectories -NotePropertyValue @('../BuildPlugins')
    [IO.File]::WriteAllText($Project, ($Descriptor | ConvertTo-Json -Depth 10), $Utf8)
    foreach ($Target in 'RmtHostEditor','RmtHost') {
        $Log = Join-Path $Root "$Target.log"
        Write-Host "Building $Target. Log at $Log"
        # Different engine versions have separate mutexes but share UBT's default log.
        & $Build $Target Win64 Development "-Project=$Project" "-Log=$Root\$Target-UBT.log" -WaitMutex -NoHotReloadFromIDE -NoXGE -DisableAdaptiveUnity -NoPCH "-MaxParallelActions=$MaxParallelActions" *> $Log
        if ($LASTEXITCODE) { throw "$Target failed ($LASTEXITCODE). See $Log" }
    }
} finally {
    [IO.File]::WriteAllBytes($Project, $Original)
    $env:UE_ADDITIONAL_PLUGIN_PATHS = $PreviousPath
}

# With AdditionalPluginDirectories, UBT can place locally compiled plugin
# DLLs beside the game module. Leave only the host in the project's module
# manifest or Windows may load the same reflected classes twice.
$Bin = Join-Path $ProjectDir 'Binaries\Win64'
$Manifest = Join-Path $Bin 'UnrealEditor.modules'
$Modules = Get-Content -LiteralPath $Manifest -Raw | ConvertFrom-Json
$Local = (New-Item -ItemType Directory -Path (Join-Path $Root 'BuiltLocally')).FullName
Copy-Item -LiteralPath $Manifest -Destination $Local
$Names = 'RepMultiThreads','RepMultiThreadsEditor'
foreach ($Name in $Names) {
    $Modules.Modules.PSObject.Properties.Remove($Name)
    foreach ($Extension in '.dll','.pdb') {
        $File = Join-Path $Bin "UnrealEditor-$Name$Extension"
        if (Test-Path -LiteralPath $File -PathType Leaf) { Move-Item -LiteralPath $File -Destination $Local }
    }
}
[IO.File]::WriteAllText($Manifest, ($Modules | ConvertTo-Json -Depth 10), $Utf8)

$ArgsCommon = @{ ProjectDir = $ProjectDir; EngineRoot = $EngineRoot; TimeoutSeconds = 600 }
try {
    $env:UE_ADDITIONAL_PLUGIN_PATHS = $External
    & "$Tests\Run.ps1" @ArgsCommon -Stage Automation
    $Validator = @(Get-ChildItem "$ProjectDir\Saved\Verification\*\validator.log" -File)
    if ($Validator.Count -ne 1) { throw 'Expected exactly one editor validation log.' }
    $LogText = (Get-Content -LiteralPath $Validator[0].FullName -Raw).Replace('\','/')
    foreach ($Name in $Names) {
        $File = "Binaries\Win64\UnrealEditor-$Name.dll"
        $Actual = Join-Path $Plugin $File
        if ((Get-FileHash -LiteralPath $Actual).Hash -ne (Get-FileHash -LiteralPath (Join-Path $Result.BuiltPlugin $File)).Hash -or
            !$LogText.Contains($Actual.Replace('\','/'))) {
            throw "No evidence of loading the external UAT binary $Actual."
        }
    }
    & "$Tests\Run.ps1" @ArgsCommon -Stage Network -ClientCount 5 -Reconnect
    & "$Tests\Run.ps1" @ArgsCommon -Stage Network -ClientCount 5 -Reconnect -IPv6
    & "$Tests\Benchmark.ps1" @ArgsCommon -ClientCount 5 -LossBurst -LagMs 35
} finally {
    $env:UE_ADDITIONAL_PLUGIN_PATHS = $PreviousPath
}
if ((Get-FileHash -LiteralPath $Example).Hash -ne $ExampleHash -or
    (Get-FileHash -LiteralPath $Result.Archive).Hash -ne $Result.SHA256) {
    throw 'An input archive changed during testing. Rerun against the new files.'
}
[pscustomobject]@{
    Engine = $Result.Engine
    PluginSHA256 = $Result.SHA256
    ExampleSHA256 = $ExampleHash
    Project = $Project
    ExternalPlugins = $External
    Validator = $Validator[0].FullName
} | ConvertTo-Json | Tee-Object -FilePath "$Root\VerifiedExample.json"
