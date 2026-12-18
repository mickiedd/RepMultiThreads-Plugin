# Copyright 2026 Mickie Zhou. All Rights Reserved.
#Requires -Version 5.1
<#
.SYNOPSIS
Build a plugin ZIP produced by Package-Fab.ps1 in AutomationTool's disposable host.
.EXAMPLE
.\Tools\Test-FabBuild.ps1 -EngineRoot D:\UE_5.8 -Archive .\Saved\Fab\RepMultiThreads-2.0-UE5.8-PREFLIGHT.zip
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $EngineRoot,
    [Parameter(Mandatory)] [string] $Archive,
    [string] $WorkRoot = (Join-Path $PSScriptRoot '..\Saved\FabBuilds'),
    [ValidateRange(1,128)] [int] $MaxParallelActions = 8
)
$ErrorActionPreference = 'Stop'
$EngineRoot = (Resolve-Path -LiteralPath $EngineRoot).Path
$Archive = (Resolve-Path -LiteralPath $Archive).Path
$Version = Get-Content -Raw -LiteralPath (Join-Path $EngineRoot 'Engine\Build\Build.version') | ConvertFrom-Json
$Line = "$($Version.MajorVersion).$($Version.MinorVersion)"
$UAT = Join-Path $EngineRoot 'Engine\Build\BatchFiles\RunUAT.bat'
if (!(Test-Path -LiteralPath $UAT)) { throw "Missing $UAT" }
# BuildPlugin clears its output folder. Only ever give it a fresh child.
$Run = Join-Path ([IO.Path]::GetFullPath($WorkRoot)) ("UE$Line-" + [guid]::NewGuid().ToString('N').Substring(0,10))
$null = New-Item -ItemType Directory -Path $Run
Write-Host "Verification directory $Run"
$InputDir = Join-Path $Run 'Input'
$OutputDir = Join-Path $Run 'Build'
$Log = Join-Path $Run 'BuildPlugin.log'
$Hash = (Get-FileHash -LiteralPath $Archive -Algorithm SHA256).Hash
Expand-Archive -LiteralPath $Archive -DestinationPath $InputDir
$Descriptor = Join-Path $InputDir 'RepMultiThreads\RepMultiThreads.uplugin'
$Metadata = Get-Content -Raw -LiteralPath $Descriptor | ConvertFrom-Json
if ($Metadata.EngineVersion -ne "$Line.0") {
    throw "Package targets $($Metadata.EngineVersion), engine is $Line"
}
Write-Host "Testing SHA256 $Hash"
# BuildPlugin invokes three separate UBT processes without -WaitMutex.
# Take the same per-engine lock as Build.bat so an unrelated queued build
# cannot take the mutex between the editor, Development and Shipping calls.
$BuildBat = (Resolve-Path (Join-Path $EngineRoot 'Engine\Build\BatchFiles\Build.bat')).Path
$LockFile = Join-Path $env:TMP ($BuildBat.Replace('\','-').Replace(':','') + '.lock')
$Lock = $null
$Deadline = [DateTime]::UtcNow.AddMinutes(30)
$PreviousXge = $env:UnrealBuildTool_BuildConfiguration__bAllowXGE
$PreviousMax = $env:UnrealBuildTool_BuildConfiguration__MaxParallelActions
try {
    while (!$Lock) {
        try { $Lock = [IO.File]::Open($LockFile, 'OpenOrCreate', 'Write', 'None') }
        catch [IO.IOException] {
            if ([DateTime]::UtcNow -ge $Deadline) { throw }
            Start-Sleep -Seconds 2
        }
    }
    # Use UBT's process-scoped config. BuildPlugin doesn't forward -NoXGE
    # or -MaxParallelActions on its command line.
    $env:UnrealBuildTool_BuildConfiguration__bAllowXGE = 'false'
    $env:UnrealBuildTool_BuildConfiguration__MaxParallelActions = "$MaxParallelActions"
    & $UAT BuildPlugin "-Plugin=$Descriptor" "-Package=$OutputDir" -Rocket -TargetPlatforms=Win64 -NoCompile -NoP4 -utf8output *> $Log
    $Exit = $LASTEXITCODE
} finally {
    $env:UnrealBuildTool_BuildConfiguration__bAllowXGE = $PreviousXge
    $env:UnrealBuildTool_BuildConfiguration__MaxParallelActions = $PreviousMax
    if ($Lock) { $Lock.Dispose() }
}
Get-Content -LiteralPath $Log -Tail 8
if ($Exit) { throw "BuildPlugin failed ($Exit). See $Log" }
foreach ($Item in @(
    'RepMultiThreads.uplugin', 'Docs\GettingStarted.md', 'Resources\Icon128.png',
    'Binaries\Win64\UnrealEditor-RepMultiThreads.dll',
    'Binaries\Win64\UnrealEditor-RepMultiThreadsEditor.dll',
    'Source\RepMultiThreads\RepMultiThreads.Build.cs',
    'Source\RepMultiThreadsEditor\RepMultiThreadsEditor.Build.cs',
    'Source\RepMultiThreadsEditor\Public\RepMultiThreadsEditorModule.h'
)) {
    if (!(Test-Path -LiteralPath (Join-Path $OutputDir $Item) -PathType Leaf)) { throw "Missing $Item in built plugin" }
}
foreach ($Target in 'UnrealEditor Win64 Development','UnrealGame Win64 Development','UnrealGame Win64 Shipping') {
    if (!(Select-String -LiteralPath $Log -SimpleMatch -Pattern $Target -Quiet)) { throw "No build evidence for $Target in $Log" }
}
if ((Get-FileHash -LiteralPath $Archive -Algorithm SHA256).Hash -ne $Hash) {
    throw 'The input archive changed during the build. Rerun against the new file.'
}
[pscustomobject]@{
    Engine = "$Line.$($Version.PatchVersion)"
    SHA256 = $Hash
    Archive = $Archive
    BuiltPlugin = $OutputDir
    Log = $Log
} | ConvertTo-Json | Tee-Object -FilePath (Join-Path $Run 'Verified.json')
