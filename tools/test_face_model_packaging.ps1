# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
#
# Packaging test for the face.mask model (owner 2026-11-29: packaged, never committed). Fails when the model or its licence is
# missing from a staged layout, when the staged model differs from the sha256 recorded in packaging/release-manifest.json, when
# the source directory is inside the repository or not configured, or when the manifest entries drift.
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools/test_face_model_packaging.ps1 [-FaceModelRoot <dir>]
# -FaceModelRoot defaults to VP_FACE_MODEL_DIR (the directory with face_detection_yunet_2026may.onnx and LICENSE-YuNet.txt).
param([string]$FaceModelRoot = $env:VP_FACE_MODEL_DIR)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$repositoryRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
. (Join-Path $PSScriptRoot 'face_model_packaging.ps1')
$manifest = Get-Content -LiteralPath (Join-Path $repositoryRoot 'packaging\release-manifest.json') -Raw | ConvertFrom-Json
$failures = New-Object System.Collections.Generic.List[string]
$passed = 0
function Check([string]$Name, [scriptblock]$Body) {
    try { & $Body; $script:passed++; Write-Host "PASS $Name" }
    catch { $script:failures.Add("$Name : $($_.Exception.Message)"); Write-Host "FAIL $Name : $($_.Exception.Message)" }
}
function Throws([string]$Name, [string]$Like, [scriptblock]$Action) {
    $expect = $Like; $act = $Action   # captured: Check's own $Body must not shadow them
    Check $Name {
        $threw = $false
        try { & $act } catch { $threw = $true; if ($_.Exception.Message -notlike $expect) { throw "threw '$($_.Exception.Message)', want like '$expect'" } }
        if (-not $threw) { throw 'did not throw' }
    }
}
$work = Join-Path ([IO.Path]::GetTempPath()) ("vp-face-pkg-" + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null
try {
    Check 'manifest records the model and its licence once each, beside the exe, from faceModel, with sha256' {
        $entries = @($manifest.files | Where-Object { [string]$_.sourceRoot -eq 'faceModel' })
        if ($entries.Count -ne 2) { throw "want 2 faceModel entries, have $($entries.Count)" }
        $dest = @($entries | ForEach-Object { [string]$_.destination } | Sort-Object)
        if (($dest -join ',') -ne 'face_detection_yunet_2026may.onnx,LICENSE-YuNet.txt') { throw "destinations: $($dest -join ',')" }
        foreach ($e in $entries) { if (-not $e.PSObject.Properties['sha256'] -or ([string]$e.sha256).Length -ne 64) { throw "no sha256 on $($e.destination)" } }
        $model = @($entries | Where-Object { $_.destination -eq 'face_detection_yunet_2026may.onnx' })[0]
        if ($model.sha256 -ne 'EBAFCE4E3C118D6554634BE5C27AB333B4C047A9A8C3FAF1D7CF93101C22F0F0') { throw "model sha256 drifted: $($model.sha256)" }
    }
    Throws 'an unconfigured source is refused' '*VP_FACE_MODEL_DIR*' { Resolve-VpFaceModelRoot -FaceModelRoot '' -RepositoryRoot $repositoryRoot }
    Throws 'a source inside the repository is refused' '*outside the repository*' { Resolve-VpFaceModelRoot -FaceModelRoot (Join-Path $repositoryRoot 'models') -RepositoryRoot $repositoryRoot }
    Throws 'a missing source directory is refused' '*not found*' { Resolve-VpFaceModelRoot -FaceModelRoot (Join-Path $work 'absent') -RepositoryRoot $repositoryRoot }
    Check 'the configured source resolves and its files match the manifest hashes' {
        if (-not $FaceModelRoot) { throw 'set VP_FACE_MODEL_DIR (or pass -FaceModelRoot) to the model directory' }
        $root = Resolve-VpFaceModelRoot -FaceModelRoot $FaceModelRoot -RepositoryRoot $repositoryRoot
        $only = [pscustomobject]@{ files = @($manifest.files | Where-Object { [string]$_.sourceRoot -eq 'faceModel' }) }
        Assert-VpManifestSourceHashes -Manifest $only -SourceRoots @{ faceModel = $root }
    }
    $bad = Join-Path $work 'bad-source'
    New-Item -ItemType Directory -Path $bad | Out-Null
    Set-Content -LiteralPath (Join-Path $bad 'face_detection_yunet_2026may.onnx') -Value 'not the model' -Encoding ASCII
    Set-Content -LiteralPath (Join-Path $bad 'LICENSE-YuNet.txt') -Value 'MIT' -Encoding ASCII
    Throws 'a source with the wrong model is refused before staging' '*hash mismatch*' {
        $only = [pscustomobject]@{ files = @($manifest.files | Where-Object { [string]$_.sourceRoot -eq 'faceModel' }) }
        Assert-VpManifestSourceHashes -Manifest $only -SourceRoots @{ faceModel = $bad }
    }
    if ($FaceModelRoot -and (Test-Path -LiteralPath $FaceModelRoot)) {
        $stage = Join-Path $work 'stage'
        New-Item -ItemType Directory -Path $stage | Out-Null
        Copy-Item -LiteralPath (Join-Path $FaceModelRoot 'face_detection_yunet_2026may.onnx') -Destination $stage
        Copy-Item -LiteralPath (Join-Path $FaceModelRoot 'LICENSE-YuNet.txt') -Destination $stage
        Check 'a complete staged layout passes' { Assert-VpFaceModelStaged -StageRoot $stage -Manifest $manifest }
        Move-Item -LiteralPath (Join-Path $stage 'LICENSE-YuNet.txt') -Destination (Join-Path $work 'lic.txt')
        Throws 'a staged layout without the licence fails' '*LICENSE-YuNet.txt*' { Assert-VpFaceModelStaged -StageRoot $stage -Manifest $manifest }
        Move-Item -LiteralPath (Join-Path $work 'lic.txt') -Destination (Join-Path $stage 'LICENSE-YuNet.txt')
        Move-Item -LiteralPath (Join-Path $stage 'face_detection_yunet_2026may.onnx') -Destination (Join-Path $work 'm.onnx')
        Throws 'a staged layout without the model fails' '*face_detection_yunet_2026may.onnx*' { Assert-VpFaceModelStaged -StageRoot $stage -Manifest $manifest }
        Set-Content -LiteralPath (Join-Path $stage 'face_detection_yunet_2026may.onnx') -Value 'tampered' -Encoding ASCII
        Throws 'a staged model with another hash fails' '*does not match the manifest*' { Assert-VpFaceModelStaged -StageRoot $stage -Manifest $manifest }
    } else {
        $failures.Add('staged-layout checks need VP_FACE_MODEL_DIR (or -FaceModelRoot)')
    }
} finally {
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host "face model packaging: $passed passed, $($failures.Count) failed"
if ($failures.Count -gt 0) { exit 1 }
exit 0
