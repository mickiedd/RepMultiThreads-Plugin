# Copyright 2026 Mickie Zhou. All Rights Reserved.
#Requires -Version 5.1
<#
.SYNOPSIS
Creates and verifies the plugin source ZIP and a separate RmtHost example ZIP.
.DESCRIPTION
Use -Preflight to inspect candidate archives without a Fab product ID.
Use -ExampleOnly to create the final RmtHost ZIP independently of a plugin submission.
For submission pass -FabProductId with the actual product GUID assigned by Fab.
This offline check validates the ID format. Verify the listing in the publisher portal.
No project builds, source edits, uploads or registry lookups are performed.
.EXAMPLE
.\Tools\Package-Fab.ps1 -EngineVersion 5.8 -OutputDir .\Saved\Fab -Preflight
.EXAMPLE
.\Tools\Package-Fab.ps1 -EngineVersion 5.9 -OutputDir .\Saved\Fab -ExampleOnly
#>
[CmdletBinding(DefaultParameterSetName = 'Package')]
param(
    [ValidateSet('5.8', '5.9')] [string] $EngineVersion = '5.8',
    [string] $OutputDir = (Join-Path $PSScriptRoot '..\Saved\Fab'),
    [Parameter(ParameterSetName = 'Package')] [string] $FabProductId,
    [Parameter(ParameterSetName = 'Package')] [switch] $Preflight,
    [Parameter(ParameterSetName = 'Example')] [switch] $ExampleOnly
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression
$Repo = (Get-Item -LiteralPath (Join-Path $PSScriptRoot '..')).FullName
$Example = Join-Path $Repo 'Tests\Host'
$OutputDir = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDir)
$Utf8 = [Text.UTF8Encoding]::new($false)

$FabUrl = ''
if ($PSBoundParameters.ContainsKey('FabProductId')) {
    $Id = [guid]::Empty
    if ((!([guid]::TryParseExact($FabProductId, 'D', [ref]$Id)) -and
         !([guid]::TryParseExact($FabProductId, 'N', [ref]$Id))) -or
        $FabProductId -ne $FabProductId.Trim() -or $Id.ToString('N') -match '^(.)\1{31}$') {
        throw 'Supply the Fab product GUID as 32 hexadecimal digits with or without standard hyphens.'
    }
    $FabUrl = "com.epicgames.launcher://ue/Fab/product/$FabProductId"
} elseif (!$Preflight -and !$ExampleOnly) {
    throw 'Submission requires -FabProductId with the actual GUID assigned by Fab. Use -Preflight to inspect candidate ZIPs.'
}

function Assert-RmtRegularPath([IO.FileSystemInfo] $Item) {
    if ($Item.Attributes -band [IO.FileAttributes]::ReparsePoint) {
        throw "Links and junctions are not allowed in package inputs or outputs: $($Item.FullName)"
    }
}

function Read-RmtPackageText([string] $Path) {
    Assert-RmtRegularPath (Get-Item -LiteralPath $Path -Force)
    [IO.File]::ReadAllText($Path, $Utf8)
}

# Walk only the selected trees, checking each directory before descending.
function Add-RmtPackageTree($Files, [string] $Base, [string] $Relative, [string] $Pattern) {
    $Directory = Join-Path $Base $Relative
    if (!(Test-Path -LiteralPath $Directory -PathType Container)) { return }
    Assert-RmtRegularPath (Get-Item -LiteralPath $Directory -Force)
    foreach ($Item in Get-ChildItem -LiteralPath $Directory -Force) {
        Assert-RmtRegularPath $Item
        if ($Item.Name.StartsWith('.') -or $Item.Name -in 'Binaries','Intermediate','Saved','DerivedDataCache','Plugins') { continue }
        $Name = "$Relative/$($Item.Name)"
        if ($Item.PSIsContainer) {
            Add-RmtPackageTree $Files $Base $Name $Pattern
        } elseif ($Item.Name -match $Pattern) {
            $Files.Add($Name, [IO.File]::ReadAllBytes($Item.FullName))
        }
    }
}

function Get-RmtPackageHash([byte[]] $Bytes) {
    $Sha = [Security.Cryptography.SHA256]::Create()
    try { [BitConverter]::ToString($Sha.ComputeHash($Bytes)).Replace('-', '') }
    finally { $Sha.Dispose() }
}

function New-RmtPackageZip([string] $Root, $Files) {
    if ($Root -eq 'RmtHost') { $Files.Add('Content/', [byte[]]@()) }
    [string[]] $Names = $Files.Keys
    [Array]::Sort($Names, [StringComparer]::Ordinal)
    $Buffer = [IO.MemoryStream]::new()
    try {
        # ZipArchive creates ordinary unencrypted entries. Stable ordering and
        # metadata keep repeated builds identical on the same PowerShell runtime.
        $Zip = [IO.Compression.ZipArchive]::new($Buffer, [IO.Compression.ZipArchiveMode]::Create, $true)
        try {
            foreach ($Name in $Names) {
                $Path = "$Root/$Name"
                if ($Path.Length -gt 170 -or $Path -match '[:\\]|//|(^|/)\.\.?(/|$)') {
                    throw "Invalid archive path or length over 170 characters: $Path"
                }
                $Entry = $Zip.CreateEntry($Path, [IO.Compression.CompressionLevel]::Optimal)
                $Entry.LastWriteTime = [DateTimeOffset]::new(2000, 1, 1, 0, 0, 0, [TimeSpan]::Zero)
                # Unix ZIP readers use the high word for the file type and permissions.
                $Entry.ExternalAttributes = if ([IO.Path]::DirectorySeparatorChar -eq '/') {
                    if ($Name.EndsWith('/')) { 0x41ED0010 } else { 0x81A40000 }
                } elseif ($Name.EndsWith('/')) { 16 } else { 0 }
                $Stream = $Entry.Open()
                try { $Stream.Write($Files[$Name], 0, $Files[$Name].Length) }
                finally { $Stream.Dispose() }
            }
        } finally { $Zip.Dispose() }

        # Reopen without credentials and verify every path and uncompressed byte
        # against the allowlisted inputs before publishing either archive.
        $Buffer.Position = 0
        $Zip = [IO.Compression.ZipArchive]::new($Buffer, [IO.Compression.ZipArchiveMode]::Read, $true)
        try {
            if ($Zip.Entries.Count -ne $Names.Count) { throw "Unexpected entry count in $Root" }
            for ($i = 0; $i -lt $Names.Count; ++$i) {
                $Name = $Names[$i]
                $Entry = $Zip.Entries[$i]
                if ($Entry.FullName -cne "$Root/$Name" -or $Entry.ExternalAttributes -notin 0,16,0x81A40000,0x41ED0010) {
                    throw "Unexpected archive entry: $($Entry.FullName)"
                }
                $Copy = [IO.MemoryStream]::new()
                $Stream = $Entry.Open()
                try {
                    $Stream.CopyTo($Copy)
                    if ((Get-RmtPackageHash $Copy.ToArray()) -ne (Get-RmtPackageHash $Files[$Name])) {
                        throw "Archive verification failed: $Root/$Name"
                    }
                } finally { $Stream.Dispose(); $Copy.Dispose() }
            }
        } finally { $Zip.Dispose() }
        return ,$Buffer.ToArray()
    } finally { $Buffer.Dispose() }
}

$Plugin = [Collections.Generic.Dictionary[string,byte[]]]::new([StringComparer]::OrdinalIgnoreCase)
$Project = [Collections.Generic.Dictionary[string,byte[]]]::new([StringComparer]::OrdinalIgnoreCase)
Assert-RmtRegularPath (Get-Item -LiteralPath (Join-Path $Repo 'Tests'))
Assert-RmtRegularPath (Get-Item -LiteralPath $Example)
foreach ($Base in $Repo, $Example) {
    $Files = if ($Base -eq $Repo) { $Plugin } else { $Project }
    Add-RmtPackageTree $Files $Base 'Source' '\.(h|hpp|cpp|inl|c|cs)$'
    Add-RmtPackageTree $Files $Base 'Config' '\.ini$'
}
Add-RmtPackageTree $Plugin $Repo 'Resources' '\.(png|svg)$'
Add-RmtPackageTree $Plugin $Repo 'Docs' '\.(md|txt|html|css|pdf|png|jpe?g|svg)$'

$Descriptor = Read-RmtPackageText (Join-Path $Repo 'RepMultiThreads.uplugin') | ConvertFrom-Json
$Version = $Descriptor.VersionName
if ($Version -notmatch '^\d+(\.\d+){1,3}([+-][a-z0-9.-]+)?$' -or $Descriptor.CanContainContent) {
    throw 'Expected a versioned code-only plugin descriptor.'
}
foreach ($Module in $Descriptor.Modules) {
    if (!$Plugin.ContainsKey("Source/$($Module.Name)/$($Module.Name).Build.cs")) {
        throw "Missing build rules for $($Module.Name)"
    }
    foreach ($Folder in 'Public', 'Private') {
        $Prefix = "Source/$($Module.Name)/$Folder/"
        if (!($Plugin.Keys | Where-Object { $_.StartsWith($Prefix, [StringComparison]::OrdinalIgnoreCase) })) {
            throw "Missing $Folder/ folder in module $($Module.Name)"
        }
    }
    if ($Module.PlatformAllowList -notcontains 'Win64') { throw "Missing Win64 allow list on $($Module.Name)" }
}
if (!$Plugin.ContainsKey('Resources/Icon128.png')) { throw 'Resources/Icon128.png is missing.' }
$Icon = $Plugin['Resources/Icon128.png']
if ($Icon.Length -lt 33 -or [BitConverter]::ToString($Icon,0,24) -ne
    '89-50-4E-47-0D-0A-1A-0A-00-00-00-0D-49-48-44-52-00-00-00-80-00-00-00-80') {
    throw 'The plugin icon must be a 128 by 128 pixel PNG.'
}
foreach ($Name in $Plugin.Keys) {
    if ($Name -like 'Source/*' -and $Utf8.GetString($Plugin[$Name]) -notmatch '// Copyright 2026 Mickie Zhou\.') {
        throw "Missing publisher notice in $Name"
    }
}
$Descriptor | Add-Member -MemberType NoteProperty -Name EngineVersion -Value "$EngineVersion.0" -Force
$Descriptor.PSObject.Properties.Remove('MarketplaceURL')
$Descriptor | Add-Member -MemberType NoteProperty -Name FabURL -Value ([string]$FabUrl) -Force
$Plugin.Add('RepMultiThreads.uplugin', $Utf8.GetBytes(($Descriptor | ConvertTo-Json -Depth 32)))

$HostProject = Read-RmtPackageText (Join-Path $Example 'RmtHost.uproject') | ConvertFrom-Json
$HostProject.EngineAssociation = $EngineVersion
# The benchmark host minimizes per-process memory. Give the interactive example
# the stock animation compression assets and local online subsystem that the
# editor requests on startup, while keeping other optional plugins disabled.
if ($HostProject.DisableEnginePluginsByDefault) {
    $Defaults = @('ACLPlugin','OnlineSubsystemNull')
    # In 5.9 Cascade owns the GPU simulation CVars read by RendererSettings.
    if ($EngineVersion -eq '5.9') { $Defaults += 'Cascade' }
    foreach ($Bundled in $Defaults) {
        if ($Bundled -notin $HostProject.Plugins.Name) {
            $HostProject.Plugins += [pscustomobject]@{ Name = $Bundled; Enabled = $true }
        }
    }
}
if (!($HostProject.Plugins | Where-Object { $_.Name -eq 'RepMultiThreads' -and $_.Enabled }) -or
    !$Project.ContainsKey('Source/RmtHost/RmtHost.Build.cs') -or !$Project.ContainsKey('Config/DefaultEngine.ini')) {
    throw 'The RmtHost example requires build rules, engine config and the enabled RepMultiThreads plugin.'
}
$Project.Add('RmtHost.uproject', $Utf8.GetBytes(($HostProject | ConvertTo-Json -Depth 32)))

$Suffix = "$Version-UE$EngineVersion"
$Status = ''
if ($Preflight) {
    $Suffix += '-PREFLIGHT'
    $Status = 'Preflight package for local inspection. Do not submit this archive.'
    if (!$FabUrl) { Write-Warning 'Preflight only. FabURL is empty until a product ID is supplied.' }
}
if (!$Plugin.ContainsKey('Config/FilterPlugin.ini') -or
    $Utf8.GetString($Plugin['Config/FilterPlugin.ini']) -notmatch '(?m)^\s*/Docs/\.\.\.\s*$' -or
    !($Plugin.Keys | Where-Object { $_ -like 'Docs/*' -and $Plugin[$_].Length -gt 0 })) {
    $Missing = 'Package documentation requires Docs files and /Docs/... in Config/FilterPlugin.ini.'
    if (!$Preflight) { throw $Missing }
    Write-Warning $Missing
}
$Instructions = Read-RmtPackageText (Join-Path $PSScriptRoot 'FabExample.md')
$Project.Add('README.md', $Utf8.GetBytes($Instructions.Replace('@UE@', $EngineVersion).Replace('@STATUS@', $Status)))

$Archives = [ordered]@{}
if (!$ExampleOnly) {
    $Archives["RepMultiThreads-$Suffix.zip"] = New-RmtPackageZip 'RepMultiThreads' $Plugin
}
$Archives["RmtHost-$Suffix.zip"] = New-RmtPackageZip 'RmtHost' $Project
$null = [IO.Directory]::CreateDirectory($OutputDir)
Assert-RmtRegularPath (Get-Item -LiteralPath $OutputDir -Force)
foreach ($Archive in $Archives.GetEnumerator()) {
    $Path = Join-Path $OutputDir $Archive.Key
    if (Test-Path -LiteralPath $Path) { Assert-RmtRegularPath (Get-Item -LiteralPath $Path -Force) }
    [IO.File]::WriteAllBytes($Path, $Archive.Value)
    $Hash = Get-RmtPackageHash $Archive.Value
    if ((Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash -ne $Hash) { throw "Write verification failed: $Path" }
    [pscustomobject]@{ Archive = $Path; Bytes = $Archive.Value.Length; SHA256 = $Hash }
}
