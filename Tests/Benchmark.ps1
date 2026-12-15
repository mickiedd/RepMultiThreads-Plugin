[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $ProjectDir,
    [string] $EngineRoot = 'D:\UE_5.8',
    [string[]] $Modes = @('Native', 'Workers', 'WorkersTick'),
    [ValidateRange(2, 60)] [int] $ClientCount = 5,
    [switch] $Uncapped,
    [switch] $StagedClients,
    [switch] $StagedServer,
    [long] $ServerCpuMask = 0,
    [long] $ClientCpuMask = 0,
    [ValidateRange(1, 1000)] [int] $Pairs = 2,
    [ValidateRange(1, 3600)] [int] $Seconds = 10,
    [string[]] $Loads = '20,100',
    [ValidateRange(1, 1000)] [int] $Hz = 10,
    [ValidateRange(1, 1000)] [int] $Repeats = 1,
    [int] $Seed = 1,
    [switch] $DisableFrequencyLimit,
    [switch] $DisableCompression,
    [ValidateRange(1,4095)] [int] $SetupBatch = 8,
    [ValidateRange(1024, 55535)] [int] $Port = 18771,
    [ValidateRange(1024, 65535)] [int] $RouterPort = 18772,
    [ValidateRange(1, 86400)] [int] $TimeoutSeconds = 600,
    [switch] $LossBurst,
    [ValidateRange(0, 250)] [int] $LagMs = 0
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\Headless.ps1"
# Either optional flag selects a separate recovery exercise. With no flags
# the original benchmark defaults, driver order and output location apply.
$Recovery = $LossBurst.IsPresent -or $LagMs -gt 0
if ($Recovery) {
    if (!$PSBoundParameters.ContainsKey('Modes')) { $Modes = @('WorkersTick') }
    if (!$PSBoundParameters.ContainsKey('Pairs')) { $Pairs = 1 }
    if (!$PSBoundParameters.ContainsKey('Seconds')) { $Seconds = 6 }
    if (!$PSBoundParameters.ContainsKey('Loads')) { $Loads = @('20') }
    if ($LossBurst -and ($Hz -lt 10 -or $Seconds -lt 3)) {
        throw 'A 225 ms loss burst needs at least 10 Hz and three seconds of measured traffic.'
    }
}
$ProjectDir = [IO.Path]::GetFullPath($ProjectDir)
$Project = (Resolve-Path -LiteralPath (Join-Path $ProjectDir 'RmtHost.uproject')).Path
Assert-RmtHostEngine $Project $EngineRoot
$Editor = (Resolve-Path -LiteralPath (Join-Path $EngineRoot 'Engine\Binaries\Win64\UnrealEditor.exe')).Path
$LoadList = ($Loads -join ',') -replace '\s+', ''
if ($LoadList -notmatch '^\d+(,\d+)*$') { throw 'Use a comma-separated list of integer loads.' }
if ($Hz -gt 30 -or ($Seconds + 2)*$Hz -gt 4095 -or $LoadList.Split(',').Count*$Repeats -gt 127) {
    throw 'Use up to 30 Hz, 4095 updates including two seconds of warmup, and 127 phases.'
}
foreach ($Scale in $LoadList.Split(',')) {
    if ([int]$Scale -lt 1 -or [int]$Scale -gt 4095) { throw "Use 1 to 4095 active actors per stage." }
}
if ($RouterPort -in $Port, ($Port + 10000)) { throw 'Router, primary and secondary ports must differ.' }
$Drivers = @{
    Native = '/Script/OnlineSubsystemUtils.IpNetDriver'
    Workers = '/Script/RepMultiThreads.GameNetDriver'
    WorkersTick = '/Script/RepMultiThreads.GameNetDriver'
}
$Order = @()
foreach ($Requested in ($Modes -join ',').Split(',')) {
    $Mode = $Drivers.Keys | Where-Object { $_ -eq $Requested.Trim() }
    if (!$Mode -or $Order -contains $Mode) { throw "Invalid or repeated mode '$Requested'. Use Native,Workers,WorkersTick." }
    $Order += $Mode
}

if ($Recovery -and $Order -contains 'Native') { throw 'Secondary transport recovery requires Workers or WorkersTick.' }
$Group = if ($Recovery) { 'Recovery' } else { 'Benchmarks' }
$Root = Join-Path (Split-Path -Parent $Project) ("Saved\$Group\" + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
New-Item -ItemType Directory -Path $Root | Out-Null
Write-Host "Benchmark results $Root"
$System = Get-CimInstance -ClassName Win32_OperatingSystem
$Processors = Get-CimInstance -ClassName Win32_Processor
$RunSettings = [ordered]@{
    StartedUtc = [datetime]::UtcNow.ToString('o')
    OS = "$($System.Caption) $($System.Version)"
    CPU = @($Processors | Select-Object Name, NumberOfCores, NumberOfLogicalProcessors, MaxClockSpeed)
    TotalMemoryMiB = [math]::Round($System.TotalVisibleMemorySize / 1024)
    FreeMemoryMiB = [math]::Round($System.FreePhysicalMemory / 1024)
    Engine = $EngineRoot
    Modes = $Order
    Pairs = $Pairs
    Clients = $ClientCount
    ClientFPS = $true
    Uncapped = $Uncapped.IsPresent
    StagedClients = $StagedClients.IsPresent
    StagedServer = $StagedServer.IsPresent
    ServerCpuMask = $ServerCpuMask
    ClientCpuMask = $ClientCpuMask
    WorkerNativeHz = 1
    Seconds = $Seconds
    Loads = $LoadList
    Hz = $Hz
    Repeats = $Repeats
    Seed = $Seed
    SetupBatch = $SetupBatch
    DisableFrequencyLimit = $DisableFrequencyLimit.IsPresent
    DisableCompression = $DisableCompression.IsPresent
}
if ($Recovery) {
    $RunSettings['LossBurst'] = $LossBurst.IsPresent
    $RunSettings['LagMs'] = $LagMs
}
$RunSettings | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $Root 'system.json') -Encoding UTF8

# The engine requires the section name on each individual config override.
$Common = @(
    '-Multiprocess -nullrhi -nosound -unattended -nopause -nosplash -NoCrashDialog -NoLiveCoding -NoShaderCompile -NoLogTimes'
    "-TsRepRouterPort=$RouterPort -RmtBenchmark -RmtClientCount=$ClientCount -RmtBenchSeed=$Seed -RmtSetupBatch=$SetupBatch"
    "-RmtBenchSeconds=$Seconds -RmtBenchLoads=$LoadList -RmtBenchHz=$Hz -RmtBenchRepeats=$Repeats"
    if ($LossBurst) { '-RmtLossBurst' }
    if ($LagMs) { "-RmtLagMs=$LagMs" }
    '-ini:Engine:[SystemSettings]:tsrep.IsTsRepThreadStatEnabled=0'
    if (!$Uncapped) { '-ini:Engine:[/Script/OnlineSubsystemUtils.IpNetDriver]:NetServerMaxTickRate=30' }
    '-ini:Engine:[/Script/OnlineSubsystemUtils.IpNetDriver]:MaxClientRate=2000000'
    '-ini:Engine:[/Script/OnlineSubsystemUtils.IpNetDriver]:MaxInternetClientRate=2000000'
    '-ini:Engine:[/Script/Engine.Player]:ConfiguredInternetSpeed=2000000'
    '-ini:Engine:[/Script/Engine.Player]:ConfiguredLanSpeed=2000000'
) -join ' '

function Start-RmtBenchPeer([string] $Name, [string] $Options) {
    $Log = Join-Path $RunDir "$Name.log"
    $Arguments = '{0} {1} -RmtMode={2} -NetDriverOverrides={3} -RmtBenchDir="{4}"' -f
        $Options, $Common, $Mode, $Drivers[$Mode], $RunDir
    if ($Mode -eq 'WorkersTick') { $Arguments += ' -ini:Engine:[SystemSettings]:tsrep.MaxTsPendingTickRate=0' }
    if ($DisableFrequencyLimit -and $Mode -ne 'Native') {
        $Arguments += ' -ini:Engine:[SystemSettings]:tsrep.IsReplicationFrequencyLimitationEnabled=0'
    }
    if ($DisableCompression -and $Mode -ne 'Native') {
        $Arguments += ' -ini:Engine:[SystemSettings]:tsrep.PacketCompression=0'
    }
    Start-RmtHeadless $Name $Arguments $Log
}

# Sparse snapshots estimate competing load as a percentage of total machine CPU.
# Processes that start and end between snapshots and protected processes are omitted.
function Save-RmtBackgroundActivity {
    $Now = $Clock.Elapsed.TotalSeconds
    $Interval = $Now - $Activity.Time
    $Ids = @($Peers.Process.Id)
    $Current = @{}
    $Busy = @{}
    $Total = 0.0
    foreach ($Task in [Diagnostics.Process]::GetProcesses()) {
        try {
            if (!$Task.Id -or $Task.Id -in $Ids) { continue }
            $CpuTime = $Task.TotalProcessorTime.TotalSeconds
            $Current[$Task.Id] = $CpuTime
            if (!$Activity.Previous) { continue }
            $Delta = $CpuTime - [double]$Activity.Previous[$Task.Id]
            if ($Delta -gt 0) {
                $Busy[$Task.ProcessName] += $Delta
                $Total += $Delta
            }
        } catch [ComponentModel.Win32Exception] {
            # Some system processes deny access to CPU counters.
        } catch [InvalidOperationException] {
            # The process exited during the snapshot.
        } finally {
            $Task.Dispose()
        }
    }
    if ($Activity.Previous -and $Interval -gt 0) {
        $Scale = 100.0 / ([Environment]::ProcessorCount * $Interval)
        $Top = $Busy.GetEnumerator() | Sort-Object Value -Descending | Select-Object -First 5 |
            ForEach-Object { '{0} {1:F2}%' -f $_.Key, ($_.Value * $Scale) }
        [pscustomobject]@{
            Utc = [datetime]::UtcNow.ToString('o')
            IntervalSeconds = [math]::Round($Interval, 2)
            OtherCpuPercent = [math]::Round($Total * $Scale, 2)
            TopProcesses = $Top -join ', '
        } | Export-Csv -LiteralPath (Join-Path $RunDir 'activity.csv') -Append -Encoding UTF8
    }
    $Activity.Time = $Now
    $Activity.Previous = $Current
}

function Wait-RmtBenchSignal([string] $Name) {
    $Signal = Join-Path $RunDir "$Name.flag"
    while ($Clock.Elapsed.TotalSeconds -lt $TimeoutSeconds) {
        if ([IO.File]::Exists($FailFlag)) { throw "Benchmark failure in $RunDir" }
        foreach ($Peer in $Peers) {
            if ($Peer.Process.HasExited) { throw "Unexpected exit $($Peer.Process.ExitCode). See $($Peer.Log)" }
            if ($ClientCpuMask -and $Peer.Name -ne 'server' -and !$Connected.ContainsKey($Peer.Name)) {
                $LogText = if (Test-Path -LiteralPath $Peer.Log) { Get-Content -LiteralPath $Peer.Log -Raw } else { '' }
                $Started = [string]$LogText -match 'RMT_BENCH_CONFIG\b'
                Set-RmtPeerAffinity $Peer -VerifyOnly:$Started
                if ($Started -or $LogText -match 'Welcomed by server') { $Connected[$Peer.Name] = $true }
            }
        }
        if ([IO.File]::Exists($Signal)) { return }
        if ($Clock.Elapsed.TotalSeconds - $Activity.Time -ge 10) { Save-RmtBackgroundActivity }
        Start-Sleep -Milliseconds 500
    }
    throw "Timed out waiting for $Signal"
}

function Assert-RmtRecovery([string] $Directory) {
    $ServerLog = [IO.File]::ReadAllText((Join-Path $Directory 'server.log'))
    if ($ServerLog -match '\[MissingPacketStats\][^\r\n]* Resets:[1-9]\d*\b') {
        throw "A connection reset during the recovery exercise in $Directory"
    }
    if ($LagMs -and $ServerLog -notmatch "RMT_RECOVERY_LAG requested_ms=$LagMs\b") {
        throw "Missing lag command evidence in $Directory"
    }
    $Rows = @(Import-Csv -LiteralPath (Join-Path $Directory 'server.csv'))
    if ($Rows.Count -ne $LoadList.Split(',').Count * $Repeats) { throw "Missing recovery phases in $Directory" }
    $ClientLogs = foreach ($Index in 1..$ClientCount) {
        [IO.File]::ReadAllText((Join-Path $Directory "client$Index.log"))
    }
    $Results = foreach ($Row in $Rows) {
        $Phase = [int]$Row.phase
        $Expected = [int]$Row.events
        if ($Expected -lt 1 -or [long]$Row.echoes -ne [long]$Expected * $ClientCount) {
            throw "Missing reliable echoes in $Directory phase $Phase"
        }
        $Recovered = 0
        if ($LossBurst) {
            # Require actual gap recovery for every player within this phase.
            # Disconnect summaries from later phases cannot satisfy this check.
            $Section = [regex]::Match($ServerLog, "(?s)RMT_BENCH_SETUP phase=$Phase\b.*?RMT_BENCH_STAGE_PASS phase=$Phase\b")
            $Resent = [regex]::Matches($Section.Value, '\[MissingPacketStats\] Player\[(\d+),[^\r\n]*? MissingEvents:[1-9]\d* ResentPackets:[1-9]\d* Resets:0\b')
            $Recovered = @($Resent | ForEach-Object { $_.Groups[1].Value } | Sort-Object -Unique).Count
            if ($Recovered -ne $ClientCount) {
                throw "Observed server retransmissions for $Recovered of $ClientCount players in $Directory phase $Phase"
            }
        }
        $Minimum = [double]::PositiveInfinity
        foreach ($Log in $ClientLogs) {
            if ($LossBurst -and $Log -notmatch "(?s)RMT_RECOVERY_LOSS_BEGIN phase=$Phase\b.*?RMT_RECOVERY_LOSS_END phase=$Phase\b") {
                throw "Missing loss pulse evidence in $Directory phase $Phase"
            }
            $Delivered = [regex]::Match($Log, "RMT_RECOVERY_DELIVERED phase=$Phase events=$Expected minimum_rpc_ms=([\d.]+)")
            if (!$Delivered.Success) { throw "Missing client delivery evidence in $Directory phase $Phase" }
            $Minimum = [math]::Min($Minimum, [double]$Delivered.Groups[1].Value)
        }
        if ($Minimum + 0.01 -lt $LagMs) { throw "Observed RPC latency below $LagMs ms in $Directory phase $Phase" }
        [pscustomobject]@{
            Phase = $Phase
            Clients = $ClientCount
            LossBurst = $LossBurst.IsPresent
            ClientsWithResends = $Recovered
            LagMs = $LagMs
            MinimumRpcMs = $Minimum
            Echoes = [long]$Row.echoes
        }
    }
    $Evidence = Join-Path $Directory 'recovery.csv'
    $CsvOptions = @{ LiteralPath = $Evidence; Encoding = 'UTF8' }
    if ($PSVersionTable.PSVersion.Major -lt 6) { $CsvOptions.NoTypeInformation = $true }
    $Results | Export-Csv @CsvOptions
    Write-Host "Verified recovery evidence in $Evidence"
}

function Invoke-RmtBenchmark([string] $Mode, [int] $Pair) {
    $RunDir = Join-Path $Root "$Mode-$Pair"
    New-Item -ItemType Directory -Path $RunDir | Out-Null
    Write-Host "Pair $Pair of $Pairs running $Mode"
    $FailFlag = Join-Path $RunDir 'fail.flag'
    $Peers = @()
    $Activity = @{ Time = 0.0; Previous = $null }
    $Clock = [Diagnostics.Stopwatch]::StartNew()
    $Connected = @{}
    Save-RmtBackgroundActivity
    try {
        $Peers += Start-RmtBenchPeer 'server' "/Engine/Maps/Entry?game=/Script/RmtHost.RmtBenchGameMode?MaxPlayers=$ClientCount -server -port=$Port -multihome=127.0.0.1"
        Wait-RmtBenchSignal 'ready'
        Set-RmtPeerAffinity $Peers[0]
        $ClientFlags = if ($ClientCount -gt 5) { ' -corelimit=4' } else { '' }
        foreach ($Index in 1..$ClientCount) {
            if ($ClientCount -gt 5 -and $Index -gt 1) { Start-Sleep -Milliseconds 350 }
            $Peers += Start-RmtBenchPeer "client$Index" "127.0.0.1:$Port -game -RmtClientIndex=$Index$ClientFlags"
            if ($Index -gt 8) { Set-RmtPeerAffinity $Peers[$Index - 8] }
        }
        Wait-RmtBenchSignal 'pass'
        foreach ($Peer in $Peers) { Set-RmtPeerAffinity $Peer -VerifyOnly }
        Save-RmtBackgroundActivity
    } finally {
        try {
            [IO.File]::WriteAllText((Join-Path $RunDir 'stop.flag'), '')
        } finally {
            $Deadline = $Clock.ElapsedMilliseconds + 120000
            foreach ($Peer in ($Peers | Sort-Object { $_.Name -eq 'server' })) {
                if ($Peer.Name -eq 'server') {
                    [IO.File]::WriteAllText((Join-Path $RunDir 'server-stop.flag'), '')
                    $Deadline = $Clock.ElapsedMilliseconds + 90000
                }
                $Remaining = [math]::Max(0L, $Deadline - $Clock.ElapsedMilliseconds)
                if (!$Peer.Process.WaitForExit([int]$Remaining)) {
                    Write-Warning "Forcing exit of $($Peer.Name) after shutdown timeout"
                    $Peer.Process.Kill()
                    $Peer.Process.WaitForExit()
                }
            }
        }
    }
    if ([IO.File]::Exists($FailFlag)) { throw "Benchmark failure in $RunDir" }
    foreach ($Peer in $Peers) {
        $Failure = 'RMT_BENCH_FAIL|Fatal error|Assertion failed|Ensure condition failed|:\s+(Error|Fatal):'
        if ($Peer.Process.ExitCode -ne 0 -or (Select-String -LiteralPath $Peer.Log -Pattern $Failure -Quiet)) {
            throw "Unclean exit or engine error. See $($Peer.Log)"
        }
        $Csv = Join-Path $RunDir "$($Peer.Name).csv"
        if (![IO.File]::Exists($Csv) -or (Get-Item -LiteralPath $Csv).Length -eq 0) { throw "Missing or empty $Csv" }
    }
    if ($Recovery) { Assert-RmtRecovery $RunDir }
    Write-Host "Completed $Mode pair $Pair in $([math]::Round($Clock.Elapsed.TotalSeconds, 1)) seconds"
}

# Reverse the order on alternate pairs to balance startup and cache effects.
for ($Pair = 1; $Pair -le $Pairs; ++$Pair) {
    foreach ($Mode in $Order) {
        try { Invoke-RmtBenchmark $Mode $Pair }
        catch {
            # The server can write pass.flag before post-shutdown log checks fail.
            $FailurePath = Join-Path $Root "$Mode-$Pair\fail.flag"
            if (![IO.File]::Exists($FailurePath)) { [IO.File]::WriteAllText($FailurePath, $_.Exception.Message) }
            throw
        }
    }
    [array]::Reverse($Order)
}
