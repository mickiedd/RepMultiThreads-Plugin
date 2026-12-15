[CmdletBinding()]
param(
    [string] $EngineRoot = 'D:\UE_5.8',
    [string] $ProjectDir = (Join-Path $env:TEMP ('RmtHost-' + [guid]::NewGuid().ToString('N'))),
    [ValidateSet('All', 'Build', 'Automation', 'Network')] [string] $Stage = 'All',
    [ValidateRange(1024, 55535)] [int] $Port = 18771,
    [ValidateRange(1024, 65535)] [int] $RouterPort = 18772,
    [switch] $IPv6,
    [switch] $Shipping,
    [int] $TimeoutSeconds = 600
)
$ErrorActionPreference = 'Stop'
$ProjectDir = [IO.Path]::GetFullPath($ProjectDir)
$Project = Join-Path $ProjectDir 'RmtHost.uproject'
$Editor = Join-Path $EngineRoot 'Engine\Binaries\Win64\UnrealEditor.exe'
$Build = Join-Path $EngineRoot 'Engine\Build\BatchFiles\Build.bat'
Write-Host "UE project $Project"

if ($Stage -in 'All','Build') {
    if (Test-Path -LiteralPath $ProjectDir) {
        if (Get-ChildItem -LiteralPath $ProjectDir -Force) { throw "Choose an empty project directory. Found files in $ProjectDir" }
    }
    $Plugin = Join-Path $ProjectDir 'Plugins\RepMultiThreads'
    New-Item -ItemType Directory -Path $Plugin -Force | Out-Null
    Copy-Item -Path "$PSScriptRoot\Host\*" -Destination $ProjectDir -Recurse
    Copy-Item -LiteralPath "$PSScriptRoot\..\RepMultiThreads.uplugin" -Destination $Plugin
    Copy-Item -LiteralPath "$PSScriptRoot\..\Source" -Destination $Plugin -Recurse
    & $Build RmtHostEditor Win64 Development "-Project=$Project" -WaitMutex -NoHotReloadFromIDE -NoXGE -NoUnity -MaxParallelActions=11
    if ($LASTEXITCODE) { throw "Editor build failed ($LASTEXITCODE)" }
    if ($Shipping) {
        & $Build RmtHost Win64 Shipping "-Project=$Project" -WaitMutex -NoXGE -DisableAdaptiveUnity -MaxParallelActions=11
        if ($LASTEXITCODE) { throw "Shipping build failed ($LASTEXITCODE)" }
    }
    if ($Stage -eq 'Build') { return }
}

if (!(Test-Path -LiteralPath $Project)) { throw "Build a fresh project first with -Stage Build" }
$Evidence = Join-Path $ProjectDir ('Saved\Verification\' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
New-Item -ItemType Directory -Path $Evidence -Force | Out-Null
Write-Host "Logs $Evidence"
$StopFile = Join-Path $Evidence 'stop.flag'
# Multiple editor processes share this host. Avoid concurrent writes to the same AutoSDK log
# and waiting on unrelated UBT jobs after the targets have already been built.
$Common = "-Multiprocess -nullrhi -nosound -unattended -nopause -nosplash -NoCrashDialog -NoLiveCoding -NoShaderCompile -NoLogTimes -TsRepRouterPort=$RouterPort"

function Start-RmtProcess([string] $Name, [string] $Options) {
    $Log = Join-Path $Evidence "$Name.log"
    $Arguments = '"' + $Project + '" ' + $Options + ' ' + $Common + ' -abslog="' + $Log + '"'
    $Process = Start-Process -FilePath $Editor -ArgumentList $Arguments -WindowStyle Hidden -PassThru
    return [pscustomobject]@{ Process=$Process; Log=$Log; Name=$Name }
}

function Get-RmtLogText($Run) {
    if (Test-Path -LiteralPath $Run.Log) { return (Get-Content -LiteralPath $Run.Log -Raw) }
    return ''
}

if ($Stage -in 'All','Automation') {
    $Automation = Start-RmtProcess 'automation' '/Engine/Maps/Entry -game -ExecCmds="Automation RunTests RepMultiThreads." -TestExit="Automation Test Queue Empty"'
    if (!$Automation.Process.WaitForExit($TimeoutSeconds * 1000)) {
        $Automation.Process.Kill()
        throw "Automation timed out. See $($Automation.Log)"
    }
    $Log = Get-RmtLogText $Automation
    $Passed = [regex]::Matches($Log, 'Test Completed. Result=\{Success\}').Count
    $Discovered = [regex]::Match($Log, 'Found (\d+) automation tests').Groups[1].Value
    if ($Automation.Process.ExitCode -ne 0 -or $Passed -eq 0 -or $Passed -ne [int]$Discovered -or $Log -match 'Result=\{Fail|Fatal error|Assertion failed|Ensure condition failed') {
        throw "Automation failed. See $($Automation.Log)"
    }
    Write-Host "$Passed automation tests passed"
}

if ($Stage -in 'All','Network') {
    $Peers = @()
    $BindAddress = '127.0.0.1'
    $Family = 'IPv4'
    $ConnectURL = "127.0.0.1:$Port"
    $Flag = ' -FORCELOGFLUSH -RmtSmokeStopFile="' + $StopFile + '"'
    if ($IPv6) {
        $BindAddress = '::1'
        $Family = 'IPv6'
        $ConnectURL = "[::1]:$Port"
        $Flag += ' -TsRepPrimaryIPv6 -ini:Engine:[SystemSettings]:tsrep.EnableIPv6=1'
    }
    $Deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSeconds)
    function Wait-RmtMarker($Peer, [string] $Pattern) {
        while ([DateTime]::UtcNow -lt $Deadline) {
            foreach ($Item in $Peers) {
                if ($Item.Process.HasExited -or (Get-RmtLogText $Item) -match 'RMT_SMOKE_FAIL|Fatal error|Assertion failed|Ensure condition failed') {
                    throw "Unexpected failure in $($Item.Name). See $($Item.Log)"
                }
            }
            if ((Get-RmtLogText $Peer) -match $Pattern) { return }
            Start-Sleep -Milliseconds 300
        }
        throw "Timed out waiting for $Pattern in $($Peer.Log)"
    }
    try {
        $Server = Start-RmtProcess 'server' ("/Engine/Maps/Entry -server -port=$Port -multihome=$BindAddress" + $Flag)
        $Peers += $Server
        Wait-RmtMarker $Server 'RMT_SMOKE_SERVER_READY workers=8'
        Wait-RmtMarker $Server "TsRep\.PrimaryListenReady listen_family=$Family"
        foreach ($Index in 1,2) {
            $Peers += Start-RmtProcess "client$Index" ("$ConnectURL -game" + $Flag)
        }
        Wait-RmtMarker $Server 'RMT_SMOKE_SERVER_PASS clients=2 rounds=6'
        foreach ($Client in $Peers[1..2]) { Wait-RmtMarker $Client 'RMT_SMOKE_CLIENT_PASS rounds=6' }
    } finally {
        New-Item -ItemType File -Path $StopFile -Force | Out-Null
        foreach ($Peer in $Peers) {
            if (!$Peer.Process.WaitForExit(15000)) {
                $Peer.Process.Kill()
                $Peer.Process.WaitForExit()
            }
        }
    }
    foreach ($Peer in $Peers) {
        if ($Peer.Process.ExitCode -ne 0 -or (Get-RmtLogText $Peer) -match 'RMT_SMOKE_FAIL|Fatal error|Assertion failed|Ensure condition failed') {
            throw "Unclean exit in $($Peer.Name). See $($Peer.Log)"
        }
    }
    Write-Host "$Family network passed with 8 server workers, 2 clients and 6 rounds."
}
