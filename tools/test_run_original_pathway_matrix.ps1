# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
#
# P-BILL identity matrix red contract (Windows PowerShell 5.1, CPU only, no build, no GPU):
# tools/run_original_pathway_matrix.ps1 -EvaluateTrx <trx> [-BaselineRendererDll <dll>] judges a finished run offline.
# Requested tests: OriginalPathwayFullMatrixIdentityVsBill, OriginalPathwayExtendedBillIdentity and
# OriginalPathwayMotionCadenceBillIdentity (P-BILL-3), plus
# BaselineMatrixIdentityVsPreRegraft only when -BaselineRendererDll is given. Exit 1 unless the executed count equals
# the requested count and is > 0, every outcome is Passed, no StdOut has a SKIP- line, and each requested test emitted
# exactly one "MATRIX-RESULT <test> identity_cases=<N> identical=<N>" line with N > 0 (identical == identity_cases).
# Exit 0 on a clean TRX. A throw (exit 99 here) never counts as the promised exit 1.
# Also checks the runner's static contract: it sets VP_TEST_REQUIRE_HARDWARE=1, VP_TEST_REQUIRE_ALL=1 and
# VP_TEST_BILL_RENDERER_COMMIT, runs an explicit /Tests: list, takes vstest from tools/lib/VpTestPlatform.ps1 and
# defaults -BillCommit to base_ref of docs/audit/seam-statements-budget.json.
# Run: powershell -NoProfile -ExecutionPolicy Bypass -File tools/test_run_original_pathway_matrix.ps1
param(
    [string]$ScratchRoot = (Join-Path ([IO.Path]::GetTempPath()) 'vp-matrix-runner-tests')
)
$ErrorActionPreference = 'Continue'
Set-StrictMode -Version Latest
$runner = Join-Path $PSScriptRoot 'run_original_pathway_matrix.ps1'
. (Join-Path $PSScriptRoot 'fixtures\trx_fixture_lib.ps1')
$script:fail = 0
$script:pass = 0
function Check([bool]$Condition, [string]$What) {
    if ($Condition) {
        Write-Host "PASS  $What"
        $script:pass++
    }
    else {
        Write-Host "FAIL  $What"
        $script:fail++
    }
}

$full = 'OriginalPathwayFullMatrixIdentityVsBill'
$ext = 'OriginalPathwayExtendedBillIdentity'
$mc = 'OriginalPathwayMotionCadenceBillIdentity'
$baseTest = 'BaselineMatrixIdentityVsPreRegraft'
function Out-Matrix([string]$Test, [int]$Cases, [int]$Identical) {
    return "== [SDR] 01 SDR V210 23.976: ours(original)=ab12 bill=ab12`nMATRIX-RESULT $Test identity_cases=$Cases identical=$Identical`n"
}
function Res([string]$Name, [string]$StdOut, [string]$Outcome = 'Passed') {
    return @{ Name = $Name; Outcome = $Outcome; StdOut = $StdOut }
}

$base = Join-Path $ScratchRoot ([guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Force -Path $base | Out-Null
try {
    Check (Test-Path -LiteralPath $runner -PathType Leaf) 'tools/run_original_pathway_matrix.ps1 exists'
    $cleanFull = Res $full (Out-Matrix $full 11 11)
    $cleanExt = Res $ext (Out-Matrix $ext 3 3)
    $cleanMc = Res $mc (Out-Matrix $mc 4 4)
    $cases = @(
        @{ Name = 'clean'; Want = 0; Results = @($cleanFull, $cleanExt, $cleanMc) },
        @{ Name = 'a SKIP-NO-HARDWARE line'; Want = 1; Results = @(
                $cleanFull, (Res $ext ("SKIP-NO-HARDWARE ${ext}: VP_TEST_GPU is not hardware`n" + (Out-Matrix $ext 3 3))), $cleanMc) },
        @{ Name = 'a SKIP-NO-BASELINE line'; Want = 1; Results = @(
                (Res $full ("SKIP-NO-BASELINE ${full}: VP_TEST_BILL_RENDERER_DLL not set`n" + (Out-Matrix $full 11 11))), $cleanExt, $cleanMc) },
        @{ Name = 'a SKIP-NO-GPU line'; Want = 1; Results = @(
                (Res $full ((Out-Matrix $full 11 11) + "SKIP-NO-GPU ${full}: VP_TEST_GPU is not hardware`n")), $cleanExt, $cleanMc) },
        @{ Name = 'a missing MATRIX-RESULT'; Want = 1; Results = @(
                $cleanFull, (Res $ext "== M-5a unattached direct-DLL SDR V210: ours(unattached)=ab12, bill=ab12`n"), $cleanMc) },
        @{ Name = 'N=0'; Want = 1; Results = @($cleanFull, (Res $ext (Out-Matrix $ext 0 0)), $cleanMc) },
        @{ Name = 'identical < N'; Want = 1; Results = @((Res $full (Out-Matrix $full 11 10)), $cleanExt, $cleanMc) },
        @{ Name = 'count mismatch (one of three ran)'; Want = 1; Results = @($cleanFull) },
        @{ Name = 'the motion-cadence test did not run (two of three)'; Want = 1; Results = @($cleanFull, $cleanExt) },
        @{ Name = 'a missing motion-cadence MATRIX-RESULT'; Want = 1; Results = @(
                $cleanFull, $cleanExt, (Res $mc "== motion-cadence smooth SDR V210 23.976 moving: ours(original)=ab12, bill=ab12`n")) },
        @{ Name = 'motion-cadence identical < N'; Want = 1; Results = @($cleanFull, $cleanExt, (Res $mc (Out-Matrix $mc 4 3))) },
        @{ Name = 'a SKIP-NO-HARDWARE line in motion-cadence'; Want = 1; Results = @(
                $cleanFull, $cleanExt, (Res $mc ("SKIP-NO-HARDWARE ${mc}: VP_TEST_GPU is not hardware`n" + (Out-Matrix $mc 4 4)))) },
        @{ Name = 'zero tests'; Want = 1; Results = @() },
        @{ Name = 'a Failed outcome'; Want = 1; Results = @($cleanFull, (Res $ext (Out-Matrix $ext 3 3) 'Failed'), $cleanMc) },
        @{ Name = 'a NotExecuted outcome'; Want = 1; Results = @($cleanFull, (Res $ext '' 'NotExecuted'), $cleanMc) },
        @{ Name = 'MATRIX-RESULT names the other test'; Want = 1; Results = @($cleanFull, (Res $ext (Out-Matrix $full 11 11)), $cleanMc) },
        @{ Name = 'two MATRIX-RESULT lines for one test'; Want = 1; Results = @(
                $cleanFull, (Res $ext ((Out-Matrix $ext 3 3) + (Out-Matrix $ext 4 4))), $cleanMc) },
        @{ Name = 'a fourth, unrequested test ran'; Want = 1; Results = @($cleanFull, $cleanExt, $cleanMc, (Res $baseTest (Out-Matrix $baseTest 11 11))) }
    )
    foreach ($c in $cases) {
        $trx = New-VpFixtureTrx -Path (Join-Path $base ('matrix-' + ($c.Name -replace '[^A-Za-z0-9]', '-') + '.trx')) -Results $c.Results
        $r = Invoke-VpRunnerEvaluate -Script $runner -ArgumentText "-EvaluateTrx '$trx'"
        Check ($r.Code -eq $c.Want) ("run_original_pathway_matrix -EvaluateTrx {0}: exit {1} (got {2}) {3}" -f $c.Name, $c.Want, $r.Code, $r.Text.Trim())
    }

    # -BaselineRendererDll adds a fourth test to the request: the clean three-test TRX no longer satisfies it.
    $dummyBaseline = Join-Path $base 'baseline\VideoProcessorVPRenderer.dll'
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dummyBaseline) | Out-Null
    [IO.File]::WriteAllBytes($dummyBaseline, [byte[]](0x4D, 0x5A))
    $three = New-VpFixtureTrx -Path (Join-Path $base 'matrix-three.trx') -Results @($cleanFull, $cleanExt, $cleanMc)
    $r = Invoke-VpRunnerEvaluate -Script $runner -ArgumentText "-EvaluateTrx '$three' -BaselineRendererDll '$dummyBaseline'"
    Check ($r.Code -eq 1) "with -BaselineRendererDll a three-test TRX exits 1 (got $($r.Code)) $($r.Text.Trim())"
    $noMc = New-VpFixtureTrx -Path (Join-Path $base 'matrix-no-mc.trx') -Results @(
        $cleanFull, $cleanExt, (Res $baseTest (Out-Matrix $baseTest 11 11)))
    $r = Invoke-VpRunnerEvaluate -Script $runner -ArgumentText "-EvaluateTrx '$noMc' -BaselineRendererDll '$dummyBaseline'"
    Check ($r.Code -eq 1) "with -BaselineRendererDll a TRX without the motion-cadence test exits 1 (got $($r.Code)) $($r.Text.Trim())"
    $four = New-VpFixtureTrx -Path (Join-Path $base 'matrix-four.trx') -Results @(
        $cleanFull, $cleanExt, $cleanMc, (Res $baseTest (Out-Matrix $baseTest 11 11)))
    $r = Invoke-VpRunnerEvaluate -Script $runner -ArgumentText "-EvaluateTrx '$four' -BaselineRendererDll '$dummyBaseline'"
    Check ($r.Code -eq 0) "with -BaselineRendererDll the clean four-test TRX exits 0 (got $($r.Code)) $($r.Text.Trim())"
    $r = Invoke-VpRunnerEvaluate -Script $runner -ArgumentText ("-EvaluateTrx '" + (Join-Path $base 'missing.trx') + "'")
    Check ($r.Code -eq 1) "a missing TRX exits 1 (got $($r.Code))"

    # Static contract of the live run (the run itself needs the GPU lock; the integrator runs it).
    if (Test-Path -LiteralPath $runner -PathType Leaf) {
        $text = [IO.File]::ReadAllText($runner)
        Check ($text -match "VP_TEST_REQUIRE_HARDWARE\W+(=\s*)?'?1") 'the runner sets VP_TEST_REQUIRE_HARDWARE=1'
        Check ($text -match "VP_TEST_REQUIRE_ALL\W+(=\s*)?'?1") 'the runner sets VP_TEST_REQUIRE_ALL=1'
        Check ($text -match 'VP_TEST_BILL_RENDERER_COMMIT') 'the runner sets VP_TEST_BILL_RENDERER_COMMIT'
        Check ($text -match '/Tests:') 'the runner passes an explicit /Tests: list'
        Check ($text -notmatch '/TestCaseFilter') 'the runner no longer selects by /TestCaseFilter'
        Check ($text -match 'VpTestPlatform\.ps1' -and $text -match 'Get-VpWritableVstest') 'the runner takes vstest from tools/lib/VpTestPlatform.ps1'
        Check ($text -match 'seam-statements-budget\.json' -and $text -match 'base_ref') '-BillCommit defaults to base_ref of seam-statements-budget.json'
        $tokens = $null
        $errors = $null
        $ast = [System.Management.Automation.Language.Parser]::ParseFile($runner, [ref]$tokens, [ref]$errors)
        $names = @()
        if ($ast.ParamBlock) { $names = @($ast.ParamBlock.Parameters | ForEach-Object { $_.Name.VariablePath.UserPath }) }
        foreach ($p in 'BillRendererDll', 'BillCommit', 'BaselineRendererDll', 'OutDir', 'EvaluateTrx', 'StageDir') {
            Check ($names -contains $p) "the runner has -$p"
        }
    }
}
finally {
    if (Test-Path -LiteralPath $base) { Remove-Item -LiteralPath $base -Recurse -Force -ErrorAction SilentlyContinue }
}
Write-Host ("{0} passed, {1} failed" -f $script:pass, $script:fail)
if ($script:fail -gt 0) { exit 1 }
exit 0
