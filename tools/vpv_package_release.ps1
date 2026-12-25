# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
#
# VP-V release staging (zero edits to Bill's packaging files). Runs Bill's tools/package_release.ps1 unchanged,
# then stages the VP-V overlay (packaging/vpv-release-overlay.json: detector runtime, face model, VP-V shaders)
# into the same StageRoot and verifies the merged set. Every check fails closed.
# No updater is built or staged by this script. Tested by tools/test_vpv_package_release.ps1.
[CmdletBinding(SupportsShouldProcess = $true)]
param(
    [string]$BuildRoot,
    [string]$StageRoot,
    [string]$VcRedistPath = $env:VP_VC_REDIST_X64,
    [string]$FaceModelRoot = $env:VP_FACE_MODEL_DIR,
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$repositoryRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$artifactRoot = [IO.Path]::GetFullPath((Join-Path $repositoryRoot 'artifacts'))
if (-not $BuildRoot) { $BuildRoot = Join-Path $repositoryRoot 'x64\Release' }
if (-not $StageRoot) { $StageRoot = Join-Path $artifactRoot 'release\VideoProcessor' }
$BuildRoot = [IO.Path]::GetFullPath($BuildRoot)
$StageRoot = [IO.Path]::GetFullPath($StageRoot)
if (-not $StageRoot.StartsWith($artifactRoot.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase)) {
    throw "StageRoot must remain under the repository artifact directory: $artifactRoot"
}

. (Join-Path $PSScriptRoot 'onnx_runtime_packaging.ps1')
. (Join-Path $PSScriptRoot 'face_model_packaging.ps1')

$overlayInventoryName = 'VPV-RELEASE-OVERLAY.json'
$overlayPath = Join-Path $repositoryRoot 'packaging\vpv-release-overlay.json'
$basePath = Join-Path $repositoryRoot 'packaging\release-manifest.json'
$base = Get-Content -LiteralPath $basePath -Raw | ConvertFrom-Json
$overlay = Get-Content -LiteralPath $overlayPath -Raw | ConvertFrom-Json

# a. merged manifest, source hashes, exact shader set (the repository's tracked shaders; no override).
$merged = Get-VpMergedReleaseManifest -RepositoryRoot $repositoryRoot
$faceRoot = Resolve-VpFaceModelRoot -FaceModelRoot $FaceModelRoot -RepositoryRoot $repositoryRoot
$sourceRoots = @{ repository = $repositoryRoot; build = $BuildRoot; faceModel = $faceRoot }
Assert-VpManifestSourceHashes -Manifest $merged -SourceRoots $sourceRoots
Assert-VpExactShaderSet -RepositoryRoot $repositoryRoot -Manifest $merged

# Overlay copy plan with package_release's path-safety rules.
$stagePrefix = $StageRoot.TrimEnd('\') + '\'
$overlayDestinations = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
$baseDestinations = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
foreach ($entry in @($base.files)) { [void]$baseDestinations.Add(([string]$entry.destination).Replace('/', '\')) }
foreach ($generated in @($base.generatedFiles)) { [void]$baseDestinations.Add(([string]$generated).Replace('/', '\')) }
$overlayPlan = foreach ($entry in @($overlay.files)) {
    $rootKey = [string]$entry.sourceRoot
    if (-not $sourceRoots.ContainsKey($rootKey)) { throw "Unknown overlay source root '$rootKey' for $($entry.destination)" }
    $source = [IO.Path]::GetFullPath((Join-Path $sourceRoots[$rootKey] ([string]$entry.source)))
    if (-not (Test-Path -LiteralPath $source -PathType Leaf)) { throw "Required overlay source is missing: $source" }
    $relativeDestination = ([string]$entry.destination).Replace('/', '\')
    if ([IO.Path]::IsPathRooted($relativeDestination) -or $relativeDestination -match '(^|\\)\.\.(\\|$)') {
        throw "Unsafe overlay destination: $relativeDestination"
    }
    if ($baseDestinations.Contains($relativeDestination) -or -not $overlayDestinations.Add($relativeDestination)) {
        throw "Duplicate overlay destination: $relativeDestination"
    }
    $destination = [IO.Path]::GetFullPath((Join-Path $StageRoot $relativeDestination))
    if (-not $destination.StartsWith($stagePrefix, [StringComparison]::OrdinalIgnoreCase)) {
        throw "Overlay destination escapes staging root: $relativeDestination"
    }
    [pscustomobject]@{ Source = $source; Destination = $destination; RelativeDestination = $relativeDestination }
}
if ($baseDestinations.Contains($overlayInventoryName) -or $overlayDestinations.Contains($overlayInventoryName)) {
    throw "$overlayInventoryName collides with a manifest destination."
}

# b. Bill's packager, unchanged. Its failure propagates.
$packageArguments = @{ BuildRoot = $BuildRoot; StageRoot = $StageRoot; VcRedistPath = $VcRedistPath }
if ($DryRun) { $packageArguments['DryRun'] = $true }
& (Join-Path $PSScriptRoot 'package_release.ps1') @packageArguments
if (-not $?) { throw 'tools/package_release.ps1 failed; the VP-V overlay was not staged.' }
# c. stage the VP-V libplacebo-388.dll replacement (F77/F125/VP-V exports) and the overlay files.
$vpvLibplaceboRoot = Join-Path $repositoryRoot 'src\VP-V\third_party\libplacebo-vpv'
$vpvLibplaceboReplacements = @(
    [pscustomobject]@{
        Source = [IO.Path]::GetFullPath((Join-Path $vpvLibplaceboRoot 'bin\libplacebo-388.dll'))
        RelativeDestination = 'vprenderer-beta\libplacebo-388.dll'
    },
    [pscustomobject]@{
        Source = [IO.Path]::GetFullPath((Join-Path $vpvLibplaceboRoot 'README.txt'))
        RelativeDestination = 'vprenderer-beta\README.txt'
    }
)
foreach ($rep in $vpvLibplaceboReplacements) {
    if (-not (Test-Path -LiteralPath $rep.Source -PathType Leaf)) {
        throw "Required VP-V libplacebo replacement source is missing: $($rep.Source)"
    }
}
if ($DryRun) {
    $vpvLibplaceboReplacements | ForEach-Object { Write-Host "DRY RUN REPLACE $($_.RelativeDestination) <- $($_.Source)" }
    $overlayPlan | ForEach-Object { Write-Host "DRY RUN OVERLAY $($_.RelativeDestination) <- $($_.Source)" }
    Write-Host "DRY RUN OVERLAY $overlayInventoryName <- $overlayPath"
    Write-Host 'DRY RUN complete: no files were written.'
    return
}
if (-not (Test-Path -LiteralPath $StageRoot -PathType Container)) { throw "package_release did not produce $StageRoot" }

if (-not $PSCmdlet.ShouldProcess($StageRoot, 'Add the VP-V overlay to the staged release')) { return }
foreach ($rep in $vpvLibplaceboReplacements) {
    $dest = [IO.Path]::GetFullPath((Join-Path $StageRoot $rep.RelativeDestination))
    $parent = Split-Path -Parent $dest
    if (-not (Test-Path -LiteralPath $parent)) { New-Item -ItemType Directory -Path $parent -Force | Out-Null }
    Copy-Item -LiteralPath $rep.Source -Destination $dest -Force
}
foreach ($item in $overlayPlan) {
    $parent = Split-Path -Parent $item.Destination
    if (-not (Test-Path -LiteralPath $parent)) { New-Item -ItemType Directory -Path $parent -Force | Out-Null }
    Copy-Item -LiteralPath $item.Source -Destination $item.Destination
}
Copy-Item -LiteralPath $overlayPath -Destination (Join-Path $StageRoot $overlayInventoryName)

# d. staged hashes, third-party runtime, face model (no app-local VC DLLs: Bill's packager ships the redistributable).
Assert-VpStagedHashes -StageRoot $StageRoot -Manifest $merged
Assert-VpThirdPartyRuntime -StageRoot $StageRoot -Manifest $merged
Assert-VpFaceModelStaged -StageRoot $StageRoot -Manifest $merged

# e. exact staged set: Bill's expected set U overlay destinations U the overlay inventory.
$expected = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
$baseDestinations | ForEach-Object { [void]$expected.Add($_) }
$overlayDestinations | ForEach-Object { [void]$expected.Add($_) }
[void]$expected.Add($overlayInventoryName)
$actual = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
Get-ChildItem -LiteralPath $StageRoot -Recurse -File | ForEach-Object {
    [void]$actual.Add($_.FullName.Substring($StageRoot.TrimEnd('\').Length + 1))
}
$missing = @($expected | Where-Object { -not $actual.Contains($_) })
$unexpected = @($actual | Where-Object { -not $expected.Contains($_) })
if ($missing.Count -gt 0 -or $unexpected.Count -gt 0) {
    throw "VP-V release verification failed. Missing=[$($missing -join ', ')] Unexpected=[$($unexpected -join ', ')]"
}
Write-Host "VP-V release staged and verified: $($actual.Count) files ($($overlayDestinations.Count) from the VP-V overlay)"
Write-Host 'No updater was built or staged.'
