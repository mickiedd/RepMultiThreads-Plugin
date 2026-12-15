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

# Use an editor dedicated server with a staged Development game for each
# client. A Game target cannot itself enter dedicated server mode.
function Start-RmtHeadless {
    param([string] $Name, [string] $Options, [string] $Log)
    $IsClient = $Name -like 'client*'
    $Exe = $Editor
    $Prefix = '"' + $Project + '" '
    if ($IsClient -and $StagedClients) {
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
