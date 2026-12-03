# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
#
# The face.mask detector model (YuNet, OpenCV Zoo, MIT) is PACKAGED, never committed (owner decision 2026-11-29).
# Packaging copies face_detection_yunet_2026may.onnx and LICENSE-YuNet.txt beside VideoProcessor.exe from a
# CONFIGURED directory (-FaceModelRoot or VP_FACE_MODEL_DIR), never from inside the repository, and verifies the
# sha256 values recorded in packaging/vpv-release-overlay.json.
# Tested by tools/test_face_model_packaging.ps1.

$script:VpFaceModelFiles = @('face_detection_yunet_2026may.onnx', 'LICENSE-YuNet.txt')

function Resolve-VpFaceModelRoot {
    param(
        [string]$FaceModelRoot,
        [Parameter(Mandatory = $true)][string]$RepositoryRoot
    )
    if ([string]::IsNullOrWhiteSpace($FaceModelRoot)) {
        throw 'Pass -FaceModelRoot (or set VP_FACE_MODEL_DIR) to the directory that holds face_detection_yunet_2026may.onnx and LICENSE-YuNet.txt. The face model is packaged, never committed.'
    }
    $resolved = [IO.Path]::GetFullPath($FaceModelRoot.Trim()).TrimEnd('\')
    $repo = [IO.Path]::GetFullPath($RepositoryRoot).TrimEnd('\')
    if ($resolved -eq $repo -or $resolved.StartsWith($repo + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw "The face model source must be outside the repository (it is packaged, never committed): $resolved"
    }
    if (-not (Test-Path -LiteralPath $resolved -PathType Container)) {
        throw "Face model directory not found: $resolved"
    }
    $item = Get-Item -LiteralPath $resolved -Force
    if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) {
        $targets = @($item.Target)
        foreach ($target in $targets) {
            if ([string]::IsNullOrWhiteSpace($target)) {
                throw "Refusing reparse-point face model directory with unresolved target: $resolved"
            }
            $targetFull = [IO.Path]::GetFullPath($target).TrimEnd('\')
            if ($targetFull -eq $repo -or $targetFull.StartsWith($repo + '\', [StringComparison]::OrdinalIgnoreCase)) {
                throw "The face model source must be outside the repository (reparse point resolves inside repo): $resolved -> $targetFull"
            }
        }
    }
    return $resolved
}

# Every manifest entry that carries "sha256" must match its source file before anything is staged.
function Assert-VpManifestSourceHashes {
    param(
        [Parameter(Mandatory = $true)]$Manifest,
        [Parameter(Mandatory = $true)][hashtable]$SourceRoots
    )
    foreach ($entry in @($Manifest.files)) {
        if (-not $entry.PSObject.Properties['sha256']) { continue }
        $rootKey = [string]$entry.sourceRoot
        if (-not $SourceRoots.ContainsKey($rootKey)) {
            throw "Unknown source root '$rootKey' for $($entry.destination)"
        }
        $source = [IO.Path]::GetFullPath((Join-Path $SourceRoots[$rootKey] ([string]$entry.source)))
        if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
            throw "Required release source is missing: $source"
        }
        $hash = (Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash
        if ($hash -ne ([string]$entry.sha256).ToUpperInvariant()) {
            throw "Release source hash mismatch for $($entry.destination): $hash, manifest records $($entry.sha256)"
        }
    }
}

# The staged layout must hold both the YuNet model and its licence beside the exe, each at its recorded sha256.
function Assert-VpFaceModelStaged {
    param(
        [Parameter(Mandatory = $true)][string]$StageRoot,
        [Parameter(Mandatory = $true)]$Manifest
    )
    foreach ($name in $script:VpFaceModelFiles) {
        $path = Join-Path $StageRoot $name
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
            throw "Face model file missing from the staged layout: $name"
        }
        if ((Get-Item -LiteralPath $path).Length -le 0) {
            throw "Face model file is empty in the staged layout: $name"
        }
        $entries = @($Manifest.files | Where-Object { [string]$_.destination -eq $name })
        if ($entries.Count -ne 1 -or -not $entries[0].PSObject.Properties['sha256']) {
            throw "The release manifest must record $name once, with its sha256."
        }
        $hash = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash
        if ($hash -ne ([string]$entries[0].sha256).ToUpperInvariant()) {
            throw "Staged face model hash mismatch for ${name}: $hash does not match the manifest ($($entries[0].sha256))"
        }
    }
}
