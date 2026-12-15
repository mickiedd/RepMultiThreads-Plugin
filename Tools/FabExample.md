# RepMultiThreads example for Unreal Engine @UE@

@STATUS@

Install RepMultiThreads for the selected engine through Fab. This C++ project
enables the installed plugin and contains no copy of its source or binaries.
Use Windows and the Unreal C++ build tools. Extract the whole RmtHost folder.

## Build and validate

Open PowerShell in the extracted folder and adjust the engine path as needed.

~~~powershell
$UE = 'D:\UE_@UE@\Engine'
$Project = (Resolve-Path .\RmtHost.uproject).Path
$Editor = Join-Path $UE 'Binaries\Win64\UnrealEditor.exe'
& "$UE\Build\BatchFiles\Build.bat" RmtHostEditor Win64 Development "-Project=$Project" -WaitMutex
if ($LASTEXITCODE) { throw "Build failed ($LASTEXITCODE)" }
~~~

Open RmtHost.uproject and select **Tools > Validate RepMultiThreads Setup**
or run **RepMultiThreads.ValidateSetup** in the Output Log. Check the results
and close the editor before running the network test.

## Run two local clients

Use the same PowerShell session. The test runs one dedicated server and
two clients as separate headless processes. It uses UDP ports 18771, 28771
and 18772 on the local machine. Client 1 reconnects before client 2 joins.
Run the entire block. It stops only the processes it starts.

~~~powershell
$Run = Join-Path $env:TEMP ('RmtHost-' + [guid]::NewGuid().ToString('N'))
$null = New-Item -ItemType Directory -Path $Run -ErrorAction Stop
Write-Host "Test logs in $Run"
$Flags = '-Multiprocess -nullrhi -nosound -unattended -NoLiveCoding -NoShaderCompile -FORCELOGFLUSH -RmtClientCount=2 -RmtTraceWorkers -TsRepRouterPort=18772'
$Peers = [ordered]@{}
$Deadline = [DateTime]::UtcNow.AddMinutes(5)
function Start-RmtExamplePeer($Name, $Options, $Stop) {
    $ArgsLine = '"{0}" {1} {2} -RmtSmokeStopFile="{3}\{4}.stop" -abslog="{3}\{5}.log"' -f $Project, $Options, $Flags, $Run, $Stop, $Name
    $Peers[$Name] = Start-Process -FilePath $Editor -ArgumentList $ArgsLine -WindowStyle Hidden -PassThru -ErrorAction Stop
}
function Wait-RmtExampleMarker($Name, $Marker) {
    while ([DateTime]::UtcNow -lt $Deadline) {
        $Ready = $false
        foreach ($Key in $Peers.Keys) {
            $Log = "$Run\$Key.log"
            # A new peer may still be creating its log. Allow Unreal to keep writing.
            $Text = ''
            if (Test-Path -LiteralPath $Log) {
                try { $Text = [string](Get-Content -LiteralPath $Log -Raw -ErrorAction Stop) }
                catch [IO.IOException] { $Text = '' }
            }
            if ($Peers[$Key].HasExited -or $Text -match 'RMT_SMOKE_FAIL|Fatal error|Assertion failed|Ensure condition failed') {
                throw "Peer failed. See $Log"
            }
            if ($Name -eq $Key -and $Text.Contains($Marker)) { $Ready = $true }
        }
        if ($Ready) { return }
        Start-Sleep -Milliseconds 500
    }
    throw "Timeout waiting for $Name in $Run"
}
try {
    Start-RmtExamplePeer server '/Engine/Maps/Entry?MaxPlayers=2 -server -port=18771 -multihome=127.0.0.1 -RmtReconnect' server
    Wait-RmtExampleMarker server 'RMT_SMOKE_SERVER_READY workers=8'
    Wait-RmtExampleMarker server 'TsRep.PrimaryListenReady listen_family=IPv4'
    Start-RmtExamplePeer client1 '127.0.0.1:18771 -game -RmtReconnectURL=127.0.0.1:18771' clients
    Wait-RmtExampleMarker server 'RMT_SMOKE_RECONNECT_LOGOUT'
    Wait-RmtExampleMarker client1 'RMT_SMOKE_RECONNECT_READY'
    Start-RmtExamplePeer client2 '127.0.0.1:18771 -game' clients
    Wait-RmtExampleMarker server 'RMT_SMOKE_SERVER_PASS clients=2 rounds=6'
    Wait-RmtExampleMarker client1 'RMT_SMOKE_CLIENT_PASS rounds=6'
    Wait-RmtExampleMarker client2 'RMT_SMOKE_CLIENT_PASS rounds=6'
    Write-Host 'Reconnect and six replication rounds passed.'
} finally {
    foreach ($Group in 'clients','server') {
        New-Item -ItemType File -Path "$Run\$Group.stop" -Force | Out-Null
        foreach ($Key in $Peers.Keys) {
            if (($Key -eq 'server') -ne ($Group -eq 'server')) { continue }
            if (!$Peers[$Key].WaitForExit(60000)) {
                Write-Warning "Timed out waiting for $Key to exit"
                $Peers[$Key].Kill()
            }
        }
    }
}
~~~

Check the three logs in the directory printed above. Expect one
**RMT_SMOKE_SERVER_PASS clients=2 rounds=6** and two
**RMT_SMOKE_CLIENT_PASS rounds=6** markers. Any **RMT_SMOKE_FAIL** is a failure.
Inspect Source/RmtHost/RmtGameMode.cpp for the registration macros,
owner-only fields, notifications and RPC calls exercised by these six rounds.

For larger tests, see the [verification runner](https://github.com/mickiedd/RepMultiThreads-Plugin#run-the-verification-project).
Select **-Stage Network** with the engine root and this built project to
reuse the installed plugin.
