# Copyright 2026 Mickie Zhou. All Rights Reserved.
# Run offline with PowerShell. No Unreal installation or test framework is needed.
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\Headless.ps1"
$Root = Join-Path ([IO.Path]::GetTempPath()) ('RmtEngine-' + [guid]::NewGuid().ToString('N'))
$Build = Join-Path $Root 'Engine\Build'
$Version = Join-Path $Build 'Build.version'
$Project = Join-Path $Root 'RmtHost.uproject'
New-Item -ItemType Directory -Path $Build | Out-Null
try {
    [IO.File]::WriteAllText($Version, '{"MajorVersion":5,"MinorVersion":9,"PatchVersion":0}')
    foreach ($Id in '5.9','5.9.1','{4739314B-0F56-455A-86D3-0963A2FBDE06}','LocalSource','') {
        [IO.File]::WriteAllText($Project, (@{EngineAssociation=$Id} | ConvertTo-Json))
        Assert-RmtHostEngine $Project $Root
    }
    [IO.File]::WriteAllText($Project, '{}')
    Assert-RmtHostEngine $Project $Root
    [IO.File]::WriteAllText($Project, '{"EngineAssociation":"5.8"}')
    foreach ($Script in 'Run.ps1','Benchmark.ps1','StageClients.ps1','StageServer.ps1') {
        $Options = @{ProjectDir=$Root; EngineRoot=$Root}
        if ($Script -eq 'Run.ps1') { $Options.Stage = 'Network' }
        try {
            & (Join-Path $PSScriptRoot $Script) @Options
            throw "$Script accepted the wrong engine."
        } catch {
            if ($_.Exception.Message -notlike 'RmtHost targets UE 5.8,*selects UE 5.9.*') { throw }
        }
    }
    Write-Host 'RmtHost engine version checks passed.'
} finally {
    [IO.File]::Delete($Project)
    [IO.File]::Delete($Version)
    [IO.Directory]::Delete($Build)
    [IO.Directory]::Delete((Split-Path -Parent $Build))
    [IO.Directory]::Delete($Root)
}
