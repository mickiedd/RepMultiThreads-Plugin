function Get-RmtEngineLine([string] $EngineRoot) {
    $Version = Get-Content -LiteralPath (Join-Path $EngineRoot 'Engine\Build\Build.version') -Raw | ConvertFrom-Json
    return "$($Version.MajorVersion).$($Version.MinorVersion)"
}

function Assert-RmtHostEngine([string] $Project, [string] $EngineRoot) {
    $HostProject = Get-Content -LiteralPath $Project -Raw | ConvertFrom-Json
    # Source builds may use a GUID, a named association or no association.
    # Only a numeric version can be compared to the selected engine line.
    if (!$HostProject.PSObject.Properties['EngineAssociation'] -or
        $HostProject.EngineAssociation -notmatch '^(\d+\.\d+)(?:\.\d+)?$') { return }
    $Expected = $Matches[1]
    $Actual = Get-RmtEngineLine $EngineRoot
    if ($Expected -ne $Actual) {
        throw "RmtHost targets UE $Expected, but -EngineRoot '$EngineRoot' selects UE $Actual. Pass the matching -EngineRoot or run Tests\Run.ps1 -Stage Build in a fresh project directory."
    }
}

# UE can restore the system mask during process startup. Recheck during
# connection setup, before the timed window, and verify after measurement.
function Set-RmtPeerAffinity {
    param($Peer, [switch]$VerifyOnly)
    $Mask = if ($Peer.Name -like 'client*') { $ClientCpuMask } else { $ServerCpuMask }
    if (!$Mask -or $Peer.Name -eq 'automation') { return }
    $Peer.Process.Refresh()
    if ($Peer.Process.HasExited) { throw "Unexpected exit of $($Peer.Name). See $($Peer.Log)" }
    if ($Peer.Process.ProcessorAffinity.ToInt64() -ne $Mask) {
        if ($VerifyOnly) { throw "CPU mask changed on $($Peer.Name) from $Mask to $($Peer.Process.ProcessorAffinity.ToInt64())" }
        $Peer.Process.ProcessorAffinity = [IntPtr]$Mask
    }
}

# A Game target cannot enter dedicated server mode. Check UBT's own
# receipt and the staged binary before launching a packaged server.
function Get-RmtStagedServer {
    param([Parameter(Mandatory)] [string] $ProjectDir)
    $ReceiptPath = Join-Path $ProjectDir 'Binaries\Win64\RmtHostServer.target'
    $Binary = Join-Path $ProjectDir 'Binaries\Win64\RmtHostServer.exe'
    $Staged = Join-Path $ProjectDir 'Saved\StagedBuilds\WindowsServer\RmtHost\Binaries\Win64\RmtHostServer.exe'
    foreach ($Path in $ReceiptPath, $Binary, $Staged) {
        if (!(Test-Path -LiteralPath $Path -PathType Leaf)) {
            throw "Missing dedicated server artifact $Path. Run StageServer.ps1 first."
        }
    }
    $Receipt = Get-Content -LiteralPath $ReceiptPath -Raw | ConvertFrom-Json
    if ($Receipt.TargetType -ne 'Server' -or $Receipt.TargetName -ne 'RmtHostServer' -or
        $Receipt.Platform -ne 'Win64' -or $Receipt.Configuration -ne 'Development' -or
        [IO.Path]::GetFileName($Receipt.Launch) -ne 'RmtHostServer.exe') {
        throw "Expected a Win64 Development Server receipt for RmtHostServer in $ReceiptPath."
    }
    if ((Get-FileHash -LiteralPath $Binary -Algorithm SHA256).Hash -ne (Get-FileHash -LiteralPath $Staged -Algorithm SHA256).Hash) {
        throw "The staged executable differs from the built dedicated server. Run StageServer.ps1 again."
    }
    return $Staged
}

# Automation always uses UnrealEditor. Server and client staging are independent.
function Start-RmtHeadless {
    param([string] $Name, [string] $Options, [string] $Log)
    $IsClient = $Name -like 'client*'
    $Exe = $Editor
    $Prefix = '"' + $Project + '" '
    if ($Name -eq 'server' -and $StagedServer) {
        $Exe = Get-RmtStagedServer -ProjectDir $ProjectDir
        $Prefix = ''
    } elseif ($IsClient -and $StagedClients) {
        $Exe = Join-Path $ProjectDir 'Saved\StagedBuilds\Windows\RmtHost\Binaries\Win64\RmtHost.exe'
        $Prefix = ''
        if (!(Test-Path -LiteralPath $Exe)) { throw "Missing Development client $Exe. Run StageClients.ps1 first." }
    }
    $ArgsText = $Prefix + $Options + ' -abslog="' + $Log + '"'
    $Mask = if ($IsClient) { $ClientCpuMask } else { $ServerCpuMask }
    if ($Mask -and $Name -ne 'automation') { $ArgsText += " -RmtCpuMask=$Mask" }
    if ($Uncapped -and $Name -ne 'automation') {
        $ArgsText += ' -RmtUncapped -NoVSync -ini:Engine:[SystemSettings]:t.MaxFPS=0'
        $ArgsText += ' -ini:Engine:[/Script/OnlineSubsystemUtils.IpNetDriver]:NetServerMaxTickRate=0'
        $ArgsText += ' -ini:Engine:[/Script/RepMultiThreads.GameNetDriver]:NetServerMaxTickRate=0'
    }
    $PeerProcess = Start-Process -FilePath $Exe -ArgumentList $ArgsText -WindowStyle Hidden -PassThru
    try {
        if ($Name -ne 'automation') {
            if ($Mask) { $PeerProcess.ProcessorAffinity = [IntPtr]$Mask }
            if ($IsClient -and $Uncapped) { $PeerProcess.PriorityClass = 'BelowNormal' }
        }
    } catch {
        if (!$PeerProcess.HasExited) { $PeerProcess.Kill() }
        throw
    }
    return [pscustomobject]@{ Name = $Name; Process = $PeerProcess; Log = $Log }
}
