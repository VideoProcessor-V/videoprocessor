# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
#
# Packaging test for the face.mask model (owner 2026-11-29: packaged, never committed).
# Verifies VP-V overlay manifest entries, Resolve-VpFaceModelRoot refusal rules (empty, whitespace,
# in-repo, missing), pre-staging hash checks, and staged-layout verification (both model and licence
# presence and sha256, with negative controls).
#   powershell -NoProfile -File tools/test_face_model_packaging.ps1 [-FaceModelRoot <dir>] [-RequireRealModel]
param(
    [string]$FaceModelRoot = $env:VP_FACE_MODEL_DIR,
    [switch]$RequireRealModel
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$repositoryRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
. (Join-Path $PSScriptRoot 'onnx_runtime_packaging.ps1')
. (Join-Path $PSScriptRoot 'face_model_packaging.ps1')
$manifest = Get-VpMergedReleaseManifest -RepositoryRoot $repositoryRoot
$failures = New-Object System.Collections.Generic.List[string]
$passed = 0

function Check([string]$Name, [scriptblock]$Body) {
    try {
        & $Body
        $script:passed++
        Write-Host "PASS $Name"
    } catch {
        $script:failures.Add("$Name : $($_.Exception.Message)")
        Write-Host "FAIL $Name : $($_.Exception.Message)"
    }
}

function Throws([string]$Name, [string]$Like, [scriptblock]$Action) {
    $expect = $Like
    $act = $Action
    Check $Name {
        $threw = $false
        try {
            & $act
        } catch {
            $threw = $true
            if ($_.Exception.Message -notlike $expect) {
                throw "threw '$($_.Exception.Message)', want like '$expect'"
            }
        }
        if (-not $threw) {
            throw 'did not throw'
        }
    }
}

$work = Join-Path ([IO.Path]::GetTempPath()) ('vp-face-pkg-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null
try {
    Check 'merged manifest records the YuNet model and licence once each, beside the exe, from faceModel, with sha256' {
        $entries = @($manifest.files | Where-Object { [string]$_.sourceRoot -eq 'faceModel' })
        if ($entries.Count -ne 2) {
            throw "want 2 faceModel entries, have $($entries.Count)"
        }
        $dest = @($entries | ForEach-Object { [string]$_.destination } | Sort-Object)
        if (($dest -join ',') -ne 'face_detection_yunet_2026may.onnx,LICENSE-YuNet.txt') {
            throw "destinations: $($dest -join ',')"
        }
        foreach ($e in $entries) {
            if (-not $e.PSObject.Properties['sha256'] -or ([string]$e.sha256).Length -ne 64) {
                throw "no sha256 on $($e.destination)"
            }
        }
        $model = @($entries | Where-Object { $_.destination -eq 'face_detection_yunet_2026may.onnx' })[0]
        if ($model.sha256 -ne 'EBAFCE4E3C118D6554634BE5C27AB333B4C047A9A8C3FAF1D7CF93101C22F0F0') {
            throw "model sha256 drifted: $($model.sha256)"
        }
        $lic = @($entries | Where-Object { $_.destination -eq 'LICENSE-YuNet.txt' })[0]
        if ($lic.sha256 -ne '7D2359DA81AE43A607F3803E55A78778AD07B51B044E6C2FBB2D17EA5F925D3A') {
            throw "licence sha256 drifted: $($lic.sha256)"
        }
    }

    Throws 'an empty face model source is refused naming VP_FACE_MODEL_DIR' '*VP_FACE_MODEL_DIR*' {
        Resolve-VpFaceModelRoot -FaceModelRoot '' -RepositoryRoot $repositoryRoot
    }
    Throws 'a whitespace-only face model source is refused naming VP_FACE_MODEL_DIR' '*VP_FACE_MODEL_DIR*' {
        Resolve-VpFaceModelRoot -FaceModelRoot '   ' -RepositoryRoot $repositoryRoot
    }
    Throws 'a source inside the repository is refused' '*outside the repository*' {
        Resolve-VpFaceModelRoot -FaceModelRoot (Join-Path $repositoryRoot 'models') -RepositoryRoot $repositoryRoot
    }
    Throws 'a missing source directory is refused' '*not found*' {
        Resolve-VpFaceModelRoot -FaceModelRoot (Join-Path $work 'absent') -RepositoryRoot $repositoryRoot
    }

    $bad = Join-Path $work 'bad-source'
    New-Item -ItemType Directory -Path $bad | Out-Null
    Set-Content -LiteralPath (Join-Path $bad 'face_detection_yunet_2026may.onnx') -Value 'not the model' -Encoding ASCII
    Set-Content -LiteralPath (Join-Path $bad 'LICENSE-YuNet.txt') -Value 'MIT' -Encoding ASCII
    Throws 'a source with the wrong model is refused before staging' '*hash mismatch*' {
        $only = [pscustomobject]@{
            files = @($manifest.files | Where-Object { [string]$_.sourceRoot -eq 'faceModel' })
        }
        Assert-VpManifestSourceHashes -Manifest $only -SourceRoots @{ faceModel = $bad }
    }

    # Build a synthetic external source outside the repo when VP_FACE_MODEL_DIR is not supplied (unless -RequireRealModel),
    # or verify against the real external YuNet model directory when supplied.
    $stageManifest = $manifest
    $sourceDir = $null
    if ($FaceModelRoot -and (Test-Path -LiteralPath $FaceModelRoot -PathType Container)) {
        Check 'the configured real YuNet source resolves and matches the manifest hashes' {
            $root = Resolve-VpFaceModelRoot -FaceModelRoot $FaceModelRoot -RepositoryRoot $repositoryRoot
            $only = [pscustomobject]@{
                files = @($manifest.files | Where-Object { [string]$_.sourceRoot -eq 'faceModel' })
            }
            Assert-VpManifestSourceHashes -Manifest $only -SourceRoots @{ faceModel = $root }
        }
        $sourceDir = $FaceModelRoot
    } elseif ($RequireRealModel) {
        $failures.Add('real model verification requested (-RequireRealModel) but VP_FACE_MODEL_DIR is absent')
    } else {
        $sourceDir = Join-Path $work 'fixture-source'
        New-Item -ItemType Directory -Path $sourceDir | Out-Null
        Set-Content -LiteralPath (Join-Path $sourceDir 'face_detection_yunet_2026may.onnx') -Value 'synthetic-yunet-fixture' -Encoding ASCII
        Set-Content -LiteralPath (Join-Path $sourceDir 'LICENSE-YuNet.txt') -Value 'MIT License (fixture)' -Encoding ASCII
        $stageManifest = ($manifest | ConvertTo-Json -Depth 12) | ConvertFrom-Json
        foreach ($fname in @('face_detection_yunet_2026may.onnx', 'LICENSE-YuNet.txt')) {
            $entry = @($stageManifest.files | Where-Object { $_.destination -eq $fname })[0]
            $entry.sha256 = (Get-FileHash -LiteralPath (Join-Path $sourceDir $fname) -Algorithm SHA256).Hash
        }
        Check 'an external fixture source outside the repo resolves and matches its manifest hashes' {
            $root = Resolve-VpFaceModelRoot -FaceModelRoot $sourceDir -RepositoryRoot $repositoryRoot
            $only = [pscustomobject]@{
                files = @($stageManifest.files | Where-Object { [string]$_.sourceRoot -eq 'faceModel' })
            }
            Assert-VpManifestSourceHashes -Manifest $only -SourceRoots @{ faceModel = $root }
        }
    }

    if ($sourceDir) {
        $stage = Join-Path $work 'stage'
        New-Item -ItemType Directory -Path $stage | Out-Null
        Copy-Item -LiteralPath (Join-Path $sourceDir 'face_detection_yunet_2026may.onnx') -Destination $stage
        Copy-Item -LiteralPath (Join-Path $sourceDir 'LICENSE-YuNet.txt') -Destination $stage

        Check 'a complete staged layout passes' {
            Assert-VpFaceModelStaged -StageRoot $stage -Manifest $stageManifest
        }

        Move-Item -LiteralPath (Join-Path $stage 'LICENSE-YuNet.txt') -Destination (Join-Path $work 'lic.txt')
        Throws 'a staged layout without the licence fails' '*LICENSE-YuNet.txt*' {
            Assert-VpFaceModelStaged -StageRoot $stage -Manifest $stageManifest
        }
        Set-Content -LiteralPath (Join-Path $stage 'LICENSE-YuNet.txt') -Value 'tampered-licence' -Encoding ASCII
        Throws 'a staged licence with another hash fails' '*hash mismatch*LICENSE-YuNet.txt*' {
            Assert-VpFaceModelStaged -StageRoot $stage -Manifest $stageManifest
        }
        Move-Item -LiteralPath (Join-Path $work 'lic.txt') -Destination (Join-Path $stage 'LICENSE-YuNet.txt') -Force

        Move-Item -LiteralPath (Join-Path $stage 'face_detection_yunet_2026may.onnx') -Destination (Join-Path $work 'm.onnx')
        Throws 'a staged layout without the model fails' '*face_detection_yunet_2026may.onnx*' {
            Assert-VpFaceModelStaged -StageRoot $stage -Manifest $stageManifest
        }
        Set-Content -LiteralPath (Join-Path $stage 'face_detection_yunet_2026may.onnx') -Value 'tampered' -Encoding ASCII
        Throws 'a staged model with another hash fails' '*does not match the manifest*' {
            Assert-VpFaceModelStaged -StageRoot $stage -Manifest $stageManifest
        }
    }
} finally {
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Host "face model packaging: $passed passed, $($failures.Count) failed"
if ($failures.Count -gt 0) { exit 1 }
exit 0
