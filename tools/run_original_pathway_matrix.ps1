# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
#
# Runs the Bill-identity matrix (OriginalPathwayMatrixTests) against Bill's own renderer DLL,
# fail-closed, through a writable mirror of Visual Studio's TestPlatform
# (tools/lib/VpTestPlatform.ps1).
#
# Sets VP_TEST_GPU=hardware, VP_TEST_REQUIRE_HARDWARE=1, VP_TEST_REQUIRE_ALL=1 and
# VP_TEST_BILL_RENDERER_COMMIT=<-BillCommit>. Runs an explicit /Tests list, reads the TRX and
# exits 1 unless: executed == requested and > 0, every outcome is Passed, no SKIP- marker, and
# each requested test emitted exactly one line
#     MATRIX-RESULT <test> identity_cases=<N> identical=<N>
# with N > 0 and identical == N.
#
# Usage:
#   powershell -NoProfile -File tools\run_original_pathway_matrix.ps1 `
#       -BillRendererDll <path-to-Bill-VPRenderer.dll> [-BillCommit <hash>] [-TestDll <path>] `
#       [-BaselineRendererDll <path>] [-StageDir <dir>] [-OutDir <dir>] [-Adapter <name>]
#   powershell -NoProfile -File tools\run_original_pathway_matrix.ps1 -EvaluateTrx <trx> [-BaselineRendererDll <x>]
#       (offline: evaluates an existing TRX, runs nothing)
param(
    [string]$TestDll = (Join-Path $PSScriptRoot '..\x64\Release\tests-beta\VideoProcessor-TestBeta.dll'),
    [string]$BillRendererDll = $env:VP_TEST_BILL_RENDERER_DLL,
    [string]$BillCommit = '',
    [string]$BaselineRendererDll = '',
    [string]$StageDir = (Join-Path $env:TEMP 'vpv-writable-testplatform'),
    [string]$OutDir = '',
    [string]$Adapter = $env:VP_TEST_ADAPTER,
    [string]$EvaluateTrx = ''
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'lib\VpTestPlatform.ps1')

$requested = @('OriginalPathwayFullMatrixIdentityVsBill', 'OriginalPathwayExtendedBillIdentity',
    'OriginalPathwayMotionCadenceBillIdentity')
if (-not [string]::IsNullOrWhiteSpace($BaselineRendererDll)) {
    $requested += 'BaselineMatrixIdentityVsPreRegraft'
}

function Get-MatrixFailures {
    param([Parameter(Mandatory = $true)]$Summary, [string[]]$Names)
    $failures = New-Object System.Collections.Generic.List[string]
    foreach ($f in @(Get-VpTrxFailures -Summary $Summary -ExpectedCount $Names.Count)) { $failures.Add($f) }
    $allText = (@($Summary.Results) | ForEach-Object { $_.Text }) -join "`n"
    foreach ($name in $Names) {
        $pattern = '(?m)^\s*MATRIX-RESULT\s+' + [regex]::Escape($name) + '\s+identity_cases=(\d+)\s+identical=(\d+)\s*$'
        $found = @([regex]::Matches($allText, $pattern))
        if ($found.Count -ne 1) {
            $failures.Add("expected exactly one MATRIX-RESULT line for $name, found $($found.Count)")
            continue
        }
        $cases = [int64]$found[0].Groups[1].Value
        $identical = [int64]$found[0].Groups[2].Value
        if ($cases -le 0) { $failures.Add("MATRIX-RESULT $name compared no cases (identity_cases=$cases)") }
        elseif ($identical -ne $cases) { $failures.Add("MATRIX-RESULT $name identical=$identical of identity_cases=$cases") }
    }
    return $failures
}

function Write-MatrixVerdict {
    param([string[]]$Failures, [int]$Requested, [int]$Executed)
    foreach ($f in $Failures) { Write-Host "  FAIL: $f" }
    if ($Failures.Count -gt 0) {
        Write-Host "MATRIX-GATE FAIL requested=$Requested executed=$Executed failures=$($Failures.Count)"
        return 1
    }
    Write-Host "MATRIX-GATE PASS requested=$Requested executed=$Executed"
    return 0
}

if ($EvaluateTrx) {
    try { $summary = Get-VpTrxSummary -TrxPath $EvaluateTrx }
    catch {
        Write-Host "MATRIX-GATE FAIL requested=$($requested.Count) reason=$($_.Exception.Message)"
        exit 1
    }
    $failures = @(Get-MatrixFailures -Summary $summary -Names $requested)
    exit (Write-MatrixVerdict -Failures $failures -Requested $requested.Count -Executed @($summary.Results).Count)
}

if ([string]::IsNullOrWhiteSpace($BillRendererDll)) {
    throw 'BillRendererDll is required: pass -BillRendererDll <path> or set VP_TEST_BILL_RENDERER_DLL.'
}
if (-not (Test-Path -LiteralPath $BillRendererDll -PathType Leaf)) {
    throw "BillRendererDll not found on disk: $BillRendererDll"
}
$BillRendererDll = (Resolve-Path -LiteralPath $BillRendererDll).Path

if (-not [string]::IsNullOrWhiteSpace($BaselineRendererDll)) {
    if (-not (Test-Path -LiteralPath $BaselineRendererDll -PathType Leaf)) {
        throw "BaselineRendererDll not found on disk: $BaselineRendererDll"
    }
    $BaselineRendererDll = (Resolve-Path -LiteralPath $BaselineRendererDll).Path
}

if ([string]::IsNullOrWhiteSpace($TestDll) -or -not (Test-Path -LiteralPath $TestDll -PathType Leaf)) {
    throw "TestDll not found on disk: $TestDll"
}
$TestDll = (Resolve-Path -LiteralPath $TestDll).Path

if ([string]::IsNullOrWhiteSpace($BillCommit)) {
    $budgetPath = Join-Path $PSScriptRoot '..\docs\audit\seam-statements-budget.json'
    $BillCommit = [string](Get-Content -LiteralPath $budgetPath -Raw | ConvertFrom-Json).base_ref
}
if ([string]::IsNullOrWhiteSpace($BillCommit)) {
    throw 'BillCommit is empty: pass -BillCommit or fix base_ref in docs/audit/seam-statements-budget.json.'
}

if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $env:TEMP ('vpv-original-pathway-matrix-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
}
$OutDir = [System.IO.Path]::GetFullPath($OutDir)
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$trx = Join-Path $OutDir 'original-pathway-matrix.trx'
$console = Join-Path $OutDir 'original-pathway-matrix.console.txt'
Remove-Item -LiteralPath $trx -ErrorAction SilentlyContinue

$vstest = Get-VpWritableVstest -StageDir $StageDir

$envNames = @('VP_TEST_GPU', 'VP_TEST_REQUIRE_HARDWARE', 'VP_TEST_REQUIRE_ALL', 'VP_TEST_BILL_RENDERER_DLL',
    'VP_TEST_BILL_RENDERER_COMMIT', 'VP_TEST_BASELINE_RENDERER_DLL', 'VP_TEST_ADAPTER')
$saved = @{}
foreach ($k in $envNames) { $saved[$k] = [Environment]::GetEnvironmentVariable($k, 'Process') }
$exitCode = 1

try {
    $env:VP_TEST_GPU = 'hardware'
    $env:VP_TEST_REQUIRE_HARDWARE = '1'
    $env:VP_TEST_REQUIRE_ALL = '1'
    $env:VP_TEST_BILL_RENDERER_DLL = $BillRendererDll
    $env:VP_TEST_BILL_RENDERER_COMMIT = $BillCommit
    if (-not [string]::IsNullOrWhiteSpace($BaselineRendererDll)) {
        $env:VP_TEST_BASELINE_RENDERER_DLL = $BaselineRendererDll
    }
    else {
        [Environment]::SetEnvironmentVariable('VP_TEST_BASELINE_RENDERER_DLL', $null, 'Process')
    }
    if (-not [string]::IsNullOrWhiteSpace($Adapter)) {
        $env:VP_TEST_ADAPTER = $Adapter
    }
    elseif ($PSBoundParameters.ContainsKey('Adapter')) {
        [Environment]::SetEnvironmentVariable('VP_TEST_ADAPTER', $null, 'Process')
    }

    Clear-VpTransientStageDirs -StageDir $StageDir

    $vstestArgs = @($TestDll, '/Platform:x64', "/Tests:$($requested -join ',')", "/Logger:trx;LogFileName=$trx")
    # vstest writes "Test Run Failed." to stderr; the TRX decides, so the run itself must not throw.
    $ErrorActionPreference = 'Continue'
    & $vstest @vstestArgs 2>&1 | ForEach-Object { "$_" } | Tee-Object -FilePath $console | Write-Host
    $vstestExit = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'

    $failures = @()
    $executed = 0
    if (-not (Test-Path -LiteralPath $trx -PathType Leaf)) {
        $failures += "vstest wrote no TRX (exit code $vstestExit)"
    }
    else {
        $summary = Get-VpTrxSummary -TrxPath $trx
        $executed = @($summary.Results).Count
        $failures += @(Get-MatrixFailures -Summary $summary -Names $requested)
    }
    if ($vstestExit -ne 0) { $failures += "vstest exit code $vstestExit" }
    if ($failures.Count -gt 0) {
        $shots = Save-VpStageScreenshots -StageDir $StageDir -OutDir $OutDir
        Write-Host "Kept $shots screenshot file(s), the TRX and the console output in $OutDir"
    }
    $exitCode = Write-MatrixVerdict -Failures $failures -Requested $requested.Count -Executed $executed
}
finally {
    $ErrorActionPreference = 'Continue'
    foreach ($k in $envNames) { [Environment]::SetEnvironmentVariable($k, $saved[$k], 'Process') }
    try { Clear-VpTransientStageDirs -StageDir $StageDir }
    catch { Write-Warning ("Failed to clean transient directories under {0}: {1}" -f $StageDir, $_.Exception.Message) }
}

exit $exitCode
