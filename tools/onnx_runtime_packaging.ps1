# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
#
# W6 fix B13 (VP-V-owned packaging verifier; zero edits to Bill's tools/runtime_packaging.ps1):
# App-local third-party detector runtime (ONNX Runtime + DirectML + subtitle model), overlay manifest
# merge, and exact shader-tree filename verification (no count-only bypass, no substring false positives).
# Tested by tools/test_runtime_packaging_onnx.ps1.

if (-not (Get-Command -Name 'Get-VpFileVersion' -ErrorAction SilentlyContinue)) {
    $runtimeCommon = Join-Path $PSScriptRoot '..\packaging\prerequisites\runtime-common.ps1'
    if (Test-Path -LiteralPath $runtimeCommon -PathType Leaf) {
        . $runtimeCommon
    } else {
        function Get-VpFileVersion {
            param([Parameter(Mandatory = $true)][string]$FilePath)
            $info = [Diagnostics.FileVersionInfo]::GetVersionInfo($FilePath)
            return [version]::new($info.FileMajorPart, $info.FileMinorPart, $info.FileBuildPart, $info.FilePrivatePart)
        }
    }
}

$script:VpDetectorRuntimeFiles = @(
    'onnxruntime.dll',
    'DirectML.dll',
    'LICENSE-onnxruntime.txt',
    'ThirdPartyNotices-onnxruntime.txt',
    'LICENSE-DirectML.txt',
    'ThirdPartyNotices-DirectML.txt',
    'subtitle_text_detection.onnx',
    'LICENSE-PP-OCRv3.txt'
)

# Merge Bill's packaging/release-manifest.json with VP-V's packaging/vpv-release-overlay.json in memory.
function Get-VpMergedReleaseManifest {
    param(
        [Parameter(Mandatory = $true)][string]$RepositoryRoot,
        [string]$BaseManifestPath,
        [string]$OverlayManifestPath
    )
    if (-not $BaseManifestPath) {
        $BaseManifestPath = Join-Path $RepositoryRoot 'packaging\release-manifest.json'
    }
    if (-not $OverlayManifestPath) {
        $OverlayManifestPath = Join-Path $RepositoryRoot 'packaging\vpv-release-overlay.json'
    }
    $base = Get-Content -LiteralPath $BaseManifestPath -Raw | ConvertFrom-Json
    $overlay = Get-Content -LiteralPath $OverlayManifestPath -Raw | ConvertFrom-Json
    $seen = @{}
    $mergedFiles = New-Object System.Collections.Generic.List[object]
    foreach ($entry in @($base.files)) {
        $dest = ([string]$entry.destination).Replace('\', '/')
        if ($seen.ContainsKey($dest)) {
            throw "Duplicate destination in base release manifest: $dest"
        }
        $seen[$dest] = $true
        $mergedFiles.Add($entry)
    }
    foreach ($entry in @($overlay.files)) {
        $dest = ([string]$entry.destination).Replace('\', '/')
        if ($seen.ContainsKey($dest)) {
            throw "Duplicate destination in VP-V release overlay: $dest"
        }
        $seen[$dest] = $true
        $mergedFiles.Add($entry)
    }
    $merged = ($base | ConvertTo-Json -Depth 12) | ConvertFrom-Json
    $merged | Add-Member -MemberType NoteProperty -Name 'files' -Value (@($mergedFiles.ToArray())) -Force
    if ($overlay.PSObject.Properties['thirdPartyRuntime']) {
        $merged | Add-Member -MemberType NoteProperty -Name 'thirdPartyRuntime' -Value $overlay.thirdPartyRuntime -Force
    }
    return $merged
}

# Import and delay-import DLL names of an x64 PE32+ image, lower case. Inspects file bytes only.
function Get-VpPeImports {
    param([Parameter(Mandatory = $true)][string]$FilePath)
    $bytes = [IO.File]::ReadAllBytes($FilePath)
    if ($bytes.Length -lt 0x40 -or [BitConverter]::ToUInt16($bytes, 0) -ne 0x5a4d) {
        throw "Not a PE file: $FilePath"
    }
    $pe = [BitConverter]::ToInt32($bytes, 0x3c)
    if ($pe -lt 0 -or $pe + 24 -gt $bytes.Length -or [BitConverter]::ToUInt32($bytes, $pe) -ne 0x4550) {
        throw "Invalid PE signature: $FilePath"
    }
    if ([BitConverter]::ToUInt16($bytes, $pe + 4) -ne 0x8664) {
        throw "Release binary is not x64: $FilePath"
    }
    $sectionCount = [BitConverter]::ToUInt16($bytes, $pe + 6)
    $optionalSize = [BitConverter]::ToUInt16($bytes, $pe + 20)
    $optional = $pe + 24
    if ($optional + 112 -gt $bytes.Length -or [BitConverter]::ToUInt16($bytes, $optional) -ne 0x20b) {
        throw "Not a PE32+ image: $FilePath"
    }
    $dirCount = [BitConverter]::ToUInt32($bytes, $optional + 108)
    $sections = @(for ($i = 0; $i -lt $sectionCount; $i++) {
        $at = $optional + $optionalSize + 40 * $i
        [pscustomobject]@{
            Va = [BitConverter]::ToUInt32($bytes, $at + 12)
            RawSize = [BitConverter]::ToUInt32($bytes, $at + 16)
            VirtualSize = [BitConverter]::ToUInt32($bytes, $at + 8)
            Raw = [BitConverter]::ToUInt32($bytes, $at + 20)
        }
    })
    $toOffset = {
        param([uint32]$Rva)
        foreach ($section in $sections) {
            $span = [Math]::Max($section.VirtualSize, $section.RawSize)
            if ($Rva -ge $section.Va -and $Rva -lt ($section.Va + $span)) {
                $delta = $Rva - $section.Va
                if ($delta -ge $section.RawSize) {
                    throw "RVA 0x$('{0:x}' -f $Rva) falls past section raw data: $FilePath"
                }
                return [int]($delta + $section.Raw)
            }
        }
        throw "RVA 0x$('{0:x}' -f $Rva) is outside every section: $FilePath"
    }
    $readName = {
        param([int]$Offset)
        $end = [Array]::IndexOf($bytes, [byte]0, $Offset)
        if ($end -lt $Offset) {
            throw "Unterminated import name at offset ${Offset}: $FilePath"
        }
        [Text.Encoding]::ASCII.GetString($bytes, $Offset, $end - $Offset).ToLowerInvariant()
    }
    $names = @()
    # Data directory 1 = imports (20-byte descriptors, name RVA at +12);
    # Data directory 13 = delay imports (32-byte descriptors, name RVA at +4).
    foreach ($directory in @(@{ Index = 1; Stride = 20; Name = 12 }, @{ Index = 13; Stride = 32; Name = 4 })) {
        if ($directory.Index -ge $dirCount) { continue }
        $dirOffset = $optional + 112 + 8 * $directory.Index
        if ($dirOffset + 8 -gt $bytes.Length) { continue }
        $rva = [BitConverter]::ToUInt32($bytes, $dirOffset)
        if ($rva -eq 0) { continue }
        $at = & $toOffset $rva
        while ($true) {
            $nameRva = [BitConverter]::ToUInt32($bytes, $at + $directory.Name)
            if ($nameRva -eq 0) { break }
            $names += & $readName (& $toOffset $nameRva)
            $at += $directory.Stride
        }
    }
    return @($names | Sort-Object -Unique)
}

# Every manifest file entry that records a sha256 must be staged at exactly that hash.
function Assert-VpStagedHashes {
    param(
        [Parameter(Mandatory = $true)][string]$StageRoot,
        [Parameter(Mandatory = $true)]$Manifest
    )
    foreach ($entry in @($Manifest.files)) {
        if (-not $entry.PSObject.Properties['sha256']) { continue }
        $relative = ([string]$entry.destination).Replace('/', '\')
        $path = Join-Path $StageRoot $relative
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
            throw "Release file missing from the staged layout: $relative"
        }
        $hash = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash
        if ($hash -ne ([string]$entry.sha256).ToUpperInvariant()) {
            throw "Staged hash mismatch for ${relative}: $hash, manifest records $($entry.sha256)"
        }
    }
}

# Verify ONNX Runtime, DirectML, their licences/notices, and the subtitle model beside VideoProcessor.exe.
# Pass -RequireAppLocalVcRuntime after app-local VC runtime staging so imported VC DLLs must exist in StageRoot.
function Assert-VpThirdPartyRuntime {
    param(
        [Parameter(Mandatory = $true)][string]$StageRoot,
        [Parameter(Mandatory = $true)]$Manifest,
        [switch]$RequireAppLocalVcRuntime
    )
    foreach ($name in $script:VpDetectorRuntimeFiles) {
        $file = Join-Path $StageRoot $name
        if (-not (Test-Path -LiteralPath $file -PathType Leaf) -or (Get-Item -LiteralPath $file).Length -le 0) {
            throw "Detector runtime file missing or empty beside the exe: $name"
        }
    }
    # Require explicit sha256 on subtitle_text_detection.onnx and verify it in StageRoot (B13 audit MEDIUM-3).
    $subEntry = @($Manifest.files | Where-Object { ([string]$_.destination).Replace('/', '\') -eq 'subtitle_text_detection.onnx' })
    if ($subEntry.Count -ne 1 -or -not $subEntry[0].PSObject.Properties['sha256']) {
        throw 'App-local model subtitle_text_detection.onnx needs exactly one manifest file entry with a sha256.'
    }
    $subHash = (Get-FileHash -LiteralPath (Join-Path $StageRoot 'subtitle_text_detection.onnx') -Algorithm SHA256).Hash
    if ($subHash -ne ([string]$subEntry[0].sha256).ToUpperInvariant()) {
        throw "App-local runtime hash mismatch for subtitle_text_detection.onnx: $subHash, manifest records $($subEntry[0].sha256)"
    }
    if (-not $Manifest.PSObject.Properties['thirdPartyRuntime'] -or -not @($Manifest.thirdPartyRuntime.files).Count) {
        throw 'The release manifest must declare thirdPartyRuntime.files (onnxruntime.dll, DirectML.dll).'
    }
    $policy = $Manifest.thirdPartyRuntime
    $declared = @($policy.files | ForEach-Object { ([string]$_.path).ToLowerInvariant() })
    $vcRuntime = '^(msvcp140.*|vcruntime140.*|concrt140|vccorlib140|mfc140u|vcomp140)\.dll$'
    foreach ($library in @($policy.files)) {
        $relative = ([string]$library.path).Replace('/', '\')
        $path = Join-Path $StageRoot $relative
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
            throw "App-local runtime missing from the staged layout: $relative"
        }
        $entry = @($Manifest.files | Where-Object { ([string]$_.destination).Replace('/', '\') -eq $relative })
        if ($entry.Count -ne 1 -or -not $entry[0].PSObject.Properties['sha256']) {
            throw "App-local runtime $relative needs exactly one manifest file entry with a sha256."
        }
        $hash = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash
        if ($hash -ne ([string]$entry[0].sha256).ToUpperInvariant()) {
            throw "App-local runtime hash mismatch for ${relative}: $hash, manifest records $($entry[0].sha256)"
        }
        $imports = Get-VpPeImports $path
        $version = Get-VpFileVersion $path
        if ($version -lt [version]$library.minimumVersion) {
            throw "App-local runtime $relative version $version is below its floor $($library.minimumVersion) ($($library.floorSource))"
        }
        $signature = Get-AuthenticodeSignature -LiteralPath $path
        if ($signature.Status -ne 'Valid' -or -not $signature.SignerCertificate -or
            $signature.SignerCertificate.Subject -notmatch '(^|, )O=Microsoft Corporation(,|$)') {
            throw "App-local runtime must have a valid Microsoft signature: $relative ($($signature.Status))"
        }
        $directory = Split-Path -Parent $path
        foreach ($dependency in @($library.dependsOn)) {
            if (-not $dependency) { continue }
            if ($declared -notcontains ([string]$dependency).ToLowerInvariant() -or
                -not (Test-Path -LiteralPath (Join-Path $directory $dependency) -PathType Leaf)) {
                throw "Dependency closure: $relative needs $dependency staged beside it"
            }
        }
        foreach ($import in $imports) {
            $localPath = Join-Path $directory $import
            $stagedLocal = Test-Path -LiteralPath $localPath -PathType Leaf
            if ($stagedLocal) {
                if ($declared -notcontains $import -and $import -notmatch $vcRuntime) {
                    throw "Dependency closure: $relative imports $import, which is staged but not in thirdPartyRuntime"
                }
                continue
            }
            if ($import -match $vcRuntime) {
                if ($RequireAppLocalVcRuntime) {
                    throw "Dependency closure: $relative imports VC runtime $import, which is missing from staged app-local directory $directory"
                }
                continue
            }
            if (@($policy.systemImports | Where-Object { $import -match $_ }).Count) { continue }
            throw "Dependency closure: $relative imports $import, which is neither staged beside it nor a declared system import"
        }
    }
}

# Exact shader-tree filename set verification (B13 audit HIGH-2):
# Compares the exact sorted set of tracked shaders/ paths against the manifest (rejecting substitutions,
# missing files, extra files, source/destination mismatches, and duplicate trees under vprenderer/ or vprenderer-beta/).
function Assert-VpExactShaderSet {
    param(
        [Parameter(Mandatory = $true)][string]$RepositoryRoot,
        [Parameter(Mandatory = $true)]$Manifest,
        [string[]]$ExpectedShaderPaths
    )
    if (-not $ExpectedShaderPaths) {
        $gitOutput = @()
        $gitCmd = Get-Command git -ErrorAction SilentlyContinue
        if ($gitCmd -and (Test-Path -LiteralPath (Join-Path $RepositoryRoot '.git'))) {
            $gitOutput = @(& git -C $RepositoryRoot ls-files shaders 2>$null | Where-Object { $_ })
        }
        if ($gitOutput.Count -gt 0) {
            $ExpectedShaderPaths = @($gitOutput | ForEach-Object { ([string]$_).Replace('\', '/') })
        } else {
            $shaderRoot = [IO.Path]::GetFullPath((Join-Path $RepositoryRoot 'shaders')).TrimEnd('\')
            $ExpectedShaderPaths = @(
                Get-ChildItem -LiteralPath $shaderRoot -Recurse -File | ForEach-Object {
                    'shaders/' + $_.FullName.Substring($shaderRoot.Length + 1).Replace('\', '/')
                }
            )
        }
    }
    $expectedSet = @{}
    foreach ($p in @($ExpectedShaderPaths)) {
        $norm = ([string]$p).Replace('\', '/')
        $expectedSet[$norm] = $true
    }
    if ($expectedSet.Count -eq 0) {
        throw 'Repository shader set is empty; refusing to validate an empty shader tree.'
    }

    $duplicatePluginShaders = @(
        $Manifest.files | Where-Object {
            $d = ([string]$_.destination).Replace('\', '/')
            $d.StartsWith('vprenderer/shaders/', [StringComparison]::OrdinalIgnoreCase) -or
            $d.StartsWith('vprenderer-beta/shaders/', [StringComparison]::OrdinalIgnoreCase)
        }
    )
    if ($duplicatePluginShaders.Count -gt 0) {
        $badPaths = @($duplicatePluginShaders | ForEach-Object { [string]$_.destination }) -join ', '
        throw "Duplicate plugin shader tree is prohibited (must ship only under shaders/): $badPaths"
    }

    $shaderEntries = @(
        $Manifest.files | Where-Object {
            ([string]$_.destination).Replace('\', '/').StartsWith('shaders/', [StringComparison]::OrdinalIgnoreCase)
        }
    )
    $manifestSet = @{}
    foreach ($entry in $shaderEntries) {
        $dest = ([string]$entry.destination).Replace('\', '/')
        $src = ([string]$entry.source).Replace('\', '/')
        if ([string]$entry.sourceRoot -ne 'repository') {
            throw "Shader manifest entry $dest must use sourceRoot 'repository' (found '$($entry.sourceRoot)')"
        }
        if ($src -cne $dest) {
            throw "Shader manifest entry destination $dest does not match exact source $src"
        }
        if ($manifestSet.ContainsKey($dest)) {
            throw "Duplicate shader manifest entry: $dest"
        }
        $manifestSet[$dest] = $true
    }

    $missing = @($expectedSet.Keys | Where-Object { -not $manifestSet.ContainsKey($_) } | Sort-Object)
    $extra = @($manifestSet.Keys | Where-Object { -not $expectedSet.ContainsKey($_) } | Sort-Object)
    if ($missing.Count -gt 0 -or $extra.Count -gt 0) {
        throw "Shader manifest filename set mismatch. Missing=[$($missing -join ', ')] Extra=[$($extra -join ', ')]"
    }
}
