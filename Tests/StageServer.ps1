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
$Engine = (Resolve-Path -LiteralPath (Join-Path $EngineRoot 'Engine')).Path
$UAT = Join-Path $Engine 'Build\BatchFiles\RunUAT.bat'

# UEBuildTarget checks InstalledPlatformInfo before it accepts TargetType.Server.
# Diagnose the common Launcher distribution before changing the test project.
if (Test-Path -LiteralPath (Join-Path $Engine 'Build\InstalledBuild.txt')) {
    $Config = Get-Content -LiteralPath (Join-Path $Engine 'Config\BaseEngine.ini')
    $Servers = $Config | Where-Object {
        $_ -match '^\s*\+?InstalledPlatformConfigurations\s*=' -and
        $_ -match '\bPlatformType\s*=\s*"?Server\b' -and $_ -match '\bPlatformName\s*=\s*"?Win64\b' -and
        $_ -match '\bConfiguration\s*=\s*"?Development\b'
    }
    if (($Config -match '^\s*HasInstalledPlatformInfo\s*=\s*true\b') -and !$Servers) {
        throw "This engine distribution lacks Win64 Development Server support. Use a source build or a custom installed build with Server enabled. Rebuild the test project with the same -EngineRoot."
    }
}

$ProjectDir = Split-Path -Parent $Project
if ($ProjectDir -eq (Join-Path $PSScriptRoot 'Host') -or
    !(Test-Path -LiteralPath (Join-Path $ProjectDir 'Plugins\RepMultiThreads\RepMultiThreads.uplugin') -PathType Leaf) -or
    !(Test-Path -LiteralPath (Join-Path $ProjectDir 'Binaries\Win64\RmtHostEditor.target') -PathType Leaf)) {
    throw 'Use the generated RmtHost project after running Tests\Run.ps1 -Stage Build with this engine.'
}
if ($SkipCook -and !(Test-Path -LiteralPath (Join-Path $ProjectDir 'Saved\Cooked\WindowsServer') -PathType Container)) {
    throw 'No WindowsServer cook found. Omit -SkipCook to cook the dedicated server.'
}

# Give only the generated test project a Server target. Keep the Game rules
# and client cook intact, including when both staged peers use the same project.
$ServerRules = Join-Path $ProjectDir 'Source\RmtHostServer.Target.cs'
$GameRules = Get-Content -LiteralPath (Join-Path $ProjectDir 'Source\RmtHost.Target.cs') -Raw
if (!$GameRules.Contains('class RmtHostTarget') -or !$GameRules.Contains('Type = TargetType.Game;')) {
    throw 'Expected the generated RmtHost Game rules in Source\RmtHost.Target.cs.'
}
$Rules = $GameRules.Replace('RmtHostTarget', 'RmtHostServerTarget').Replace('TargetType.Game;', 'TargetType.Server;')
if (Test-Path -LiteralPath $ServerRules) {
    if ((Get-Content -LiteralPath $ServerRules -Raw) -cne $Rules) {
        throw "Server target already exists with different rules. Leaving $ServerRules unchanged."
    }
} else {
    New-Item -Path $ServerRules -ItemType File -Value $Rules | Out-Null
}

$Cook = if ($SkipCook) { '-skipcook' } else { '-cook' }
$PreviousBypass = $env:NO_PROXY
try {
    $env:NO_PROXY = "localhost,127.0.0.1,[::1],::1,$PreviousBypass"
    & $UAT BuildCookRun "-project=$Project" -nop4 -target=RmtHostServer -server -noclient -serverplatform=Win64 -serverconfig=Development -build $Cook -stage -pak -map=/Engine/Maps/Entry -unattended -NoCompileEditor -NoXGE -utf8output '-ubtargs=-MaxParallelActions=10 -WaitMutex -DisableAdaptiveUnity'
} finally {
    $env:NO_PROXY = $PreviousBypass
}
if ($LASTEXITCODE) { throw "Staging the Win64 Development Server failed ($LASTEXITCODE)." }
$Exe = Get-RmtStagedServer -ProjectDir $ProjectDir
Write-Host "Staged dedicated server at $Exe"
