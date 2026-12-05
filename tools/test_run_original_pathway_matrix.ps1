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
# SW-HARNESS items 8 and 9: each requested test also emits exactly one
# "MATRIX-PRESENTATION <test> onscreen=<0|1> live=<L> occluded=<O>" line; OriginalPathwayExtendedBillIdentity emits
# exactly one "MATRIX-BILL-SHADERS <test> staged=1 profile=<p> identical=1" line; every verdict needs an on-screen run
# record for -TipCommit in -RecordDir, written by a passing run whose tests all ran on screen with >= 1 live present.
# -StageBillShadersTo stages Bill's shaders\ only when every file equals <BillCommit>:<path> (a fixture git repo here).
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
function Out-Matrix([string]$Test, [int]$Cases, [int]$Identical, [int]$OnScreen = 1, [int]$Live = 3) {
    return "== [SDR] 01 SDR V210 23.976: ours(original)=ab12 bill=ab12`nMATRIX-RESULT $Test identity_cases=$Cases identical=$Identical`n" +
        "MATRIX-PRESENTATION $Test onscreen=$OnScreen live=$Live occluded=0`n"
}
function Out-BillShaders([int]$Staged = 1, [int]$Identical = 1) {
    return "MATRIX-BILL-SHADERS OriginalPathwayExtendedBillIdentity staged=$Staged profile=standard.adaptive_sharpen identical=$Identical`n"
}
$tip = 'abcdef1234567'
$script:recordN = 0
function Next-RecordArgs([string]$Tip = $tip) {
    $script:recordN++
    $dir = Join-Path $base ('records-' + $script:recordN)
    return @{ Dir = $dir; Text = "-RecordDir '$dir' -TipCommit '$Tip'" }
}
function Res([string]$Name, [string]$StdOut, [string]$Outcome = 'Passed') {
    return @{ Name = $Name; Outcome = $Outcome; StdOut = $StdOut }
}

$base = Join-Path $ScratchRoot ([guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Force -Path $base | Out-Null
try {
    Check (Test-Path -LiteralPath $runner -PathType Leaf) 'tools/run_original_pathway_matrix.ps1 exists'
    $cleanFull = Res $full (Out-Matrix $full 11 11)
    $cleanExt = Res $ext ((Out-Matrix $ext 3 3) + (Out-BillShaders))
    $cleanMc = Res $mc (Out-Matrix $mc 4 4)
    $cases = @(
        @{ Name = 'clean'; Want = 0; Results = @($cleanFull, $cleanExt, $cleanMc) },
        @{ Name = 'a SKIP-NO-HARDWARE line'; Want = 1; Results = @(
                $cleanFull, (Res $ext ("SKIP-NO-HARDWARE ${ext}: VP_TEST_GPU is not hardware`n" + (Out-Matrix $ext 3 3) + (Out-BillShaders))), $cleanMc) },
        @{ Name = 'a SKIP-NO-BASELINE line'; Want = 1; Results = @(
                (Res $full ("SKIP-NO-BASELINE ${full}: VP_TEST_BILL_RENDERER_DLL not set`n" + (Out-Matrix $full 11 11))), $cleanExt, $cleanMc) },
        @{ Name = 'a SKIP-NO-GPU line'; Want = 1; Results = @(
                (Res $full ((Out-Matrix $full 11 11) + "SKIP-NO-GPU ${full}: VP_TEST_GPU is not hardware`n")), $cleanExt, $cleanMc) },
        @{ Name = 'a missing MATRIX-RESULT'; Want = 1; Results = @(
                $cleanFull, (Res $ext "== M-5a unattached direct-DLL SDR V210: ours(unattached)=ab12, bill=ab12`n"), $cleanMc) },
        @{ Name = 'N=0'; Want = 1; Results = @($cleanFull, (Res $ext ((Out-Matrix $ext 0 0) + (Out-BillShaders))), $cleanMc) },
        @{ Name = 'identical < N'; Want = 1; Results = @((Res $full (Out-Matrix $full 11 10)), $cleanExt, $cleanMc) },
        @{ Name = 'count mismatch (one of three ran)'; Want = 1; Results = @($cleanFull) },
        @{ Name = 'the motion-cadence test did not run (two of three)'; Want = 1; Results = @($cleanFull, $cleanExt) },
        @{ Name = 'a missing motion-cadence MATRIX-RESULT'; Want = 1; Results = @(
                $cleanFull, $cleanExt, (Res $mc "== motion-cadence smooth SDR V210 23.976 moving: ours(original)=ab12, bill=ab12`n")) },
        @{ Name = 'motion-cadence identical < N'; Want = 1; Results = @($cleanFull, $cleanExt, (Res $mc (Out-Matrix $mc 4 3))) },
        @{ Name = 'a SKIP-NO-HARDWARE line in motion-cadence'; Want = 1; Results = @(
                $cleanFull, $cleanExt, (Res $mc ("SKIP-NO-HARDWARE ${mc}: VP_TEST_GPU is not hardware`n" + (Out-Matrix $mc 4 4)))) },
        @{ Name = 'zero tests'; Want = 1; Results = @() },
        @{ Name = 'a Failed outcome'; Want = 1; Results = @($cleanFull, (Res $ext ((Out-Matrix $ext 3 3) + (Out-BillShaders)) 'Failed'), $cleanMc) },
        @{ Name = 'a NotExecuted outcome'; Want = 1; Results = @($cleanFull, (Res $ext '' 'NotExecuted'), $cleanMc) },
        @{ Name = 'MATRIX-RESULT names the other test'; Want = 1; Results = @($cleanFull, (Res $ext (Out-Matrix $full 11 11)), $cleanMc) },
        @{ Name = 'two MATRIX-RESULT lines for one test'; Want = 1; Results = @(
                $cleanFull, (Res $ext ((Out-Matrix $ext 3 3) + (Out-Matrix $ext 4 4) + (Out-BillShaders))), $cleanMc) },
        @{ Name = 'a fourth, unrequested test ran'; Want = 1; Results = @($cleanFull, $cleanExt, $cleanMc, (Res $baseTest (Out-Matrix $baseTest 11 11))) },
        # SW-HARNESS item 8: Bill's shaders\ case.
        @{ Name = 'no MATRIX-BILL-SHADERS line'; Want = 1; Results = @($cleanFull, (Res $ext (Out-Matrix $ext 3 3)), $cleanMc) },
        @{ Name = 'MATRIX-BILL-SHADERS staged=0'; Want = 1; Results = @($cleanFull, (Res $ext ((Out-Matrix $ext 3 3) + (Out-BillShaders 0 0))), $cleanMc) },
        @{ Name = 'MATRIX-BILL-SHADERS identical=0'; Want = 1; Results = @($cleanFull, (Res $ext ((Out-Matrix $ext 3 3) + (Out-BillShaders 1 0))), $cleanMc) },
        @{ Name = 'two MATRIX-BILL-SHADERS lines'; Want = 1; Results = @(
                $cleanFull, (Res $ext ((Out-Matrix $ext 3 3) + (Out-BillShaders) + (Out-BillShaders))), $cleanMc) },
        # SW-HARNESS item 9: presentation evidence (the motion-cadence test too).
        @{ Name = 'no MATRIX-PRESENTATION line'; Want = 1; Results = @(
                (Res $full "MATRIX-RESULT $full identity_cases=11 identical=11`n"), $cleanExt, $cleanMc) },
        @{ Name = 'no motion-cadence MATRIX-PRESENTATION line'; Want = 1; Results = @(
                $cleanFull, $cleanExt, (Res $mc "MATRIX-RESULT $mc identity_cases=4 identical=4`n")) }
    )
    foreach ($c in $cases) {
        $trx = New-VpFixtureTrx -Path (Join-Path $base ('matrix-' + ($c.Name -replace '[^A-Za-z0-9]', '-') + '.trx')) -Results $c.Results
        $rec = Next-RecordArgs
        $r = Invoke-VpRunnerEvaluate -Script $runner -ArgumentText "-EvaluateTrx '$trx' $($rec.Text)"
        Check ($r.Code -eq $c.Want) ("run_original_pathway_matrix -EvaluateTrx {0}: exit {1} (got {2}) {3}" -f $c.Name, $c.Want, $r.Code, $r.Text.Trim())
    }

    # SW-HARNESS item 9: one on-screen run record per tip. Fails on the old runner, which passed an all-occluded
    # (off-screen) TRX without any on-screen evidence.
    $offFull = Res $full (Out-Matrix $full 11 11 0 0)
    $offExt = Res $ext ((Out-Matrix $ext 3 3 0 0) + (Out-BillShaders))
    $offMc = Res $mc (Out-Matrix $mc 4 4 0 0)
    $offTrx = New-VpFixtureTrx -Path (Join-Path $base 'matrix-offscreen.trx') -Results @($offFull, $offExt, $offMc)
    $onTrx = New-VpFixtureTrx -Path (Join-Path $base 'matrix-onscreen.trx') -Results @($cleanFull, $cleanExt, $cleanMc)
    $rec = Next-RecordArgs
    $r = Invoke-VpRunnerEvaluate -Script $runner -ArgumentText "-EvaluateTrx '$offTrx' $($rec.Text)"
    Check ($r.Code -eq 1 -and $r.Text -match 'no on-screen matrix run record') `
        "an off-screen TRX without a tip record exits 1 (got $($r.Code)) $($r.Text.Trim())"
    $r = Invoke-VpRunnerEvaluate -Script $runner -ArgumentText "-EvaluateTrx '$onTrx' $($rec.Text)"
    Check ($r.Code -eq 0) "a passing on-screen TRX exits 0 (got $($r.Code)) $($r.Text.Trim())"
    Check (Test-Path -LiteralPath (Join-Path $rec.Dir "$tip.onscreen") -PathType Leaf) 'the passing on-screen TRX wrote the tip record'
    $r = Invoke-VpRunnerEvaluate -Script $runner -ArgumentText "-EvaluateTrx '$offTrx' $($rec.Text)"
    Check ($r.Code -eq 0) "with the tip's on-screen record, an off-screen TRX exits 0 (got $($r.Code)) $($r.Text.Trim())"
    $r = Invoke-VpRunnerEvaluate -Script $runner -ArgumentText "-EvaluateTrx '$offTrx' -RecordDir '$($rec.Dir)' -TipCommit '1234567abcdef'"
    Check ($r.Code -eq 1) "another tip's record does not count (got $($r.Code)) $($r.Text.Trim())"

    $noLive = New-VpFixtureTrx -Path (Join-Path $base 'matrix-onscreen-nolive.trx') -Results @(
        (Res $full (Out-Matrix $full 11 11 1 0)), (Res $ext ((Out-Matrix $ext 3 3 1 0) + (Out-BillShaders))), (Res $mc (Out-Matrix $mc 4 4 1 0)))
    $rec = Next-RecordArgs
    $r = Invoke-VpRunnerEvaluate -Script $runner -ArgumentText "-EvaluateTrx '$noLive' $($rec.Text)"
    Check ($r.Code -eq 1) "on screen without one live present is not a record (got $($r.Code))"
    Check (-not (Test-Path -LiteralPath (Join-Path $rec.Dir "$tip.onscreen"))) 'no record without a live present'

    $mixed = New-VpFixtureTrx -Path (Join-Path $base 'matrix-mixed.trx') -Results @($cleanFull, $offExt, $cleanMc)
    $rec = Next-RecordArgs
    $r = Invoke-VpRunnerEvaluate -Script $runner -ArgumentText "-EvaluateTrx '$mixed' $($rec.Text)"
    Check ($r.Code -eq 1) "one test off screen: the run is not an on-screen run (got $($r.Code))"

    $failingOn = New-VpFixtureTrx -Path (Join-Path $base 'matrix-onscreen-failing.trx') -Results @(
        (Res $full (Out-Matrix $full 11 10)), $cleanExt, $cleanMc)
    $rec = Next-RecordArgs
    $r = Invoke-VpRunnerEvaluate -Script $runner -ArgumentText "-EvaluateTrx '$failingOn' $($rec.Text)"
    Check ($r.Code -eq 1) "a failing on-screen TRX exits 1 (got $($r.Code))"
    Check (-not (Test-Path -LiteralPath (Join-Path $rec.Dir "$tip.onscreen"))) 'a failing on-screen run writes no record'

    $rec = Next-RecordArgs 'not-a-commit'
    $r = Invoke-VpRunnerEvaluate -Script $runner -ArgumentText "-EvaluateTrx '$onTrx' $($rec.Text)"
    Check ($r.Code -eq 1) "a TipCommit that is not a hash exits 1 (got $($r.Code))"

    # SW-HARNESS item 8: -StageBillShadersTo stages only a blob-identical copy of <BillCommit>:shaders/.
    $repo = Join-Path $base 'billrepo'
    New-Item -ItemType Directory -Force -Path (Join-Path $repo 'shaders') | Out-Null
    [IO.File]::WriteAllText((Join-Path $repo 'shaders\Adaptive sharpen.hlsl'), "float4 main() : COLOR { return 0; }`n")
    [IO.File]::WriteAllText((Join-Path $repo 'shaders\NLS.glsl'), "//!HOOK MAIN`n")
    [IO.File]::WriteAllText((Join-Path $repo 'README.md'), "fixture`n")
    $git = @('-c', 'user.name=fixture', '-c', 'user.email=fixture@invalid', '-c', 'core.autocrlf=false', '-C', $repo)
    & git init -q $repo 2>&1 | Out-Null
    & git @git add -A 2>&1 | Out-Null
    & git @git commit -q -m fixture 2>&1 | Out-Null
    $billSha = ([string](& git -C $repo rev-parse HEAD)).Trim()
    Check ($billSha -match '^[0-9a-f]{40}$') "fixture Bill repo committed ($billSha)"
    $shadersSrc = Join-Path $repo 'shaders'
    function Invoke-Stage([string]$Dest, [string]$Source) {
        return Invoke-VpRunnerEvaluate -Script $runner -ArgumentText "-StageBillShadersTo '$Dest' -BillShadersDir '$Source' -BillCommit '$billSha'"
    }
    $dest = Join-Path $base 'stage1\shaders'
    $r = Invoke-Stage $dest $shadersSrc
    Check ($r.Code -eq 0) "blob-identical Bill shaders stage (got $($r.Code)) $($r.Text.Trim())"
    Check ((Test-Path -LiteralPath (Join-Path $dest 'Adaptive sharpen.hlsl')) -and
        (Test-Path -LiteralPath (Join-Path $dest 'NLS.glsl'))) 'both shader files staged'
    Check (-not (Test-Path -LiteralPath (Join-Path $dest 'README.md'))) 'only the shaders folder is staged'

    [IO.File]::WriteAllText((Join-Path $repo 'shaders\NLS.glsl'), "//!HOOK MAIN edited`n")
    $r = Invoke-Stage (Join-Path $base 'stage2') $shadersSrc
    Check ($r.Code -eq 1 -and $r.Text -match 'differs from') "an edited shader is refused (got $($r.Code)) $($r.Text.Trim())"
    & git @git checkout -q -- shaders 2>&1 | Out-Null
    [IO.File]::WriteAllText((Join-Path $repo 'shaders\Extra.hlsl'), "extra`n")
    $r = Invoke-Stage (Join-Path $base 'stage3') $shadersSrc
    Check ($r.Code -eq 1 -and $r.Text -match 'not in') "a file not in Bill's commit is refused (got $($r.Code)) $($r.Text.Trim())"
    Remove-Item -LiteralPath (Join-Path $repo 'shaders\Extra.hlsl') -Force
    Remove-Item -LiteralPath (Join-Path $repo 'shaders\NLS.glsl') -Force
    $r = Invoke-Stage (Join-Path $base 'stage4') $shadersSrc
    Check ($r.Code -eq 1 -and $r.Text -match 'missing on disk') "a missing shader is refused (got $($r.Code)) $($r.Text.Trim())"
    & git @git checkout -q -- shaders 2>&1 | Out-Null
    $plain = Join-Path $base 'plain-shaders'
    New-Item -ItemType Directory -Force -Path $plain | Out-Null
    [IO.File]::WriteAllText((Join-Path $plain 'NLS.glsl'), "x`n")
    $r = Invoke-Stage (Join-Path $base 'stage5') $plain
    Check ($r.Code -eq 1) "a folder outside any git checkout is refused (got $($r.Code)) $($r.Text.Trim())"

    # -BaselineRendererDll adds a fourth test to the request: the clean three-test TRX no longer satisfies it.
    $dummyBaseline = Join-Path $base 'baseline\VideoProcessorVPRenderer.dll'
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dummyBaseline) | Out-Null
    [IO.File]::WriteAllBytes($dummyBaseline, [byte[]](0x4D, 0x5A))
    $three = New-VpFixtureTrx -Path (Join-Path $base 'matrix-three.trx') -Results @($cleanFull, $cleanExt, $cleanMc)
    $rec = Next-RecordArgs
    $r = Invoke-VpRunnerEvaluate -Script $runner -ArgumentText "-EvaluateTrx '$three' -BaselineRendererDll '$dummyBaseline' $($rec.Text)"
    Check ($r.Code -eq 1) "with -BaselineRendererDll a three-test TRX exits 1 (got $($r.Code)) $($r.Text.Trim())"
    $noMc = New-VpFixtureTrx -Path (Join-Path $base 'matrix-no-mc.trx') -Results @(
        $cleanFull, $cleanExt, (Res $baseTest (Out-Matrix $baseTest 11 11)))
    $rec = Next-RecordArgs
    $r = Invoke-VpRunnerEvaluate -Script $runner -ArgumentText "-EvaluateTrx '$noMc' -BaselineRendererDll '$dummyBaseline' $($rec.Text)"
    Check ($r.Code -eq 1) "with -BaselineRendererDll a TRX without the motion-cadence test exits 1 (got $($r.Code)) $($r.Text.Trim())"
    $four = New-VpFixtureTrx -Path (Join-Path $base 'matrix-four.trx') -Results @(
        $cleanFull, $cleanExt, $cleanMc, (Res $baseTest (Out-Matrix $baseTest 11 11)))
    $rec = Next-RecordArgs
    $r = Invoke-VpRunnerEvaluate -Script $runner -ArgumentText "-EvaluateTrx '$four' -BaselineRendererDll '$dummyBaseline' $($rec.Text)"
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
        Check ($text -match "VP_TEST_BILL_SHADERS_STAGED\s*=") 'the runner tells the tests where Bill''s shaders are staged'
        Check ($text -match "VP_TEST_HARNESS_ONSCREEN\s*=\s*'1'") '-OnScreen sets VP_TEST_HARNESS_ONSCREEN=1'
        $tokens = $null
        $errors = $null
        $ast = [System.Management.Automation.Language.Parser]::ParseFile($runner, [ref]$tokens, [ref]$errors)
        $names = @()
        if ($ast.ParamBlock) { $names = @($ast.ParamBlock.Parameters | ForEach-Object { $_.Name.VariablePath.UserPath }) }
        foreach ($p in 'BillRendererDll', 'BillCommit', 'BaselineRendererDll', 'OutDir', 'EvaluateTrx', 'StageDir',
            'BillShadersDir', 'OnScreen', 'RecordDir', 'TipCommit', 'StageBillShadersTo') {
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
