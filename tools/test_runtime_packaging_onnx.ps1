# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
#
# W6 fix B13: packaging test for the app-local detector runtime (ONNX Runtime + DirectML, the
# subtitle model and their licences beside VideoProcessor.exe) and exact shader-tree filename matching.
# CPU only; no build is needed; inputs are the tracked 3rdparty/onnxruntime_directml, models/, and shaders/ files.
# Every DLL is only read, never loaded.
#   powershell -NoProfile -File tools/test_runtime_packaging_onnx.ps1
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

function Get-DetectorEntries {
    @($manifest.files | Where-Object { $rootFiles.Contains([string]$_.destination) })
}

function New-SubManifest([scriptblock]$Edit) {
    $copy = ($manifest | ConvertTo-Json -Depth 12) | ConvertFrom-Json
    $copy.files = @($copy.files | Where-Object { $rootFiles.Contains([string]$_.destination) })
    if ($Edit) {
        & $Edit $copy
    }
    return $copy
}

function New-FullManifestCopy([scriptblock]$Edit) {
    $copy = ($manifest | ConvertTo-Json -Depth 12) | ConvertFrom-Json
    if ($Edit) {
        & $Edit $copy
    }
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

function Set-Hash($TargetManifest, [string]$Destination, [string]$File) {
    $entry = @($TargetManifest.files | Where-Object { $_.destination -eq $Destination })[0]
    $entry.sha256 = (Get-FileHash -LiteralPath $File -Algorithm SHA256).Hash
}

try {
    Check 'merged manifest ships ONNX Runtime, DirectML, the subtitle model and their licences beside the exe from tracked sources' {
        $entries = Get-DetectorEntries
        if ($entries.Count -ne $rootFiles.Count) {
            throw "want $($rootFiles.Count) root entries, have $($entries.Count)"
        }
        foreach ($e in $entries) {
            if ($e.sourceRoot -ne 'repository' -or $e.source -ne $rootFiles[[string]$e.destination]) {
                throw "wrong source for $($e.destination): $($e.sourceRoot)/$($e.source)"
            }
            $wantHash = $hashed -contains [string]$e.destination
            if ($wantHash -ne [bool]$e.PSObject.Properties['sha256']) {
                throw "sha256 presence wrong on $($e.destination)"
            }
        }
        $providersShared = @($manifest.files | Where-Object { [string]$_.destination -match 'onnxruntime_providers_shared' })
        if ($providersShared.Count -ne 0) {
            throw 'onnxruntime_providers_shared.dll must not ship (unused)'
        }
    }

    Check 'merged manifest shader set matches 100% of tracked shaders/ filenames with zero extras or plugin duplicates' {
        Assert-VpExactShaderSet -RepositoryRoot $repositoryRoot -Manifest $manifest
    }

    Throws 'shader mutant: missing a tracked shader fails exact filename check' '*Missing=*vp_cam16_appearance.glsl*' {
        $m = New-FullManifestCopy {
            param($x)
            $x.files = @($x.files | Where-Object { [string]$_.destination -ne 'shaders/vp_cam16_appearance.glsl' })
        }
        Assert-VpExactShaderSet -RepositoryRoot $repositoryRoot -Manifest $m
    }

    Throws 'shader mutant: count-preserving substitution fails exact filename check (no count-only bypass)' '*Missing=*vp_cam16_appearance.glsl*Extra=*shaders/dummy.glsl*' {
        $m = New-FullManifestCopy {
            param($x)
            $kept = @($x.files | Where-Object { [string]$_.destination -ne 'shaders/vp_cam16_appearance.glsl' })
            $dummy = [pscustomobject]@{
                sourceRoot = 'repository'
                source = 'shaders/dummy.glsl'
                destination = 'shaders/dummy.glsl'
            }
            $x.files = $kept + $dummy
        }
        Assert-VpExactShaderSet -RepositoryRoot $repositoryRoot -Manifest $m
    }

    Throws 'shader mutant: duplicate shader under vprenderer/shaders/ fails' '*Duplicate plugin shader tree*' {
        $m = New-FullManifestCopy {
            param($x)
            $dup = [pscustomobject]@{
                sourceRoot = 'repository'
                source = 'shaders/NLS.glsl'
                destination = 'vprenderer/shaders/NLS.glsl'
            }
            $x.files = @($x.files) + $dup
        }
        Assert-VpExactShaderSet -RepositoryRoot $repositoryRoot -Manifest $m
    }

    Throws 'shader mutant: duplicate shader under vprenderer-beta/shaders/ fails' '*Duplicate plugin shader tree*' {
        $m = New-FullManifestCopy {
            param($x)
            $dup = [pscustomobject]@{
                sourceRoot = 'repository'
                source = 'shaders/NLS.glsl'
                destination = 'vprenderer-beta/shaders/NLS.glsl'
            }
            $x.files = @($x.files) + $dup
        }
        Assert-VpExactShaderSet -RepositoryRoot $repositoryRoot -Manifest $m
    }

    Throws 'shader mutant: mismatched source vs destination fails' '*does not match exact source*' {
        $m = New-FullManifestCopy {
            param($x)
            $entry = @($x.files | Where-Object { [string]$_.destination -eq 'shaders/vp_dm_pre_deband.glsl' })[0]
            $entry.source = 'shaders/vp_cam16_appearance.glsl'
        }
        Assert-VpExactShaderSet -RepositoryRoot $repositoryRoot -Manifest $m
    }

    $sub = New-SubManifest $null

    Check 'source files match the manifest hashes' {
        Assert-VpManifestSourceHashes -Manifest $sub -SourceRoots @{ repository = $repositoryRoot }
    }

    Check 'a complete staged layout passes hash, arch, floor, Microsoft signature and dependency closure' {
        $s = New-Stage
        Assert-VpStagedHashes -StageRoot $s -Manifest $sub
        Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $sub
    }

    Check 'onnx_runtime_packaging.ps1 runs standalone in a fresh runspace without pre-sourcing runtime-common.ps1' {
        $s = New-Stage
        $onnxScript = Join-Path $PSScriptRoot 'onnx_runtime_packaging.ps1'
        $ps = [powershell]::Create()
        try {
            $null = $ps.AddScript({
                param([string]$ScriptPath, [string]$StageDir, $SubManifest)
                $ErrorActionPreference = 'Stop'
                . $ScriptPath
                if (-not (Get-Command -Name 'Get-VpFileVersion' -ErrorAction SilentlyContinue)) {
                    throw 'Get-VpFileVersion was not loaded by onnx_runtime_packaging.ps1'
                }
                Assert-VpThirdPartyRuntime -StageRoot $StageDir -Manifest $SubManifest
                'STANDALONE-OK'
            }).AddArgument($onnxScript).AddArgument($s).AddArgument($sub)
            $res = $ps.Invoke()
            if ($ps.HadErrors) {
                $msg = ($ps.Streams.Error | ForEach-Object { $_.Exception.Message }) -join '; '
                throw "standalone runspace failed: $msg"
            }
            if (($res -join '') -ne 'STANDALONE-OK') {
                throw "unexpected standalone output: $($res -join '')"
            }
        } finally {
            $ps.Dispose()
        }
    }

    foreach ($missingName in $rootFiles.Keys) {
        $n = $missingName
        Throws "a staged layout without $n fails" "*$n*" {
            $s = New-Stage
            Remove-Item -LiteralPath (Join-Path $s $n)
            Assert-VpStagedHashes -StageRoot $s -Manifest $sub
            Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $sub
        }
    }

    Throws 'a staged DirectML.dll with another hash fails' '*hash mismatch*DirectML.dll*' {
        $s = New-Stage
        [IO.File]::AppendAllText((Join-Path $s 'DirectML.dll'), 'x')
        Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $sub
    }

    Throws 'a staged onnxruntime.dll with another hash fails' '*hash mismatch*onnxruntime.dll*' {
        $s = New-Stage
        [IO.File]::AppendAllText((Join-Path $s 'onnxruntime.dll'), 'x')
        Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $sub
    }

    Throws 'a staged subtitle model with another hash fails' '*hash mismatch*subtitle_text_detection.onnx*' {
        $s = New-Stage
        [IO.File]::AppendAllText((Join-Path $s 'subtitle_text_detection.onnx'), 'x')
        Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $sub
    }

    Throws 'subtitle_text_detection.onnx without manifest sha256 fails' '*subtitle_text_detection.onnx needs exactly one manifest file entry with a sha256*' {
        $s = New-Stage
        $m = New-SubManifest {
            param($x)
            $entry = @($x.files | Where-Object { $_.destination -eq 'subtitle_text_detection.onnx' })[0]
            $entry.PSObject.Properties.Remove('sha256')
        }
        Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $m
    }

    foreach ($dllName in @('onnxruntime.dll', 'DirectML.dll')) {
        $targetDll = $dllName
        Throws "an x86 $targetDll fails the architecture check (hash re-recorded)" '*not x64*' {
            $s = New-Stage
            $f = Join-Path $s $targetDll
            $b = [IO.File]::ReadAllBytes($f)
            $o = [BitConverter]::ToInt32($b, 0x3c)
            $b[$o + 4] = 0x4c
            $b[$o + 5] = 0x01
            [IO.File]::WriteAllBytes($f, $b)
            $m = New-SubManifest $null
            Set-Hash $m $targetDll $f
            Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $m
        }

        Throws "an unsigned $targetDll fails the signature check (hash re-recorded)" "*valid Microsoft signature*$targetDll*" {
            $s = New-Stage
            $f = Join-Path $s $targetDll
            $b = [IO.File]::ReadAllBytes($f)
            $o = [BitConverter]::ToInt32($b, 0x3c) + 24 + 112 + 32
            for ($i = 0; $i -lt 8; $i++) {
                $b[$o + $i] = 0
            }
            [IO.File]::WriteAllBytes($f, $b)
            $m = New-SubManifest $null
            Set-Hash $m $targetDll $f
            Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $m
        }

        Throws "a $targetDll below its version floor fails" '*below its floor*' {
            $s = New-Stage
            $m = New-SubManifest {
                param($x)
                $lib = @($x.thirdPartyRuntime.files | Where-Object { $_.path -eq $targetDll })[0]
                $lib.minimumVersion = '99.0.0.0'
            }
            Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $m
        }
    }

    Throws 'an import that is neither staged nor a system DLL fails the closure check' '*imports d3d12.dll*' {
        $s = New-Stage
        $m = New-SubManifest {
            param($x)
            $x.thirdPartyRuntime.systemImports = @(
                '^api-ms-win-[a-z0-9-]+\.dll$',
                '^(kernel32|advapi32|setupapi|dbghelp|dxgi)\.dll$'
            )
        }
        Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $m
    }

    Throws 'a staged DLL not declared in thirdPartyRuntime fails closure check' '*staged but not in thirdPartyRuntime*' {
        $s = New-Stage
        Set-Content -LiteralPath (Join-Path $s 'd3d12.dll') -Value 'unlisted-local-dll' -Encoding ASCII
        Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $sub
    }

    Throws 'missing app-local VC runtime DLL fails when -RequireAppLocalVcRuntime is set' '*imports VC runtime*missing*' {
        $s = New-Stage
        Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $sub -RequireAppLocalVcRuntime
    }

    Throws 'the real delay-import table catches a missing DirectML.dll even without dependsOn' '*imports directml.dll*' {
        $s = New-Stage
        $subdir = Join-Path $s 'lone'
        New-Item -ItemType Directory -Path $subdir | Out-Null
        Copy-Item -LiteralPath (Join-Path $s 'onnxruntime.dll') -Destination $subdir
        $m = New-SubManifest {
            param($x)
            $ort = ($x.files | Where-Object { $_.destination -eq 'onnxruntime.dll' } | ConvertTo-Json | ConvertFrom-Json)
            $ort.destination = 'lone/onnxruntime.dll'
            $x.files = @($x.files) + $ort
            $x.thirdPartyRuntime.files = @(
                [pscustomobject]@{
                    path = 'lone/onnxruntime.dll'
                    minimumVersion = '1.24.0.0'
                    floorSource = 'test'
                    dependsOn = @()
                }
            )
        }
        Assert-VpThirdPartyRuntime -StageRoot $s -Manifest $m
    }
} finally {
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Host "onnx runtime packaging: $passed passed, $($failures.Count) failed"
if ($failures.Count -gt 0) { exit 1 }
exit 0
