# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
#
# Runs OriginalPathwayMatrixTests against a writable mirror of Visual Studio's
# Extensions\TestPlatform directory.
#
# Why: unmodified upstream renderer DLLs resolve screenshots\ and shaders\
# relative to GetModuleFileNameW(nullptr) (testhost.exe's directory). Running
# directly from Program Files hits Win32 ACCESS_DENIED (5) without elevation.
# Mirroring TestPlatform once into a writable temp folder lets testhost.exe
# stage temporary shaders\ and screenshots\ cleanly with zero elevation and
# zero edits to upstream code.
#
# Usage:
#   powershell -NoProfile -File tools\run_original_pathway_matrix.ps1 `
#       -BillRendererDll <path-to-upstream-VPRenderer.dll> [-TestDll <path>] `
#       [-TestCaseFilter <filter>] [-StageDir <dir>] [-TrxPath <path>] [-Adapter <name>]
param(
    [string]$TestDll = (Join-Path $PSScriptRoot '..\x64\Release\tests-beta\VideoProcessor-TestBeta.dll'),
    [string]$BillRendererDll = $env:VP_TEST_BILL_RENDERER_DLL,
    [string]$TestCaseFilter = 'FullyQualifiedName~OriginalPathwayMatrixTests',
    [string]$StageDir = (Join-Path $env:TEMP 'vpv-writable-testplatform'),
    [string]$TrxPath = (Join-Path $PSScriptRoot '..\x64\Release\tests-beta\TestResults\original-pathway-matrix.trx'),
    [string]$Adapter = $env:VP_TEST_ADAPTER
)

$ErrorActionPreference = 'Stop'

function Resolve-TestPlatformDir {
    $candidates = New-Object System.Collections.Generic.List[string]

    $vswhereCandidates = @()
    if (${env:ProgramFiles(x86)}) {
        $vswhereCandidates += (Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe')
    }
    if ($env:ProgramFiles) {
        $vswhereCandidates += (Join-Path $env:ProgramFiles 'Microsoft Visual Studio\Installer\vswhere.exe')
    }

    foreach ($vswhere in $vswhereCandidates) {
        if (-not (Test-Path -LiteralPath $vswhere -PathType Leaf)) {
            continue
        }
        $installPaths = @(& $vswhere -all -prerelease -products * -sort -property installationPath)
        if ($LASTEXITCODE -eq 0) {
            foreach ($install in $installPaths) {
                if (-not [string]::IsNullOrWhiteSpace($install)) {
                    $candidates.Add((Join-Path $install.Trim() 'Common7\IDE\Extensions\TestPlatform'))
                }
            }
        }
    }

    $roots = @()
    if ($env:ProgramFiles) { $roots += $env:ProgramFiles }
    if (${env:ProgramFiles(x86)}) { $roots += ${env:ProgramFiles(x86)} }

    foreach ($root in $roots) {
        foreach ($ver in @('18', '2022')) {
            foreach ($edition in @('Enterprise', 'Professional', 'Community', 'BuildTools', 'Preview')) {
                $rel = "Microsoft Visual Studio\$ver\$edition\Common7\IDE\Extensions\TestPlatform"
                $candidates.Add((Join-Path $root $rel))
            }
        }
    }

    $seen = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($dir in $candidates) {
        if (-not $seen.Add($dir)) {
            continue
        }
        $vstest = Join-Path $dir 'vstest.console.exe'
        $testhost = Join-Path $dir 'testhost.exe'
        if ((Test-Path -LiteralPath $vstest -PathType Leaf) -and (Test-Path -LiteralPath $testhost -PathType Leaf)) {
            return (Resolve-Path -LiteralPath $dir).Path
        }
    }

    throw 'Unable to locate Visual Studio Extensions\TestPlatform containing both vstest.console.exe and testhost.exe.'
}

function Test-SameFileMetadata {
    param(
        [string]$SourcePath,
        [string]$DestPath
    )
    if (-not (Test-Path -LiteralPath $DestPath -PathType Leaf)) {
        return $false
    }
    $srcItem = Get-Item -LiteralPath $SourcePath
    $dstItem = Get-Item -LiteralPath $DestPath
    return ($srcItem.LastWriteTimeUtc -eq $dstItem.LastWriteTimeUtc) -and ($srcItem.Length -eq $dstItem.Length)
}

function Remove-TransientStageDirs {
    param([string]$RootDir)
    foreach ($sub in @('screenshots', 'shaders')) {
        $subPath = Join-Path $RootDir $sub
        if (Test-Path -LiteralPath $subPath) {
            Remove-Item -LiteralPath $subPath -Recurse -Force
        }
    }
}

if ([string]::IsNullOrWhiteSpace($BillRendererDll)) {
    throw 'BillRendererDll is required: pass -BillRendererDll <path> or set VP_TEST_BILL_RENDERER_DLL.'
}
if (-not (Test-Path -LiteralPath $BillRendererDll -PathType Leaf)) {
    throw "BillRendererDll not found on disk: $BillRendererDll"
}
$BillRendererDll = (Resolve-Path -LiteralPath $BillRendererDll).Path

if ([string]::IsNullOrWhiteSpace($TestDll) -or -not (Test-Path -LiteralPath $TestDll -PathType Leaf)) {
    throw "TestDll not found on disk: $TestDll"
}
$TestDll = (Resolve-Path -LiteralPath $TestDll).Path

if ([string]::IsNullOrWhiteSpace($StageDir)) {
    throw 'StageDir must not be empty.'
}
$StageDir = [System.IO.Path]::GetFullPath($StageDir)

if ([string]::IsNullOrWhiteSpace($TrxPath)) {
    throw 'TrxPath must not be empty.'
}
$TrxPath = [System.IO.Path]::GetFullPath($TrxPath)
$trxParent = Split-Path -Parent $TrxPath
if (-not [string]::IsNullOrWhiteSpace($trxParent)) {
    New-Item -ItemType Directory -Force -Path $trxParent | Out-Null
}

$src = Resolve-TestPlatformDir
$srcNorm = $src.TrimEnd('\')
$stageNorm = $StageDir.TrimEnd('\')
if ([System.StringComparer]::OrdinalIgnoreCase.Equals($srcNorm, $stageNorm)) {
    throw "StageDir must not be the same directory as Visual Studio TestPlatform: $StageDir"
}

$srcVstest = Join-Path $src 'vstest.console.exe'
$dstVstest = Join-Path $StageDir 'vstest.console.exe'
$srcTesthost = Join-Path $src 'testhost.exe'
$dstTesthost = Join-Path $StageDir 'testhost.exe'

$mirrorUpToDate = (Test-SameFileMetadata -SourcePath $srcVstest -DestPath $dstVstest) -and
                  (Test-SameFileMetadata -SourcePath $srcTesthost -DestPath $dstTesthost)

if (-not $mirrorUpToDate) {
    New-Item -ItemType Directory -Force -Path $StageDir | Out-Null
    $robocopyOut = & robocopy.exe $src $StageDir /MIR /NFL /NDL /NJH /NJS /NP
    $robocopyExit = $LASTEXITCODE
    if ($null -eq $robocopyExit -or $robocopyExit -lt 0 -or $robocopyExit -gt 7) {
        $detail = ($robocopyOut | Out-String).Trim()
        throw "robocopy failed mirroring TestPlatform ($src -> $StageDir) with exit code ${robocopyExit}: $detail"
    }
    if (-not (Test-Path -LiteralPath $dstVstest -PathType Leaf) -or -not (Test-Path -LiteralPath $dstTesthost -PathType Leaf)) {
        throw "Staged TestPlatform mirror is incomplete at $StageDir (missing vstest.console.exe or testhost.exe)."
    }
}

$prevGpu = [Environment]::GetEnvironmentVariable('VP_TEST_GPU', 'Process')
$prevBillDll = [Environment]::GetEnvironmentVariable('VP_TEST_BILL_RENDERER_DLL', 'Process')
$prevAdapter = [Environment]::GetEnvironmentVariable('VP_TEST_ADAPTER', 'Process')
$exitCode = 1

try {
    $env:VP_TEST_GPU = 'hardware'
    $env:VP_TEST_BILL_RENDERER_DLL = $BillRendererDll
    if (-not [string]::IsNullOrWhiteSpace($Adapter)) {
        $env:VP_TEST_ADAPTER = $Adapter
    }
    elseif ($PSBoundParameters.ContainsKey('Adapter')) {
        [Environment]::SetEnvironmentVariable('VP_TEST_ADAPTER', $null, 'Process')
    }

    Remove-TransientStageDirs -RootDir $StageDir

    $vstestArgs = @($TestDll, '/Platform:x64')
    if (-not [string]::IsNullOrWhiteSpace($TestCaseFilter)) {
        $vstestArgs += "/TestCaseFilter:$TestCaseFilter"
    }
    $vstestArgs += "/Logger:trx;LogFileName=$TrxPath"

    & $dstVstest @vstestArgs
    $exitCode = $LASTEXITCODE
}
finally {
    [Environment]::SetEnvironmentVariable('VP_TEST_GPU', $prevGpu, 'Process')
    [Environment]::SetEnvironmentVariable('VP_TEST_BILL_RENDERER_DLL', $prevBillDll, 'Process')
    [Environment]::SetEnvironmentVariable('VP_TEST_ADAPTER', $prevAdapter, 'Process')
    try {
        Remove-TransientStageDirs -RootDir $StageDir
    }
    catch {
        Write-Warning ("Failed to clean transient directories under {0}: {1}" -f $StageDir, $_.Exception.Message)
    }
}

exit $exitCode
