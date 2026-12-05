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
# with N > 0 and identical == N; exactly one line
#     MATRIX-PRESENTATION <test> onscreen=<0|1> live=<L> occluded=<O>
# (SW-HARNESS item 9 / audit L-9: whether the run presented on screen); and OriginalPathwayExtendedBillIdentity
# emitted exactly one line
#     MATRIX-BILL-SHADERS OriginalPathwayExtendedBillIdentity staged=1 profile=<selector> identical=1
# (SW-HARNESS item 8 / audit S10 N6: one case with a non-NLS shader profile of Bill's shipped shaders\).
#
# Bill's shipped shaders\ (item 8): the transient shaders\ beside the test host used to be deleted and never
# restaged, so no case ran with Bill's shaders. The runner now stages <BillShadersDir> into <StageDir>\shaders after
# verifying that every file is byte-identical (git blob) to <BillCommit>:<same path> in that checkout and that the set
# of files is exactly the commit's (fail closed), and tells the tests where they are (VP_TEST_BILL_SHADERS_STAGED).
#
# On-screen record (item 9): the matrix's default off-screen window counts Bill's DXGI_STATUS_OCCLUDED
# "rendered_but_occluded=1" as presented. A PASSING run in which every test ran on screen (-OnScreen:
# VP_TEST_HARNESS_ONSCREEN=1) and at least one case presented live writes <RecordDir>\<TipCommit>.onscreen. Every
# verdict, off-screen ones included, fails unless that record exists for the tip: one on-screen run per tip (overnight
# full screen is owner-OK), the off-screen default stays for every other run.
#
# Usage:
#   powershell -NoProfile -File tools\run_original_pathway_matrix.ps1 `
#       -BillRendererDll <path-to-Bill-VPRenderer.dll> -BillShadersDir <Bill checkout>\shaders [-BillCommit <hash>] `
#       [-OnScreen] [-TipCommit <hash>] [-RecordDir <dir>] [-TestDll <path>] `
#       [-BaselineRendererDll <path>] [-StageDir <dir>] [-OutDir <dir>] [-Adapter <name>]
#   powershell -NoProfile -File tools\run_original_pathway_matrix.ps1 -EvaluateTrx <trx> [-BaselineRendererDll <x>] `
#       [-TipCommit <hash>] [-RecordDir <dir>]
#       (offline: evaluates an existing TRX, runs nothing; writes the on-screen record when the TRX earns it)
#   powershell -NoProfile -File tools\run_original_pathway_matrix.ps1 -StageBillShadersTo <dir> -BillShadersDir <dir> `
#       [-BillCommit <hash>]   (offline: verifies and stages Bill's shaders only; exit 0 staged, 1 refused)
param(
    [string]$TestDll = (Join-Path $PSScriptRoot '..\x64\Release\tests-beta\VideoProcessor-TestBeta.dll'),
    [string]$BillRendererDll = $env:VP_TEST_BILL_RENDERER_DLL,
    [string]$BillCommit = '',
    [string]$BaselineRendererDll = '',
    [string]$StageDir = (Join-Path $env:TEMP 'vpv-writable-testplatform'),
    [string]$OutDir = '',
    [string]$Adapter = $env:VP_TEST_ADAPTER,
    [string]$EvaluateTrx = '',
    [string]$BillShadersDir = $env:VP_TEST_BILL_SHADERS_SOURCE,
    [switch]$OnScreen,
    [string]$RecordDir = (Join-Path $PSScriptRoot '..\x64\Release\matrix-run-records'),
    [string]$TipCommit = '',
    [string]$StageBillShadersTo = ''
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'lib\VpTestPlatform.ps1')

$billShadersTest = 'OriginalPathwayExtendedBillIdentity'
$requested = @('OriginalPathwayFullMatrixIdentityVsBill', $billShadersTest,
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
    foreach ($name in $Names) {
        $pattern = '(?m)^\s*MATRIX-PRESENTATION\s+' + [regex]::Escape($name) + '\s+onscreen=([01])\s+live=(\d+)\s+occluded=(\d+)\s*$'
        $found = @([regex]::Matches($allText, $pattern))
        if ($found.Count -ne 1) { $failures.Add("expected exactly one MATRIX-PRESENTATION line for $name, found $($found.Count)") }
    }
    if ($Names -contains $billShadersTest) {
        $pattern = '(?m)^\s*MATRIX-BILL-SHADERS\s+' + [regex]::Escape($billShadersTest) +
            '\s+staged=([01])\s+profile=(\S+)\s+identical=([01])\s*$'
        $found = @([regex]::Matches($allText, $pattern))
        if ($found.Count -ne 1) {
            $failures.Add("expected exactly one MATRIX-BILL-SHADERS line for $billShadersTest, found $($found.Count)")
        }
        elseif ($found[0].Groups[1].Value -ne '1') { $failures.Add("MATRIX-BILL-SHADERS: Bill's shaders\ were not staged (staged=0)") }
        elseif ($found[0].Groups[3].Value -ne '1') {
            $failures.Add("MATRIX-BILL-SHADERS: profile $($found[0].Groups[2].Value) with Bill's shaders\ differs from Bill (identical=0)")
        }
    }
    return $failures
}

# True when every requested test ran on screen and at least one case presented live (not the occluded fallback).
function Test-MatrixOnScreenRun {
    param([Parameter(Mandatory = $true)]$Summary, [string[]]$Names)
    $allText = (@($Summary.Results) | ForEach-Object { $_.Text }) -join "`n"
    $live = 0
    foreach ($name in $Names) {
        $pattern = '(?m)^\s*MATRIX-PRESENTATION\s+' + [regex]::Escape($name) + '\s+onscreen=([01])\s+live=(\d+)\s+occluded=(\d+)\s*$'
        $found = @([regex]::Matches($allText, $pattern))
        if ($found.Count -ne 1 -or $found[0].Groups[1].Value -ne '1') { return $false }
        $live += [int64]$found[0].Groups[2].Value
    }
    return ($Names.Count -gt 0 -and $live -gt 0)
}

# Writes the tip's on-screen record after a passing on-screen run; returns the reasons the tip has none (empty = has one).
function Resolve-OnScreenRecord {
    param([string]$Tip, [string]$Dir, [bool]$PassedOnScreen, [string]$Detail)
    $reasons = New-Object System.Collections.Generic.List[string]
    if ($Tip -notmatch '^[0-9a-fA-F]{7,40}$') {
        $reasons.Add("TipCommit '$Tip' is not a commit hash: no on-screen record can be kept for it")
        return $reasons
    }
    $Tip = $Tip.ToLowerInvariant()
    $record = Join-Path $Dir ($Tip + '.onscreen')
    if ($PassedOnScreen) {
        New-Item -ItemType Directory -Force -Path $Dir | Out-Null
        $text = "tip=$Tip`r`nwritten=$((Get-Date).ToString('o'))`r`n$Detail`r`n"
        [IO.File]::WriteAllText($record, $text, (New-Object System.Text.UTF8Encoding($false)))
        Write-Host "MATRIX-ONSCREEN-RECORD written: $record"
    }
    if (-not (Test-Path -LiteralPath $record -PathType Leaf)) {
        $reasons.Add("no on-screen matrix run record for tip $Tip in $Dir (run once with -OnScreen; overnight full screen is owner-OK)")
    }
    return $reasons
}

function Resolve-TipCommit {
    param([string]$Tip)
    if (-not [string]::IsNullOrWhiteSpace($Tip)) { return $Tip.Trim() }
    $ErrorActionPreference = 'Continue'

    $root = Join-Path $PSScriptRoot '..'
    $head = & git -C $root rev-parse HEAD 2>$null
    if ($LASTEXITCODE -ne 0) { return '' }
    return ([string]$head).Trim()
}

# Verifies that SourceDir holds exactly <Commit>:<its path> of its own git checkout, file by file (git blob hashes),
# then copies it to DestDir. Returns the reasons it refused (empty = staged).
function Copy-BillShaders {
    param([string]$SourceDir, [string]$Commit, [string]$DestDir)
    # git's own stderr is read through $LASTEXITCODE here; under 'Stop' Windows PowerShell would throw on it.
    $ErrorActionPreference = 'Continue'
    $reasons = New-Object System.Collections.Generic.List[string]
    if ([string]::IsNullOrWhiteSpace($SourceDir) -or -not (Test-Path -LiteralPath $SourceDir -PathType Container)) {
        $reasons.Add("BillShadersDir not found: '$SourceDir' (pass -BillShadersDir <Bill checkout>\shaders or set VP_TEST_BILL_SHADERS_SOURCE)")
        return $reasons
    }
    $SourceDir = (Resolve-Path -LiteralPath $SourceDir).Path
    $prefix = & git -C $SourceDir rev-parse --show-prefix 2>$null
    if ($LASTEXITCODE -ne 0) {
        $reasons.Add("BillShadersDir is not inside a git checkout: $SourceDir")
        return $reasons
    }
    $prefix = ([string]$prefix).Trim()
    $committed = @(& git -C $SourceDir ls-tree -r --full-name --name-only $Commit -- . 2>$null)
    if ($LASTEXITCODE -ne 0 -or $committed.Count -eq 0) {
        $reasons.Add("$Commit has no files under '$prefix' in that checkout")
        return $reasons
    }
    $onDisk = @(Get-ChildItem -LiteralPath $SourceDir -File -Recurse | ForEach-Object {
            $_.FullName.Substring($SourceDir.Length).TrimStart('\', '/') -replace '\\', '/' })
    $rel = @($committed | ForEach-Object { $_.Substring($prefix.Length) })
    foreach ($f in $rel) { if ($onDisk -notcontains $f) { $reasons.Add("missing on disk: $prefix$f") } }
    foreach ($f in $onDisk) { if ($rel -notcontains $f) { $reasons.Add("not in ${Commit}: $prefix$f") } }
    foreach ($f in $rel) {
        if ($onDisk -notcontains $f) { continue }
        $want = & git -C $SourceDir rev-parse "${Commit}:$prefix$f" 2>$null
        $have = & git -C $SourceDir hash-object -- $f 2>$null
        if ([string]$want -ne [string]$have) { $reasons.Add("differs from ${Commit}: $prefix$f") }
    }
    if ($reasons.Count -gt 0) { return $reasons }
    if (Test-Path -LiteralPath $DestDir) { Remove-Item -LiteralPath $DestDir -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $DestDir | Out-Null
    foreach ($f in $rel) {
        $target = Join-Path $DestDir $f
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $target) | Out-Null
        Copy-Item -LiteralPath (Join-Path $SourceDir $f) -Destination $target -Force
    }
    Write-Host "Staged $($rel.Count) Bill shader file(s) from $SourceDir ($Commit) into $DestDir"
    return $reasons
}

function Resolve-BillCommit {
    param([string]$Commit)
    if (-not [string]::IsNullOrWhiteSpace($Commit)) { return $Commit }
    $budgetPath = Join-Path $PSScriptRoot '..\docs\audit\seam-statements-budget.json'
    return [string](Get-Content -LiteralPath $budgetPath -Raw | ConvertFrom-Json).base_ref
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

if ($StageBillShadersTo) {
    $commitForShaders = Resolve-BillCommit -Commit $BillCommit
    $refused = @(Copy-BillShaders -SourceDir $BillShadersDir -Commit $commitForShaders -DestDir $StageBillShadersTo)
    foreach ($r in $refused) { Write-Host "  REFUSED: $r" }
    if ($refused.Count -gt 0) { exit 1 }
    exit 0
}

# The whole verdict on a summary: the TRX checks (plus any failure the caller already has), then the tip's on-screen
# record (written here only when this run passed everything else on screen).
function Get-MatrixVerdictFailures {
    param([Parameter(Mandatory = $true)]$Summary, [string[]]$Names, [string[]]$PriorFailures = @())
    $failures = @($PriorFailures) + @(Get-MatrixFailures -Summary $Summary -Names $Names)
    $onScreenRun = Test-MatrixOnScreenRun -Summary $Summary -Names $Names
    $tip = Resolve-TipCommit -Tip $TipCommit
    $detail = "requested=$($Names -join ',')"
    $failures += @(Resolve-OnScreenRecord -Tip $tip -Dir $RecordDir -PassedOnScreen ($failures.Count -eq 0 -and $onScreenRun) -Detail $detail)
    return $failures
}

if ($EvaluateTrx) {
    try { $summary = Get-VpTrxSummary -TrxPath $EvaluateTrx }
    catch {
        Write-Host "MATRIX-GATE FAIL requested=$($requested.Count) reason=$($_.Exception.Message)"
        exit 1
    }
    $failures = @(Get-MatrixVerdictFailures -Summary $summary -Names $requested)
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

$BillCommit = Resolve-BillCommit -Commit $BillCommit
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
    'VP_TEST_BILL_RENDERER_COMMIT', 'VP_TEST_BASELINE_RENDERER_DLL', 'VP_TEST_ADAPTER', 'VP_TEST_BILL_SHADERS_STAGED',
    'VP_TEST_HARNESS_ONSCREEN')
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
    # SW-HARNESS item 8: Bill's shipped shaders\ beside the test host for every case (fail closed on provenance).
    $stagedShaders = Join-Path $StageDir 'shaders'
    $refused = @(Copy-BillShaders -SourceDir $BillShadersDir -Commit $BillCommit -DestDir $stagedShaders)
    if ($refused.Count -gt 0) { throw ("Bill's shaders\ refused: " + ($refused -join '; ')) }
    $env:VP_TEST_BILL_SHADERS_STAGED = $stagedShaders
    # SW-HARNESS item 9: on screen only when asked; the off-screen default stays.
    if ($OnScreen) { $env:VP_TEST_HARNESS_ONSCREEN = '1' }
    else { [Environment]::SetEnvironmentVariable('VP_TEST_HARNESS_ONSCREEN', $null, 'Process') }

    $vstestArgs = @($TestDll, '/Platform:x64', "/Tests:$($requested -join ',')", "/Logger:trx;LogFileName=$trx")
    # vstest writes "Test Run Failed." to stderr; the TRX decides, so the run itself must not throw.
    $ErrorActionPreference = 'Continue'
    & $vstest @vstestArgs 2>&1 | ForEach-Object { "$_" } | Tee-Object -FilePath $console | Write-Host
    $vstestExit = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'

    $failures = @()
    $executed = 0
    $prior = @()
    if ($vstestExit -ne 0) { $prior += "vstest exit code $vstestExit" }
    if (-not (Test-Path -LiteralPath $trx -PathType Leaf)) {
        $failures += "vstest wrote no TRX (exit code $vstestExit)"
        $failures += $prior
    }
    else {
        $summary = Get-VpTrxSummary -TrxPath $trx
        $executed = @($summary.Results).Count
        $failures += @(Get-MatrixVerdictFailures -Summary $summary -Names $requested -PriorFailures $prior)
    }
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
