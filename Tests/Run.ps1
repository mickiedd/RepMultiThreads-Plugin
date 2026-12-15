[CmdletBinding()]
param(
    [string] $EngineRoot = 'D:\UE_5.8',
    [string] $ProjectDir = (Join-Path $env:TEMP ('RmtHost-' + [guid]::NewGuid().ToString('N'))),
    [ValidateSet('All', 'Build', 'Automation', 'Network')] [string] $Stage = 'All',
    [ValidateRange(1024, 55535)] [int] $Port = 18771,
    [ValidateRange(1024, 65535)] [int] $RouterPort = 18772,
    [ValidateRange(2, 60)] [int] $ClientCount = 5,
    [switch] $Uncapped,
    [switch] $StagedClients,
    [switch] $StagedServer,
    [long] $ServerCpuMask = 0,
    [long] $ClientCpuMask = 0,
    [switch] $IPv6,
    [switch] $Reconnect,
    [switch] $Shipping,
    [int] $TimeoutSeconds = 600
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\Headless.ps1"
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
    # Keep the project and plugin descriptors aligned with the engine under test.
    # Only the fresh test copy is edited.
    $Line = Get-RmtEngineLine $EngineRoot
    $PluginFile = Join-Path $Plugin 'RepMultiThreads.uplugin'
    $TestDescriptor = Get-Content -LiteralPath $PluginFile -Raw | ConvertFrom-Json
    $TestProject = Get-Content -LiteralPath $Project -Raw | ConvertFrom-Json
    $TestDescriptor.EngineVersion = "$Line.0"
    $TestProject.EngineAssociation = $Line
    # Keep the original 5.8 benchmark host. Match the 5.9 example's engine
    # defaults, including the Cascade CVars required by RendererSettings at cook.
    if ($Line -eq '5.9') {
        foreach ($Bundled in 'ACLPlugin','OnlineSubsystemNull','Cascade') {
            if ($Bundled -notin $TestProject.Plugins.Name) {
                $TestProject.Plugins += [pscustomobject]@{ Name = $Bundled; Enabled = $true }
            }
        }
    }
    $Utf8 = [Text.UTF8Encoding]::new($false)
    [IO.File]::WriteAllText($PluginFile, ($TestDescriptor | ConvertTo-Json -Depth 20), $Utf8)
    [IO.File]::WriteAllText($Project, ($TestProject | ConvertTo-Json -Depth 20), $Utf8)
    Copy-Item -LiteralPath "$PSScriptRoot\..\Source" -Destination $Plugin -Recurse
    foreach ($Directory in 'Config','Resources','Docs') {
        $From = Join-Path "$PSScriptRoot\.." $Directory
        if (Test-Path -LiteralPath $From -PathType Container) {
            Copy-Item -LiteralPath $From -Destination $Plugin -Recurse
        }
    }
    & $Build RmtHostEditor Win64 Development "-Project=$Project" "-Log=$ProjectDir\Saved\UBT-Editor.log" -WaitMutex -NoHotReloadFromIDE -NoXGE -NoUnity -MaxParallelActions=11
    if ($LASTEXITCODE) { throw "Editor build failed ($LASTEXITCODE)" }
    if ($Shipping) {
        & $Build RmtHost Win64 Shipping "-Project=$Project" "-Log=$ProjectDir\Saved\UBT-Shipping.log" -WaitMutex -NoXGE -DisableAdaptiveUnity -MaxParallelActions=11
        if ($LASTEXITCODE) { throw "Shipping build failed ($LASTEXITCODE)" }
    }
    if ($StagedServer) {
        & "$PSScriptRoot\StageServer.ps1" -ProjectDir $ProjectDir -EngineRoot $EngineRoot
    }
    if ($Stage -eq 'Build') { return }
}

if (!(Test-Path -LiteralPath $Project)) { throw "Build a fresh project first with -Stage Build" }
Assert-RmtHostEngine $Project $EngineRoot
$Evidence = Join-Path $ProjectDir ('Saved\Verification\' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
New-Item -ItemType Directory -Path $Evidence -Force | Out-Null
Write-Host "Logs $Evidence"
$StopFile = Join-Path $Evidence 'stop.flag'
$ServerStopFile = Join-Path $Evidence 'server-stop.flag'
# Multiple editor processes share this host. Avoid concurrent writes to the same AutoSDK log
# and waiting on unrelated UBT jobs after the targets have already been built.
$Common = "-Multiprocess -nullrhi -nosound -unattended -nopause -nosplash -NoCrashDialog -NoLiveCoding -NoShaderCompile -NoLogTimes -TsRepRouterPort=$RouterPort"

function Start-RmtProcess([string] $Name, [string] $Options) {
    $Log = Join-Path $Evidence "$Name.log"
    Start-RmtHeadless $Name ($Options + ' ' + $Common) $Log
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

    # EditorContext tests cannot run under -game. Give the editor its normal
    # initialization path, without the multiplayer peers' -NoShaderCompile.
    $EditorLog = Join-Path $Evidence 'validator.log'
    $ArgsText = '"' + $Project + '" -NullRHI -NoSound -NoLoadStartupPackages -unattended -NoSplash -nopause -NoCrashDialog -NoLiveCoding -NoLogTimes' +
        ' -ExecCmds="RepMultiThreads.ValidateSetup,Automation RunTests RepMultiThreads.Editor." -TestExit="Automation Test Queue Empty" -AbsLog="' + $EditorLog + '"'
    $Validator = Start-Process -FilePath $Editor -ArgumentList $ArgsText -WindowStyle Hidden -PassThru
    if (!$Validator.WaitForExit($TimeoutSeconds * 1000)) {
        $Validator.Kill()
        throw "Editor automation timed out. See $EditorLog"
    }
    $Report = Get-Content -LiteralPath $EditorLog -Raw
    $EditorPassed = [regex]::Matches($Report, 'Test Completed. Result=\{Success\}').Count
    $Found = [regex]::Match($Report, 'Found (\d+) automation tests').Groups[1].Value
    if ($Validator.ExitCode -ne 0 -or $EditorPassed -lt 3 -or $EditorPassed -ne [int]$Found -or
        $Report -notmatch 'LogRepMultiThreadsEditor: Display: RepMultiThreads setup checks passed\.' -or
        $Report -match 'Result=\{Fail|Fatal error|Assertion failed|Ensure condition failed') {
        throw "Editor setup validation failed. See $EditorLog"
    }
    Write-Host "$EditorPassed editor tests passed. Example configuration validated."
}

if ($Stage -in 'All','Network') {
    $Peers = @()
    $Failure = 'RMT_SMOKE_FAIL|Fatal error|Assertion failed|Ensure condition failed|:\s+(Error|Fatal):'
    $BindAddress = '127.0.0.1'
    $Family = 'IPv4'
    $ConnectURL = "127.0.0.1:$Port"
    $Flag = ' -RmtSmokeStopFile="' + $StopFile + '"'
    $Flag += " -RmtClientCount=$ClientCount -RmtTraceWorkers"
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
                if ($Item.Process.HasExited -or (Get-RmtLogText $Item) -match $Failure) {
                    throw "Unexpected failure in $($Item.Name). See $($Item.Log)"
                }
            }
            if ((Get-RmtLogText $Peer) -match $Pattern) { return }
            Start-Sleep -Milliseconds 300
        }
        throw "Timed out waiting for $Pattern in $($Peer.Log)"
    }
    function Wait-RmtNetworkResults {
        # One scan per peer per iteration. Rechecking all logs for each
        # completed client otherwise reads the same large files N² times.
        # This run checks delivery. Maintain the requested affinity until each
        # peer finishes, even when the OS restores its mask after connection.
        # Benchmark.ps1 separately enforces a fixed mask during measurement.
        while ([DateTime]::UtcNow -lt $Deadline) {
            $Complete = $true
            foreach ($Item in $Peers) {
                $Text = Get-RmtLogText $Item
                if ($Item.Process.HasExited -or $Text -match $Failure) {
                    throw "Unexpected failure in $($Item.Name). See $($Item.Log)"
                }
                $Expected = if ($Item.Name -eq 'server') {
                    "RMT_SMOKE_SERVER_PASS clients=$ClientCount rounds=6\b"
                } else { 'RMT_SMOKE_CLIENT_PASS rounds=6\b' }
                if ([string]$Text -notmatch $Expected) {
                    Set-RmtPeerAffinity $Item
                    $Complete = $false
                }
            }
            if ($Complete) { return }
            Start-Sleep -Milliseconds 500
        }
        throw "Timed out waiting for all clients and the dedicated server in $Evidence"
    }
    try {
        $ServerFlags = $Flag.Replace($StopFile, $ServerStopFile)
        if ($Reconnect) { $ServerFlags += ' -RmtReconnect' }
        $Server = Start-RmtProcess 'server' ("/Engine/Maps/Entry?MaxPlayers=$ClientCount -server -port=$Port -multihome=$BindAddress" + $ServerFlags)
        $Peers += $Server
        Wait-RmtMarker $Server 'RMT_SMOKE_SERVER_READY workers=8'
        Wait-RmtMarker $Server "TsRep\.PrimaryListenReady listen_family=$Family"
        Set-RmtPeerAffinity $Server
        # Leave CPU time for the dedicated server when many headless clients share the host.
        $ClientFlags = if ($ClientCount -gt 5) { ' -corelimit=4' } else { '' }
        if (!$Uncapped -and $ClientCount -gt 5) { $ClientFlags += ' -ini:Engine:[SystemSettings]:t.MaxFPS=30' }
        foreach ($Index in 1..$ClientCount) {
            if ($ClientCount -gt 5 -and $Index -gt 1) { Start-Sleep -Milliseconds 350 }
            $Options = "$ConnectURL -game" + $Flag + $ClientFlags
            if ($Reconnect -and $Index -eq 1) { $Options += " -RmtReconnectURL=$ConnectURL" }
            $Peers += Start-RmtProcess "client$Index" $Options
            if ($Reconnect -and $Index -eq 1) {
                # Leave the first slot to this process until both peers observed the handoff.
                Wait-RmtMarker $Server 'RMT_SMOKE_RECONNECT_LOGOUT\b'
                Wait-RmtMarker $Peers[1] 'RMT_SMOKE_RECONNECT_READY\b'
            }
            if ($Index -gt 8) { Set-RmtPeerAffinity $Peers[$Index - 8] }
        }
        $Clients = $Peers[1..$ClientCount]
        Wait-RmtNetworkResults
        foreach ($Peer in $Peers) { Set-RmtPeerAffinity $Peer -VerifyOnly }
    } finally {
        New-Item -ItemType File -Path $StopFile -Force | Out-Null
        $ExitBy = [DateTime]::UtcNow.AddSeconds(120)
        foreach ($Peer in ($Peers | Sort-Object { $_.Name -eq 'server' })) {
            if ($Peer.Name -eq 'server') {
                New-Item -ItemType File -Path $ServerStopFile -Force | Out-Null
                $ExitBy = [DateTime]::UtcNow.AddSeconds(90)
            }
            $Remaining = [math]::Max(0, [int]($ExitBy - [DateTime]::UtcNow).TotalMilliseconds)
            if (!$Peer.Process.WaitForExit($Remaining)) {
                Write-Warning "Shutdown timed out for $($Peer.Name)"
                $Peer.Process.Kill()
                $Peer.Process.WaitForExit()
            }
        }
    }
    foreach ($Peer in $Peers) {
        if ($Peer.Process.ExitCode -ne 0 -or (Get-RmtLogText $Peer) -match $Failure) {
            throw "Unclean exit in $($Peer.Name). See $($Peer.Log)"
        }
    }

    # Require actual payload processing on the advertised threads, not just live worker IDs.
    function Assert-RmtWorkerPath([string] $LogText, [string] $Path, [string] $Worker, [string] $Id) {
        $Trace = [regex]::Match($LogText, "RMT_TRACE_WORKER path=$Path type=$Worker id=$Id player=([1-9]\d*)\b")
        if (!$Trace.Success) { throw "Missing $Path on $Worker thread $Id. See $Evidence" }
        return $Trace.Groups[1].Value
    }

    # Keep the 64-bit wire IDs as strings. Login order need not match process launch order.
    $WireBySlot = @{}
    $PlayerBySlot = @{}
    foreach ($Client in $Clients) {
        $ClientLog = Get-RmtLogText $Client
        $Pass = [regex]::Matches($ClientLog, 'RMT_SMOKE_CLIENT_PASS\b[^\r\n]*')
        if ($Pass.Count -ne 1 -or $Pass[0].Value -notmatch '^RMT_SMOKE_CLIENT_PASS rounds=6 wire=([1-9]\d*) worker=([1-9]\d*) owner=([1-9]\d*) actors=(\d+)\b') {
            throw "Expected one complete client result in $($Client.Log)"
        }
        $Wire, $Receiver, $Slot, $Actors = $Matches[1], $Matches[2], [int]$Matches[3], [int]$Matches[4]
        if ($Actors -ne $ClientCount -or $Slot -gt $ClientCount -or $WireBySlot.ContainsKey($Slot) -or $WireBySlot.ContainsValue($Wire)) {
            throw "Invalid or duplicate owner=$Slot wire=$Wire in $($Client.Log)"
        }
        $Rounds = [regex]::Matches($ClientLog, "RMT_SMOKE_RECEIVED round=([1-6]) owner=$Slot actors=$ClientCount\b")
        if ($Rounds.Count -ne 6) { throw "Expected six full snapshots in $($Client.Log)" }
        foreach ($Round in 1..6) {
            if ([int]$Rounds[$Round-1].Groups[1].Value -ne $Round) {
                throw "Missing or out-of-order round $Round in $($Client.Log)"
            }
        }
        # Each update after the initial snapshot includes one multicast, one pulse,
        # and either an owner-only or a skip-owner RPC on every actor.
        $RpcCount = [regex]::Matches($ClientLog, 'RMT_SMOKE_RPC kind=(multicast|owner|observer|pulse) slot=\d+ round=[2-6]\b').Count
        if ($RpcCount -ne 5 * 3 * $ClientCount) { throw "Unexpected RPC count $RpcCount in $($Client.Log)" }
        foreach ($Key in 'GlobalRound','PersonalRound') {
            if ([regex]::Matches($ClientLog, "RMT_SMOKE_VARIABLE key=$Key slot=$Slot round=[2-6]\b").Count -ne 5) {
                throw "Missing or duplicate $Key updates in $($Client.Log)"
            }
        }
        $PropertyPlayer = Assert-RmtWorkerPath $ClientLog 'PropertyReceived' 'ERepFun_Main' $Receiver
        $RpcPlayer = Assert-RmtWorkerPath $ClientLog 'RpcReceived' 'ERepFun_Main' $Receiver
        if ($PropertyPlayer -ne $RpcPlayer -or $PlayerBySlot.ContainsValue($RpcPlayer)) {
            throw "Inconsistent or duplicate player ID in $($Client.Log)"
        }
        $PlayerBySlot[$Slot] = $PropertyPlayer
        $WireBySlot[$Slot] = $Wire
    }

    $ServerLog = Get-RmtLogText $Server
    if ($Reconnect) {
        $FirstLog = Get-RmtLogText $Clients[0]
        $Login = [regex]::Matches($ServerLog, 'RMT_SMOKE_RECONNECT_WARMUP player=([1-9]\d*)\b')
        $Logout = [regex]::Matches($ServerLog, 'RMT_SMOKE_RECONNECT_LOGOUT player=([1-9]\d*)\b')
        $Old = [regex]::Matches($FirstLog, 'RMT_SMOKE_RECONNECT_TRAVEL player=([1-9]\d*) wire=([1-9]\d*)\b')
        $New = [regex]::Matches($FirstLog, 'RMT_SMOKE_RECONNECT_READY player=([1-9]\d*) wire=([1-9]\d*)\b')
        if ($Login.Count -ne 1 -or $Logout.Count -ne 1 -or $Old.Count -ne 1 -or $New.Count -ne 1 -or
            $Login[0].Index -ge $Logout[0].Index -or $Old[0].Index -ge $New[0].Index -or
            $Login[0].Groups[1].Value -ne $Old[0].Groups[1].Value -or $Logout[0].Groups[1].Value -ne $Old[0].Groups[1].Value -or
            $PlayerBySlot.ContainsValue($Old[0].Groups[1].Value) -or $WireBySlot.ContainsValue($Old[0].Groups[2].Value) -or
            $PlayerBySlot[1] -ne $New[0].Groups[1].Value -or $WireBySlot[1] -ne $New[0].Groups[2].Value) {
            throw "Expected one retired warmup and a fresh session completing all rounds in slot 1. See $Evidence"
        }
    }
    $Workers = @{}
    foreach ($Worker in [regex]::Matches($ServerLog, 'RMT_SMOKE_WORKER type=(\w+) id=(\d+) game=(\d+)')) {
        $Workers[$Worker.Groups[1].Value] = $Worker.Groups[2].Value
    }
    $Tiers = 'Tier1','Tier2','Tier3','TierMax'
    if ($Reconnect -and $ClientCount -lt 4) {
        # The warmup can advance the tier allocator before the live clients join.
        $Tiers = @($Tiers | Where-Object { $ServerLog -match "RMT_TRACE_WORKER path=PropertyQueued type=ERepFun_ObjPlayer_$_\b" })
        if ($Tiers.Count -ne $ClientCount) { throw "Unexpected live tier count after reconnect. See $Evidence" }
    }
    $TierPlayers = [Collections.Generic.HashSet[string]]::new()
    foreach ($Tier in $Tiers[0..([math]::Min(4,$ClientCount)-1)]) {
        $Type = "ERepFun_ObjPlayer_$Tier"
        $Player = Assert-RmtWorkerPath $ServerLog 'PropertyQueued' $Type $Workers[$Type]
        if (!$PlayerBySlot.ContainsValue($Player) -or !$TierPlayers.Add($Player)) {
            throw "Unexpected property route for player $Player on $Type"
        }
    }
    foreach ($Path in 'PropertySent','RpcSent','RpcReceived','RpcQueued') {
        $Type = if ($Path -eq 'RpcQueued') { 'ERepFun_RPCs' } else { 'ERepFun_Main' }
        $Player = Assert-RmtWorkerPath $ServerLog $Path $Type $Workers[$Type]
        if (!$PlayerBySlot.ContainsValue($Player)) { throw "Unknown player $Player on $Type for $Path" }
    }
    $Player = Assert-RmtWorkerPath $ServerLog 'VariablesQueued' 'ERepFun_Variables' $Workers['ERepFun_Variables']
    if (!$PlayerBySlot.ContainsValue($Player)) { throw "Unknown player $Player receiving variables" }
    if ($ServerLog -notmatch "RMT_TRACE_WORKER path=RpcProfiled type=ERepFun_Profile id=$($Workers['ERepFun_Profile']) player=0\b") {
        throw "The profile worker did not count outgoing RPCs. See $($Server.Log)"
    }

    $Reports = [regex]::Matches($ServerLog, 'RMT_SMOKE_REPORT\b[^\r\n]*')
    if ($Reports.Count -ne 6 * $ClientCount) { throw "Unexpected report count $($Reports.Count) in $($Server.Log)" }
    $Seen = [Collections.Generic.HashSet[string]]::new()
    foreach ($Report in $Reports) {
        if ($Report.Value -notmatch '^RMT_SMOKE_REPORT player=([1-9]\d*) wire=([1-9]\d*) round=([1-6]) owner=([1-9]\d*)\b') {
            throw "Malformed report in $($Server.Log) - $($Report.Value)"
        }
        $Player, $Wire, $Round, $Slot = $Matches[1], $Matches[2], $Matches[3], [int]$Matches[4]
        if ($PlayerBySlot[$Slot] -ne $Player -or $WireBySlot[$Slot] -ne $Wire -or !$Seen.Add("$Slot/$Round")) {
            throw "Inconsistent or duplicate report in $($Server.Log) - $($Report.Value)"
        }
    }
    if ($Reconnect) { Write-Host 'Client 1 reconnected in the same process with a new player and wire session.' }
    Write-Host "$Family network passed with 8 server workers, $ClientCount clients and 6 rounds."
}
