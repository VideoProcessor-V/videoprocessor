# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
#
# W6 fix B13: packaging test for the app-local detector runtime (ONNX Runtime + DirectML, the
# subtitle model and their licences beside VideoProcessor.exe). CPU only; no build is needed, the
# inputs are the tracked 3rdparty/onnxruntime_directml and models/ files. Every DLL is only read,
# never loaded. It fails when the manifest drops an entry, and when a staged layout misses a DLL or
# the model, or carries a DLL with a wrong hash, a wrong architecture, no signature, a version below
# its floor or an unresolved import. It also checks that package_release.ps1 refuses cleanly,
# naming VP_FACE_MODEL_DIR, when the face model directory is not configured.
#   powershell -NoProfile -File tools/test_runtime_packaging_onnx.ps1 [-VcRedistPath <vc_redist.x64.exe>]
param([string]$VcRedistPath = $env:VP_VC_REDIST_X64)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$repositoryRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
. (Join-Path $repositoryRoot 'packaging\prerequisites\runtime-common.ps1')
. (Join-Path $PSScriptRoot 'runtime_packaging.ps1')
$manifest = Get-Content -LiteralPath (Join-Path $repositoryRoot 'packaging\release-manifest.json') -Raw | ConvertFrom-Json
$failures = New-Object System.Collections.Generic.List[string]
$passed = 0
function Check([string]$Name, [scriptblock]$Body) {
    try { & $Body; $script:passed++; Write-Host "PASS $Name" }
    catch { $script:failures.Add("$Name : $($_.Exception.Message)"); Write-Host "FAIL $Name : $($_.Exception.Message)" }
}
function Throws([string]$Name, [string]$Like, [scriptblock]$Action) {
    $expect = $Like; $act = $Action
    Check $Name {
        $threw = $false
        try { & $act } catch { $threw = $true; if ($_.Exception.Message -notlike $expect) { throw "threw '$($_.Exception.Message)', want like '$expect'" } }
        if (-not $threw) { throw 'did not throw' }
    }
}
# Expected layout (derived from the load path: GpuSubtitleDetector.cpp loads exeDir\onnxruntime.dll
# and exeDir\subtitle_text_detection.onnx; onnxruntime.dll delay-imports DirectML.dll).
$rootFiles = [ordered]@{
    'onnxruntime.dll' = '3rdparty/onnxruntime_directml/x64/onnxruntime.dll'
    'DirectML.dll' = '3rdparty/onnxruntime_directml/x64/DirectML.dll'
    'LICENSE-onnxruntime.txt' = '3rdparty/onnxruntime_directml/LICENSE.txt'
    'ThirdPartyNotices-onnxruntime.txt' = '3rdparty/onnxruntime_directml/ThirdPartyNotices.txt'
    'LICENSE-DirectML.txt' = '3rdparty/onnxruntime_directml/LICENSE-DirectML.txt'
    'ThirdPartyNotices-DirectML.txt' = '3rdparty/onnxruntime_directml/ThirdPartyNotices-DirectML.txt'
    'subtitle_text_detection.onnx' = 'models/subtitle_text_detection.onnx'
    'LICENSE-PP-OCRv3.txt' = 'models/LICENSE-PP-OCRv3.txt'
}
$hashed = @('onnxruntime.dll', 'DirectML.dll', 'subtitle_text_detection.onnx')
function Get-Entries {
    @($manifest.files | Where-Object { $rootFiles.Contains([string]$_.destination) })
}
# A manifest restricted to the detector entries (the rest of the release is not staged here).
function New-SubManifest([scriptblock]$Edit) {
    $copy = ($manifest | ConvertTo-Json -Depth 10) | ConvertFrom-Json
    $copy.files = @($copy.files | Where-Object { $rootFiles.Contains([string]$_.destination) })
    if ($Edit) { & $Edit $copy }
    return $copy
}
$work = Join-Path ([IO.Path]::GetTempPath()) ('vp-onnx-pkg-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null
$script:stageCount = 0
function New-Stage {
    $script:stageCount++
    $stage = Join-Path $work ('stage' + $script:stageCount)
    New-Item -ItemType Directory -Path $stage | Out-Null
    foreach ($name in $rootFiles.Keys) {
        Copy-Item -LiteralPath (Join-Path $repositoryRoot $rootFiles[$name]) -Destination (Join-Path $stage $name)
    }
    return $stage
}
function Set-Hash($Manifest, [string]$Destination, [string]$File) {
    ($Manifest.files | Where-Object { $_.destination -eq $Destination }).sha256 = (Get-FileHash -LiteralPath $File -Algorithm SHA256).Hash
}
try {
    Check 'manifest ships ONNX Runtime, DirectML, the subtitle model and their licences beside the exe from the tracked sources' {
        $entries = Get-Entries
        if ($entries.Count -ne $rootFiles.Count) { throw "want $($rootFiles.Count) root entries, have $($entries.Count)" }
        foreach ($e in $entries) {
            if ($e.sourceRoot -ne 'repository' -or $e.source -ne $rootFiles[[string]$e.destination]) { throw "wrong source for $($e.destination): $($e.sourceRoot)/$($e.source)" }
            $wantHash = $hashed -contains [string]$e.destination
            if ($wantHash -ne [bool]$e.PSObject.Properties['sha256']) { throw "sha256 presence wrong on $($e.destination)" }
        }
        if (@($manifest.files | Where-Object { [string]$_.destination -like '*onnxruntime_providers*' }).Count) { throw 'onnxruntime_providers_*.dll must not ship (not on the DirectML load path)' }
    }
    Check 'manifest ships every tracked file under shaders/ with zero missing shaders' {
        $repoShaders = @(Get-ChildItem -LiteralPath (Join-Path $repositoryRoot 'shaders') -File | ForEach-Object { "shaders/$($_.Name)" } | Sort-Object)
        $manifestShaders = @($manifest.files | Where-Object { [string]$_.destination -like 'shaders/*' } | ForEach-Object { [string]$_.destination } | Sort-Object)
        if ($repoShaders.Count -eq 0) { throw 'no shaders found in repository shaders/' }
        $missing = @($repoShaders | Where-Object { $manifestShaders -notcontains $_ })
        if ($missing.Count -gt 0) { throw "missing shaders in release-manifest.json: $($missing -join ', ')" }
    }
    Check 'thirdPartyRuntime declares ORT 1.24.0.0 -> DirectML and DirectML 1.15.4.0, each with a floor source' {
        $p = @($manifest.thirdPartyRuntime.files)
        if (($p.path -join '|') -ne 'onnxruntime.dll|DirectML.dll') { throw "paths: $($p.path -join '|')" }
        if ($p[0].minimumVersion -ne '1.24.0.0' -or $p[1].minimumVersion -ne '1.15.4.0') { throw 'floors drifted' }
        if ((@($p[0].dependsOn) -join '|') -ne 'DirectML.dll') { throw 'ORT must depend on DirectML.dll' }
        foreach ($x in $p) { if (-not $x.floorSource) { throw "no floorSource on $($x.path)" } }
    }
    Check 'manifest sha256 matches the tracked binaries' {
        foreach ($e in @(Get-Entries | Where-Object { $_.PSObject.Properties['sha256'] })) {
            $h = (Get-FileHash -LiteralPath (Join-Path $repositoryRoot $e.source) -Algorithm SHA256).Hash
            if ($h -ne $e.sha256) { throw "$($e.destination): $h vs $($e.sha256)" }
        }
    }
    Check 'the PE reader sees the ORT delay import of DirectML.dll' {
        $imports = Get-VpPeImports (Join-Path $repositoryRoot $rootFiles['onnxruntime.dll'])
        if ($imports -notcontains 'directml.dll' -or $imports -notcontains 'd3d12.dll') { throw "imports: $($imports -join ' ')" }
    }
    $sub = New-SubManifest
    Check 'a complete staged layout passes' {
        $s = New-Stage
        Assert-VpStagedHashes -StageRoot $s -Manifest $sub
        Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $sub
    }
    foreach ($name in @($rootFiles.Keys)) {
        $n = $name
        Throws "a staged layout without $n fails" "*$n*" {
            $s = New-Stage; Remove-Item -LiteralPath (Join-Path $s $n)
            Assert-VpStagedHashes -StageRoot $s -Manifest $sub
            Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $sub
        }
    }
    Throws 'a staged DirectML.dll with another hash fails' '*hash mismatch*DirectML.dll*' {
        $s = New-Stage; [IO.File]::AppendAllText((Join-Path $s 'DirectML.dll'), 'x')
        Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $sub
    }
    Throws 'a staged onnxruntime.dll with another hash fails' '*hash mismatch*onnxruntime.dll*' {
        $s = New-Stage; [IO.File]::AppendAllText((Join-Path $s 'onnxruntime.dll'), 'x')
        Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $sub
    }
    Throws 'a staged subtitle model with another hash fails' '*hash mismatch*subtitle_text_detection.onnx*' {
        $s = New-Stage; [IO.File]::AppendAllText((Join-Path $s 'subtitle_text_detection.onnx'), 'x')
        Assert-VpStagedHashes -StageRoot $s -Manifest $sub
    }
    Throws 'an x86 onnxruntime.dll fails the architecture check (hash re-recorded)' '*not x64*' {
        $s = New-Stage; $f = Join-Path $s 'onnxruntime.dll'
        $b = [IO.File]::ReadAllBytes($f); $o = [BitConverter]::ToInt32($b, 0x3c); $b[$o + 4] = 0x4c; $b[$o + 5] = 0x01
        [IO.File]::WriteAllBytes($f, $b)
        $m = New-SubManifest { param($x) }; Set-Hash $m 'onnxruntime.dll' $f
        Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $m
    }
    Throws 'an unsigned DirectML.dll fails the signature check (hash re-recorded)' '*valid Microsoft signature*DirectML.dll*' {
        $s = New-Stage; $f = Join-Path $s 'DirectML.dll'
        # Clear the certificate-table data directory (PE32+ optional header + 112 + 8 * 4).
        $b = [IO.File]::ReadAllBytes($f); $o = [BitConverter]::ToInt32($b, 0x3c) + 24 + 112 + 32
        for ($i = 0; $i -lt 8; $i++) { $b[$o + $i] = 0 }
        [IO.File]::WriteAllBytes($f, $b)
        $m = New-SubManifest { param($x) }; Set-Hash $m 'DirectML.dll' $f
        Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $m
    }
    Throws 'a DirectML.dll below its floor fails' '*below its floor*' {
        $s = New-Stage
        $m = New-SubManifest { param($x) ($x.thirdPartyRuntime.files | Where-Object { $_.path -eq 'DirectML.dll' }).minimumVersion = '99.0.0.0' }
        Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $m
    }
    Throws 'an import that is neither staged nor a system DLL fails the closure check' '*imports d3d12.dll*' {
        $s = New-Stage
        $m = New-SubManifest { param($x) $x.thirdPartyRuntime.systemImports = @('^api-ms-win-', '^(kernel32|advapi32|setupapi|dbghelp|dxgi)\.dll$') }
        Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $m
    }
    Throws 'the real delay-import table catches a missing DirectML.dll even without dependsOn' '*imports directml.dll*' {
        $s = New-Stage; $subdir = Join-Path $s 'lone'; New-Item -ItemType Directory -Path $subdir | Out-Null
        Copy-Item -LiteralPath (Join-Path $s 'onnxruntime.dll') -Destination $subdir
        $m = New-SubManifest { param($x)
            $ort = ($x.files | Where-Object { $_.destination -eq 'onnxruntime.dll' } | ConvertTo-Json | ConvertFrom-Json)
            $ort.destination = 'lone/onnxruntime.dll'; $x.files = @($x.files) + $ort
            $x.thirdPartyRuntime.files = @([pscustomobject]@{ path = 'lone/onnxruntime.dll'; minimumVersion = '1.24.0.0'; floorSource = 'test'; dependsOn = @() })
        }
        Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $m
    }
    Check 'package_release.ps1 refuses cleanly, naming VP_FACE_MODEL_DIR, when the face model directory is not configured' {
        if (-not $VcRedistPath) {
            $VcRedistPath = @(Get-ChildItem 'C:\Program Files\Microsoft Visual Studio\*\*\VC\Redist\MSVC\*\vc_redist.x64.exe' -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty FullName)
        }
        if (-not $VcRedistPath) { throw 'pass -VcRedistPath (official vc_redist.x64.exe); needed to reach the face-model check' }
        $saved = $env:VP_FACE_MODEL_DIR
        try {
            $env:VP_FACE_MODEL_DIR = $null
            $threw = $false
            $out = ''
            try {
                & (Join-Path $PSScriptRoot 'package_release.ps1') -VcRedistPath ([string]($VcRedistPath | Select-Object -First 1)) -DryRun | Out-Null
            } catch {
                $threw = $true
                $out = $_.Exception.Message
            }
        } finally { $env:VP_FACE_MODEL_DIR = $saved }
        if (-not $threw) { throw 'package_release.ps1 succeeded without a face model directory' }
        if ($out -notmatch 'VP_FACE_MODEL_DIR') { throw "refusal does not name VP_FACE_MODEL_DIR: $out" }
    }
} finally {
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host "onnx runtime packaging: $passed passed, $($failures.Count) failed"
if ($failures.Count -gt 0) { exit 1 }
exit 0
