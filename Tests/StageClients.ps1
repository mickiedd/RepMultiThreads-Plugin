[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $ProjectDir,
    [string] $EngineRoot = 'D:\UE_5.8',
    [switch] $SkipCook
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\Headless.ps1"
$Project = (Resolve-Path -LiteralPath (Join-Path $ProjectDir 'RmtHost.uproject')).Path
Assert-RmtHostEngine $Project $EngineRoot
$UAT = Join-Path $EngineRoot 'Engine\Build\BatchFiles\RunUAT.bat'
$Cook = if ($SkipCook) { '-skipcook' } else { '-cook' }
$PreviousBypass = $env:NO_PROXY
try {
    # AutomationTool reads local Zen over HTTP, including on IPv6 loopback.
    $env:NO_PROXY = "localhost,127.0.0.1,[::1],::1,$PreviousBypass"
    & $UAT BuildCookRun "-project=$Project" -nop4 -platform=Win64 -clientconfig=Development -build $Cook -stage -pak -map=/Engine/Maps/Entry -unattended -NoCompileEditor -NoXGE -nocompile -utf8output '-ubtargs=-MaxParallelActions=10 -WaitMutex -DisableAdaptiveUnity'
} finally {
    $env:NO_PROXY = $PreviousBypass
}
if ($LASTEXITCODE) { throw "Staging Development clients failed ($LASTEXITCODE)" }
$Exe = Join-Path $ProjectDir 'Saved\StagedBuilds\Windows\RmtHost\Binaries\Win64\RmtHost.exe'
if (!(Test-Path -LiteralPath $Exe)) { throw "Staged client missing at $Exe" }
Write-Host "Staged clients at $Exe"
