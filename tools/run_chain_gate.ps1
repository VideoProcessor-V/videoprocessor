<#
The GPU part of the chain gate (test hardening 2026-10-17): runs the renderer capture harness
(Tests.RendererCaptureHarnessTests, every test there carries TEST_METHOD_ATTRIBUTE Category
GpuHardware except the opt-in on-screen ones, selected with the other GpuHardware/GpuOnScreen tests by
tools/gen_test_filters.py --gpu) plus the libplacebo GPU tests whose names match
-Names, on the hardware GPU, with VP_TEST_REQUIRE_GPU=1 so a hardware test fails instead of
skipping. vstest's native adapter does not filter on TEST_METHOD_ATTRIBUTE traits, so the
generator lists the name clauses too. Owner rule: the GpuWarp tests run on WARP (CPU run) and on the
real GPU (-GpuWarp here).

  run_chain_gate.ps1                                  # harness + ExtendedRange|SigmaDelta|Interpolator|DolbyVision
  run_chain_gate.ps1 -Names "DolbyVision"             # harness + only the DV GPU tests
  run_chain_gate.ps1 -NoHarness -Names "SigmaDelta"   # GPU tests only

  run_chain_gate.ps1 -GpuWarp                         # + every GpuWarp test, on the hardware GPU
  run_chain_gate.ps1 -LoopTier                        # + the unattended loop tier when the DeckLink rig is present
  run_chain_gate.ps1 -PrintFilter                     # show the generated /TestCaseFilter and stop

  run_chain_gate.ps1 -Footage -Corpus -Bench          # + the dedicated jobs (TQ-X2), see below

  run_chain_gate.ps1 -OnScreen                        # + the opt-in on-screen tests, windowed
  run_chain_gate.ps1 -OnScreen -Fullscreen both       # windowed, then fullscreen (reported apart)

  run_chain_gate.ps1 -BillRendererDll <dll> -BaselineRendererDll <dll>   # other reference renderers (defaults below)

Reference renderers (W6 fix A1, tests-tools H1): the two identity tests compare against a reference DLL and FAIL the gate when
it is missing or has another plugin API (SKIP-NO-BASELINE / SKIP-INCOMPATIBLE-BASELINE are GPU evidence missing; the tests
also fail under VP_TEST_REQUIRE_HARDWARE=1, which the gate sets):
  - OriginalPathwayByteIdenticalToBill: -BillRendererDll -> VP_TEST_BILL_RENDERER_DLL, default Bill's v1.4.02 build
    (a591ad3b5) in the local baselines folder (bill-a591ad3b5\vprenderer; README.txt there).
  - ByteIdenticalToTheR6BaselineWithThePlaceholdersOff: -BaselineRendererDll -> VP_TEST_BASELINE_RENDERER_DLL, default the
    W5 tip d01f67e84 renderer build (r2-w6-before worktree; baselines folder w5-d01f67e84\README.txt records its sha256).
    Pass the current "before" build when a train changes the VP-V output on purpose. An empty value or a missing file
    leaves the variable unset, so the test fails. The exact default paths are the parameter defaults below.
  The summary prints each reference DLL's path and sha256.

Dedicated jobs (TQ-X2): the Footage, Corpus and Bench test categories are in no other lane (not the CPU run,
not the default GPU set, not WARP). -Footage / -Corpus / -Bench add that category's tests and set its environment from
tools/gen_test_filters.py --job-env (VP_TEST_REQUIRE_FOOTAGE=1, VP_TEST_REQUIRE_CORPUS=1, VP_TEST_BENCH=1 plus
VP_TEST_REQUIRE_BENCH=1), so a missing clip or corpus, or a bench not opted in, FAILS the test. A skipped test
passes natively, so the gate also fails on the SKIP-NO-FOOTAGE / SKIP-NO-CORPUS / SKIP-OPT-IN markers of a
requested category. The same selection as a queue line: filter from gen_test_filters.py --gpu --categories <Kind>,
env= field from --job-env <Kind>.

Multi-hour soak (P6 S5): Phase12b / Phase13 (Bench) log SKIP-SOAK-OPT-IN unless VP_SOAK_ENDURANCE=1 / VP_SOAK_CHAOS=1.
The soak is REQUESTED by -Soak (implies -Bench and sets VP_TEST_REQUIRE_SOAK=1, so the tests fail without their opt-in)
or by VP_SOAK_ENDURANCE=1 / VP_SOAK_CHAOS=1 in the caller's environment (also under -EvaluateTrx). When requested,
a SKIP-SOAK-OPT-IN marker fails the gate; otherwise it stays a visible "evidence not run" line (routine -Bench runs).
The soak's own bounds (VP_SOAK_MINUTES, VP_SOAK_HOURS / VP_SOAK_RUNS / VP_SOAK_RUN_INDEX) come from the caller.

Reads the TRX (vstest prints no summary for some hosts here) and fails (exit 1) when any test
not on the KNOWN FAILURES allow-list (below, with reasons) failed or did not run, when no test ran, or when a SKIP-NO-GPU marker appears (a hardware test
that skipped). With an on-screen run requested (-OnScreen, or VP_TEST_HARNESS_ONSCREEN=1 in the
environment) a SKIP-NO-DISPLAY-TIMING marker also fails it: an on-screen test whose display gave
no frame statistics tested nothing (render-ahead follow-up 2026-10-17). Prints totals, failures
and every SKIP-* marker.

Skip markers: tools/skip_markers.json is the one list of known SKIP-<KIND> markers (shared with check_bespoke_skips.py).
Only a named marker in that list is classified (GPU evidence or not run); any other SKIP text, including free-text "SKIPPED..."
lines, is unclassified and fails the gate.

Chain gate clip and rig labels:
  - VP_TEST_FILTER_CLIP (a path; default D:\testclips\gate\gate_h264.mp4) is the clip for the file-source test.
    Absent or invalid: that test reports SKIP-NO-FOOTAGE (HardwarePrerequisites Kind::Footage; it fails under
    VP_TEST_REQUIRE_FOOTAGE=1 and under the -Footage lane). SKIP-NO-CLIP is no longer emitted by that test.
  - tools/make_gate_clips.ps1 writes the synthetic testsrc2 gate clips (no film frames).
  - A WARNING is printed (console only; the adapter choice is not changed) when the primary display is not on the render adapter.
  - "rig: no display timing" failures are still counted; the label reads "(suspected, ...)" when only the test name matched.
#>
param(
    [string]$Dll = (Join-Path $PSScriptRoot "..\x64\Release\VideoProcessor-Test.dll"),
    [string]$Names = "ExtendedRange|SigmaDelta|Interpolator|DolbyVision|DelayGate|CombinationRunner|PipelineSkeletonTests",
    [switch]$NoSettingsChecks,   # skip the VP-V data checks (settings agent 2026-10-24)
    [switch]$NoPatternLibTests,  # skip the pattern library stand-alone tests (run_pattern_lib_tests.ps1: cl.exe build + run, TQ-RG-C3)
    [switch]$NoPySuites,         # skip the PY lane (every Python unittest suite under tools/, TQ-RG-P1; needs the Release build at the Dll folder)
    [switch]$NoExpectedRed,      # skip the expected-red lane (tools/run_expected_red.ps1 + pinned-fragment verdict, RA4-L2)
    [switch]$AllowBattery,       # GPU runs need mains power (owner rule); this overrides the check
    [switch]$Footage,            # also run the Footage category with VP_TEST_REQUIRE_FOOTAGE=1 (a missing clip fails)
    [switch]$Corpus,             # also run the Corpus category with VP_TEST_REQUIRE_CORPUS=1 (a missing corpus fails)
    [switch]$Bench,              # also run the Bench category opted in (VP_TEST_BENCH=1) with VP_TEST_REQUIRE_BENCH=1
    [switch]$Soak,               # the multi-hour soak job: implies -Bench, VP_TEST_REQUIRE_SOAK=1; SKIP-SOAK-OPT-IN fails (P6 S5)
    [switch]$Calibration,        # also run MeterHardware + ProjectorHardware with VP_TEST_REQUIRE_METER=1 / VP_TEST_REQUIRE_PROJECTOR=1 (W6 fix B2: a missing meter or projector fails)
    [switch]$NoHarness,          # skip the generated hardware set (harness and the other GpuHardware/GpuOnScreen tests)
    [switch]$GpuWarp,            # also run every GpuWarp test (manifest set) on the hardware GPU (VP_TEST_GPU=hardware)
    [switch]$PrintFilter,        # print the /TestCaseFilter and exit (no run, no power or vstest checks)
    [switch]$OnScreen,
    [string]$Fullscreen = "",   # VP_TEST_HARNESS_FULLSCREEN for the on-screen tests: 0, 1 or both
    [string]$Adapter = "NVIDIA",
    [string]$OutDir = (Join-Path ([System.IO.Path]::GetTempPath()) "vp-chain-gate"),
    # The reference build's renderer DLL for ByteIdenticalToTheR6BaselineWithThePlaceholdersOff (VP_TEST_BASELINE_RENDERER_DLL);
    # missing or empty: the test reports SKIP-NO-BASELINE and fails (W6 fix A1).
    # PUBLIC-HYGIENE-OK owner's local reference-build location, the gate's documented default (W6 fix A1 brief)
    [string]$BaselineRendererDll ="D:\codex\videoprocessor\r2-w6-before\x64\Release\vprenderer\VideoProcessorVPRenderer.dll",
    # Bill's renderer DLL for OriginalPathwayByteIdenticalToBill (VP_TEST_BILL_RENDERER_DLL); missing or empty: fails likewise.
    # PUBLIC-HYGIENE-OK owner's local reference-build location, the gate's documented default (v2.0.11-beta regraft base 246353416)
    [string]$BillRendererDll ="D:\codex\baselines\bill-246353416\vprenderer\VideoProcessorVPRenderer.dll",
    [switch]$LoopTier,           # after the gate, also run the loop tier (tools/looprig/run_loop_tier.ps1) when a rig is present; no rig = SKIP-NO-RIG, not a failure
    [string]$LoopTierMode = "1080p60",
    [switch]$LenientDelay,       # the delay gate reports instead of failing (VP_DELAY_GATE_STRICT off)
    [string]$EvaluateTrx = "",   # evaluate an existing TRX through the gate's outcome/marker classifier without running vstest (for offline checks & self-tests)
    [string]$ExpectedRedTrx = "",# optional existing expected-red TRX to judge via expected_red_verdict.py --use-pinned-fragments --require-fragments (RA4-L2)
    [string]$CoverageFilter = "",# optional names-only filter for check_trx_coverage.py when using -EvaluateTrx
    [string[]]$BetaTrx = @(),    # optional Beta-host TRX file(s) forwarded to check_trx_coverage.py --beta-trx (credits SKIP-FORK-ONLY-PL0004)
    [switch]$NoTrxCoverage,      # skip tools/check_trx_coverage.py (default OFF: coverage runs on every live vstest run)
    [switch]$RunIdentityOnly,    # run only the build/installer identity checks and exit (for self-tests)
    [string[]]$IdentityScripts = @("test_build_identity.ps1", "test_installer_identity.ps1", "test_face_model_packaging.ps1", "test_runtime_packaging_onnx.ps1")
)
$ErrorActionPreference = "Stop"
function ConvertTo-VpNamesOnlyFilter([string]$FilterText) {
    if (-not $FilterText) { return "" }
    $out = @()
    foreach ($orPart in ($FilterText -split '\|')) {
        $andParts = @($orPart -split '&' | Where-Object { $_ -and $_ -notmatch '^Category!?=' })
        if ($andParts.Count -gt 0) { $out += ($andParts -join '&') }
    }
    return ($out -join '|')
}
function Invoke-VpIdentityChecks([string]$RepoRoot, [string]$ToolsDir, [string[]]$Scripts) {
    $artifactsDir = Join-Path $RepoRoot "artifacts"
    foreach ($idScript in $Scripts) {
        $idPath = if ([System.IO.Path]::IsPathRooted($idScript)) { $idScript } else { Join-Path $ToolsDir $idScript }
        if (-not (Test-Path -LiteralPath $idPath -PathType Leaf)) { throw "VP-V identity check missing: $idPath" }
        $beforeDirs = @{}
        if (Test-Path -LiteralPath $artifactsDir -PathType Container) {
            Get-ChildItem -LiteralPath $artifactsDir -Directory -Filter "installer-identity-tests-*" -ErrorAction SilentlyContinue |
                ForEach-Object { $beforeDirs[$_.FullName] = $true }
        }
        try {
            $childPolicy = Get-ExecutionPolicy
            $idOut = & powershell -NoProfile -ExecutionPolicy $childPolicy -File $idPath *>&1
            $idExit = $LASTEXITCODE
            foreach ($line in $idOut) { "$line" }
            if ($idExit -ne 0) { throw "VP-V identity check failed: $idScript (exit $idExit)" }
        }
        finally {
            if (Test-Path -LiteralPath $artifactsDir -PathType Container) {
                Get-ChildItem -LiteralPath $artifactsDir -Directory -Filter "installer-identity-tests-*" -ErrorAction SilentlyContinue |
                    Where-Object { -not $beforeDirs.ContainsKey($_.FullName) } |
                    ForEach-Object { Remove-Item -LiteralPath $_.FullName -Recurse -Force -ErrorAction SilentlyContinue }
            }
        }
    }
}
if ($RunIdentityOnly) {
    Invoke-VpIdentityChecks -RepoRoot (Join-Path $PSScriptRoot "..") -ToolsDir $PSScriptRoot -Scripts $IdentityScripts
    exit 0
}
if ($Soak) { $Bench = [switch]::Present }
# P6 S5: the soak counts as requested by -Soak or by the caller's own opt-in variables (read before any env change below).
$soakRequested = [bool]$Soak -or $env:VP_SOAK_ENDURANCE -eq "1" -or $env:VP_SOAK_CHAOS -eq "1"
$dedicatedJobs = @()
if ($Footage) { $dedicatedJobs += 'Footage' }
if ($Corpus) { $dedicatedJobs += 'Corpus' }
if ($Bench) { $dedicatedJobs += 'Bench' }
$onScreenRequested = $OnScreen -or $env:VP_TEST_HARNESS_ONSCREEN -eq "1"
$rigMismatch = $false
$referenceDlls = @()
if ($EvaluateTrx) {
    $trx = $EvaluateTrx
} else {
# The hardware set comes from tools/gen_test_filters.py (manifest tools/test-categories.json), never
# from a copy here; a generator failure stops the gate. -Names still narrows by name on top.
. (Join-Path $PSScriptRoot "test_filters.ps1")
$clauses = @()
if (-not $NoHarness) {
    $harnessCats = if ($onScreenRequested) { @('GpuHardware', 'GpuOnScreen') } else { @('GpuHardware') }
    $clauses += Get-VpTestFilter -Kind gpu -Categories $harnessCats
}
if ($GpuWarp) { $clauses += Get-VpTestFilter -Kind gpuwarp }
foreach ($job in $dedicatedJobs) { $clauses += Get-VpTestFilter -Kind gpu -Categories $job }
# W6 fix B2 (waiver-full part 02 item 6, 36b519dcf): the real meter / projector tests (Kind::Meter / Kind::Projector) run only here,
# with their REQUIRE variables set, so a missing or broken spotread / projector path fails instead of skip-passing.
if ($Calibration) { $clauses += Get-VpTestFilter -Kind gpu -Categories MeterHardware, ProjectorHardware }
if ($Names) {
    $allowedForNames = @()
    $allowedForNames += $dedicatedJobs
    if ($onScreenRequested) { $allowedForNames += 'GpuOnScreen' }
    $nameGenArgs = @('--names', $Names)
    if ($allowedForNames.Count -gt 0) { $nameGenArgs += @('--allow-categories', ($allowedForNames -join ',')) }
    $nameFilter = (& python -I (Join-Path $PSScriptRoot "gen_test_filters.py") @nameGenArgs | ForEach-Object { "$_" }) -join ''
    if ($LASTEXITCODE -ne 0) { throw "gen_test_filters.py --names failed (exit $LASTEXITCODE)" }
    if ($nameFilter.Trim()) { $clauses += $nameFilter.Trim() }
}
if ($clauses.Count -eq 0) { throw "nothing selected" }
$filter = $clauses -join '|'
if ($PrintFilter) { $filter; foreach ($job in $dedicatedJobs) { "env $($job): " + (& python -I (Join-Path $PSScriptRoot "gen_test_filters.py") --job-env $job) }; exit 0 }
# GPU tests only on mains power (BatteryStatus 2 = on AC; no battery = a desktop).
$battery = Get-CimInstance Win32_Battery -ErrorAction SilentlyContinue
if ($battery -and $battery.BatteryStatus -ne 2 -and -not $AllowBattery) { throw "on battery: the GPU chain gate runs on mains only (-AllowBattery overrides)" }
# VP-V data checks (docs/design/test-structure.md): the tier table, slot matrix, option model and
# pairwise coverage must be current; CPU only, seconds.
if (-not $NoSettingsChecks) {
    $root = Join-Path $PSScriptRoot ".."
    foreach ($check in @(@("tools/gen_vpv_tiers.py", "--check"), @("tools/vpv_tests/slot_matrix.py", "--check"),
                         @("tools/vpv_tests/dimensions.py", "--check"), @("tools/vpv_tests/pairwise.py", "--verify", "tests/vpv/pairwise.txt"),
                         @("tools/vpv_tests/seed_module_readmes.py", "--check"), @("tools/check_module_manifests.py"),
                         @("tools/check_hook_gating.py"), @("tools/check_bill_statements.py", "--enforce"))) {
        Push-Location $root
        try { & python -I @check | ForEach-Object { "$_" } } finally { Pop-Location }
        if ($LASTEXITCODE -ne 0) { throw "VP-V data check failed: $($check -join ' ')" }
    }
    Invoke-VpIdentityChecks -RepoRoot $root -ToolsDir $PSScriptRoot -Scripts $IdentityScripts
}
if ($Fullscreen -and $Fullscreen -notin @("0", "1", "both")) { throw "-Fullscreen takes 0, 1 or both" }
$Dll = (Resolve-Path $Dll).Path
# The PY lane (TQ-RG-P1): every Python unittest suite under tools/ runs after the Release build (VP_BUILD_ROOT = the folder of
# the Test DLL; tools/test_libplacebo_variants.py loads the packaged renderers there and FAILS when they are missing). Any failing,
# empty or timed-out suite directory fails the gate; the per-directory counts are printed.
if (-not $NoPySuites) {
    $savedBuildRoot = $env:VP_BUILD_ROOT
    $env:VP_BUILD_ROOT = Split-Path -Parent $Dll
    try { & python -I (Join-Path $PSScriptRoot "run_py_suites.py") --no-skips | ForEach-Object { "$_" } } finally { $env:VP_BUILD_ROOT = $savedBuildRoot }
    if ($LASTEXITCODE -ne 0) { throw "PY lane failed (tools/run_py_suites.py exit $LASTEXITCODE)" }
}
New-Item -ItemType Directory -Force $OutDir | Out-Null
# The pattern library's stand-alone self test (src/VP-V/modules/output/calibration_lut/pattern_lib/tests/PatternLibSelfTest.cpp) is
# not a TEST_CLASS and is in no project: this CPU step builds it with cl.exe and runs it; its exit code must be 0 (TQ-RG-C3: it was
# never compiled or run by any gate; GitHub Actions are disabled on the fork, so the local runner calls it).
if (-not $NoPatternLibTests) {
    $patternScript = Join-Path $PSScriptRoot "../src/VP-V/modules/output/calibration_lut/pattern_lib/run_pattern_lib_tests.ps1"
    if (-not (Test-Path $patternScript)) { throw "pattern library test runner missing: $patternScript" }
    & $patternScript -OutDir (Join-Path $OutDir "pattern-lib") | ForEach-Object { "$_" }
    if ($LASTEXITCODE -ne 0) { throw "pattern library self test failed (run_pattern_lib_tests.ps1 exit $LASTEXITCODE)" }
}
# RA4-L2: run the expected-red lane (UpstreamPrExpectedRed) by default so unmerged upstream-PR tests stay under the gate
# rather than running only by hand (tools/run_expected_red.ps1 runs vstest and judges with pinned fragments).
if (-not $NoExpectedRed) {
    $expectedRedScript = Join-Path $PSScriptRoot "run_expected_red.ps1"
    if (-not (Test-Path -LiteralPath $expectedRedScript -PathType Leaf)) { throw "expected-red lane runner missing: $expectedRedScript" }
    $expectedRedOut = Join-Path $OutDir "expected-red.trx"
    $ErrorActionPreference = "Continue"
    & $expectedRedScript -Dll $Dll -TrxPath $expectedRedOut 2>&1 | ForEach-Object { "$_" }
    $erLiveExit = $LASTEXITCODE
    $ErrorActionPreference = "Stop"
    if ($erLiveExit -ne 0) { throw "expected-red lane failed (tools/run_expected_red.ps1 exit $erLiveExit)" }
}
. (Join-Path $PSScriptRoot 'lib\VpTestPlatform.ps1')
$vstestExe = Get-VpWritableVstest -StageDir (Join-Path $env:TEMP 'vpv-writable-testplatform')
$trx = Join-Path $OutDir "chain-gate.trx"
Remove-Item $trx -ErrorAction SilentlyContinue
$saved = @{}
foreach ($k in "VP_TEST_GPU", "VP_TEST_ADAPTER", "VP_TEST_REQUIRE_GPU", "VP_TEST_REQUIRE_HARDWARE", "VP_TEST_HARNESS_ONSCREEN", "VP_TEST_HARNESS_FULLSCREEN", "VP_DELAY_GATE_STRICT", "VP_TEST_BASELINE_RENDERER_DLL", "VP_TEST_BILL_RENDERER_DLL", "VP_TEST_FILTER_CLIP", "VP_TEST_REQUIRE_FOOTAGE", "VP_TEST_REQUIRE_CORPUS", "VP_TEST_REQUIRE_BENCH", "VP_TEST_BENCH", "VP_TEST_REQUIRE_METER", "VP_TEST_REQUIRE_PROJECTOR", "VP_MV_BENCH_ONDEMAND_FRAMES", "VP_TEST_LED_CORRELATION") {
    $saved[$k] = [Environment]::GetEnvironmentVariable($k)
}
$saved["VP_TEST_REQUIRE_SOAK"] = [Environment]::GetEnvironmentVariable("VP_TEST_REQUIRE_SOAK")
# WARNING when the primary display is not on the render adapter: timing tests are then invalid (2026-11-01:
# 6 tests failed with "display timing state=unavailable" on Optimus, panel on Intel, VP on NVIDIA).
. (Join-Path $PSScriptRoot "primary_display_adapter.ps1")
try {
    $rigMismatch = $false
    $primary = Get-VpPrimaryDisplayAdapter
    if (-not $primary) { "WARNING: could not determine which adapter drives the primary display; timing tests may be invalid." }
    elseif ($primary -notlike "*$Adapter*") {
        $rigMismatch = $true
        "WARNING: the primary display is driven by '$primary', not by the render adapter '$Adapter'."
        "WARNING: VP gets no DXGI frame statistics for it, so the display-timing tests are INVALID on this rig."
        "WARNING: their failures are reported as 'rig: no display timing' (still counted). Put the primary display on '$Adapter' for a valid timing run."
    }
}
catch { "WARNING: could not determine which adapter drives the primary display ($($_.Exception.Message)); timing tests may be invalid." }
$env:VP_TEST_GPU = "hardware"; $env:VP_TEST_ADAPTER = $Adapter; $env:VP_TEST_REQUIRE_GPU = "1"
# The delay gate is strict (owner 2026-10-24: the same total at every rate, render_ahead off);
# the identity tests run against the reference builds below (a missing one fails its test).
if (-not $LenientDelay) { $env:VP_DELAY_GATE_STRICT = "1" }
# Reference renderers (W6 fix A1): set when the file exists, else left unset (the identity test then fails); path + sha256 printed.
foreach ($ref in @(@("VP_TEST_BASELINE_RENDERER_DLL", $BaselineRendererDll, "baseline"), @("VP_TEST_BILL_RENDERER_DLL", $BillRendererDll, "Bill"))) {
    [Environment]::SetEnvironmentVariable($ref[0], $null)
    if ($ref[1] -and (Test-Path -LiteralPath $ref[1] -PathType Leaf)) {
        $full = (Resolve-Path -LiteralPath $ref[1]).Path
        [Environment]::SetEnvironmentVariable($ref[0], $full)
        $referenceDlls += "Chain gate: $($ref[2]) renderer $($ref[0])=$full sha256 $((Get-FileHash -Algorithm SHA256 -LiteralPath $full).Hash.ToLowerInvariant())"
    } else {
        $referenceDlls += "Chain gate: $($ref[2]) renderer MISSING ($($ref[0]) unset; given '$($ref[1])'): its identity test fails"
    }
}
$referenceDlls | ForEach-Object { $_ }
# Fail closed on the owner's machine: a test whose hardware precondition (desktop size, CPU class,
# hardware D3D11 renderer) is missing fails instead of logging SKIP-NO-HARDWARE.
$env:VP_TEST_REQUIRE_HARDWARE = "1"
# The dedicated jobs' environment comes from the generator (one source with the queue-line env= field).
foreach ($job in $dedicatedJobs) {
    $jobEnv = (& python -I (Join-Path $PSScriptRoot "gen_test_filters.py") --job-env $job | ForEach-Object { "$_" }) -join ''
    if ($LASTEXITCODE -ne 0 -or -not $jobEnv) { throw "gen_test_filters.py --job-env $job failed" }
    foreach ($pair in ($jobEnv.Trim() -split ';')) {
        $kv = $pair -split '=', 2
        [Environment]::SetEnvironmentVariable($kv[0], $kv[1])
    }
}
# TQ-X2 dedicated lane defaults (saved/restored above; never override caller-supplied env):
# - Bench: OnDemandServedShareAndStallPerMode requires VP_MV_BENCH_ONDEMAND_FRAMES > 0 (16 frames = 2^4 sample window).
# - Footage: enable LedScriptCorrelationTests when VP_TEST_REAL_FOOTAGE is supplied.
if ($Calibration) { $env:VP_TEST_REQUIRE_METER = "1"; $env:VP_TEST_REQUIRE_PROJECTOR = "1" }
if ($Soak) { $env:VP_TEST_REQUIRE_SOAK = "1" }
if ($Bench -and -not $env:VP_MV_BENCH_ONDEMAND_FRAMES) { $env:VP_MV_BENCH_ONDEMAND_FRAMES = "16" }
if ($Footage -and $env:VP_TEST_REAL_FOOTAGE -and -not $env:VP_TEST_LED_CORRELATION) { $env:VP_TEST_LED_CORRELATION = "1" }
if ($OnScreen) { $env:VP_TEST_HARNESS_ONSCREEN = "1" }
if ($Fullscreen) { $env:VP_TEST_HARNESS_FULLSCREEN = $Fullscreen }
try {
    # The file-source graph test needs a clip: the synthetic gate clip (D:\testclips\gate, no film frames; see
    # tools/make_gate_clips.ps1) unless VP_TEST_FILTER_CLIP is already set.
    $gateClip = "D:\testclips\gate\gate_h264.mp4"
    if (-not $env:VP_TEST_FILTER_CLIP) {
        if (Test-Path $gateClip) { $env:VP_TEST_FILTER_CLIP = $gateClip }
        else {
            "NOTE: $gateClip is absent and VP_TEST_FILTER_CLIP is unset: " +
                "FileSourceLavVpRendererPlaysSeeksStepsAndStops reports SKIP-NO-FOOTAGE (fails under VP_TEST_REQUIRE_FOOTAGE=1); " +
                "run tools/make_gate_clips.ps1."
        }
    }
    if ($env:VP_TEST_FILTER_CLIP -and -not (Test-Path $env:VP_TEST_FILTER_CLIP)) { "WARNING: VP_TEST_FILTER_CLIP=$($env:VP_TEST_FILTER_CLIP) does not exist; the clip test will fail" }
    # vstest writes "Test Run Failed." to stderr; under Stop that would end the script before the TRX
    # is read, so the run itself is not allowed to throw (the TRX decides).
    $ErrorActionPreference = "Continue"
    & $vstestExe $Dll /Platform:x64 "/TestCaseFilter:$filter" "/Logger:trx;LogFileName=$trx" 2>&1 | ForEach-Object { "$_" }
    $ErrorActionPreference = "Stop"
}
finally {
    foreach ($k in $saved.Keys) { [Environment]::SetEnvironmentVariable($k, $saved[$k]) }
}
}
if (-not (Test-Path $trx)) { "Chain gate: no TRX written"; exit 1 }
[xml]$x = Get-Content $trx -Raw
$results = @($x.TestRun.Results.UnitTestResult)
$byOutcome = $results | Group-Object outcome | ForEach-Object { "$($_.Name) $($_.Count)" }
"Chain gate: $($results.Count) results: $($byOutcome -join ', ')"
$referenceDlls | ForEach-Object { $_ }
# r6 fix 8 (2026-10-24): KNOWN FAILURES, an explicit allow-list with the reason, so any NEW failure
# stands out. A listed test that fails is reported as KNOWN and does not fail the gate; a listed test
# that passes is reported so it can be removed from the list. Everything else fails the gate as before.
# Remove an entry when its fix lands; never add one to get past a new failure.
# (CalibrationPatternsAreExactCodesInTheBackbuffer left the list 2026-11-07: passed 10/10 on 2026-11-01.)
$knownFailures = [ordered]@{
    # W6 fix B2 (S2, tests-tools M4): Kind::PqOutput fails under VP_TEST_REQUIRE_HARDWARE=1 on an SDR output. Known red, owner-visible:
    # S5-HIGH-01 (deferred) keeps the output policy SDR-only, so the PQ leg cannot reach its subject. Remove when S5-HIGH-01 lands.
    "CalibrationToneCurveReportedWithTheOutput_HdrLeg" = "S5-HIGH-01 (deferred): LibplaceboOutputPolicy is SDR-only, the PQ tone-curve leg is unreachable (KNOWN RED)"
    # W6 fix B2 production findings (owner 11-29: merge with RED and tracked; bars unchanged). 102b row, owner C2.
    "AdaptiveDownscaleWeightMapIsTheSameInBothLightDomains" = "W6B2-SCALE-LIGHTDOMAIN (owner C2): linear and gamma light build different per-pixel weight maps at edges (worst 0.047 vs derived bar 0.0076) (KNOWN RED)"
}
$failed = @($results | Where-Object { $_.outcome -ne "Passed" })
$known = @($failed | Where-Object { $knownFailures.Contains([string]$_.testName) })
$bad = @($failed | Where-Object { -not $knownFailures.Contains([string]$_.testName) })
# Timing tests that failed only because the display gave no timing (VP logs "display timing state:
# state=unavailable", seen 2026-11-01 on Optimus with the panel on Intel): still counted as failures,
# but labelled so they are not mistaken for a product regression.
# The 2026-11-01 timing set is also labelled by name when the primary display is on another adapter.
$timingTests = "InterpolationOffIsPixelIdenticalAtAWholeRatio", "InterpolationRunsAtAMeasuredRateMismatch", "StreamFaultsKeepTheDejudderSafeAndRecovering", "EntranceOnceMotionPicturesFromTheProcessedFrames", "DelayBudgetFrameLadderHoldsTheTotalAtEveryRate", "OnScreenRenderAheadExtras"
$rigNoTiming = @($bad | Where-Object { ([string]$_.Output.ErrorInfo.Message -match 'display timing state: state=unavailable|stats_hr=0x887A0004') -or ($rigMismatch -and $timingTests -contains [string]$_.testName) })
$rigMsg = @($bad | Where-Object { [string]$_.Output.ErrorInfo.Message -match 'display timing state: state=unavailable|stats_hr=0x887A0004' })
$bad | ForEach-Object {
    $label = if ($rigMsg -contains $_) { "rig: no display timing" }
        elseif ($rigNoTiming -contains $_) { "rig: no display timing (suspected, primary display on another adapter)" }
        else { $_.outcome }
    "  ${label}: $($_.testName)"
}
$known | ForEach-Object { "  KNOWN FAILURE ($($_.outcome)): $($_.testName) - $($knownFailures[[string]$_.testName])" }
foreach ($name in $knownFailures.Keys) {
    if (@($results | Where-Object { $_.testName -eq $name -and $_.outcome -eq "Passed" }).Count -gt 0) {
        "  known failure now PASSES (remove it from the allow-list): $name"
    }
}
"Chain gate: $($bad.Count) new failure(s), $($known.Count) known failure(s) (allow-listed)"
if ($rigNoTiming.Count -gt 0) {
    "Chain gate: $($rigNoTiming.Count) of those failure(s) (including suspected) are 'rig: no display timing' (the display gave VP no frame statistics; timing tests are invalid on this rig, see the WARNING at the start)"
}
# Markers: "SKIP-<KIND> <name>" and the colon form "SKIP-<KIND>: <text>" (normalised to a space). Free text "SKIPPED..." lines are
# extracted too, but they are never a named marker: they fall through to $unknownMarkers and fail the gate (T-14).
# Extracted ONLY from <Output><StdOut> / <Output><DebugTrace> of Passed <UnitTestResult> elements
# (never <ErrorInfo><Message> of failed/known-red tests, so a known-red Assert::Fail("SKIP-NO-PQ-OUTPUT ...") is classified as
# KNOWN and does not trip $noGpu, while any Passed test logging SKIP-NO-PQ-OUTPUT still fails $noGpu).
$markerPattern = 'SKIP-[A-Z0-9-]+[ :]+[A-Za-z0-9_]+|SKIPPED[ :][^\r\n<]{0,80}'
$markers = @(
    $results | Where-Object { $_.outcome -eq "Passed" } | ForEach-Object {
        if ($_.Output) {
            foreach ($stream in @($_.Output.StdOut, $_.Output.DebugTrace, $_.Output.StdErr)) {
                $txt = if ($stream -is [System.Xml.XmlNode]) { $stream.InnerText } else { [string]$stream }
                if ($txt) {
                    [regex]::Matches($txt, $markerPattern) | ForEach-Object {
                        ($_.Value -replace '^(SKIP-[A-Z0-9-]+):\s*', '$1 ')
                    }
                }
            }
        }
    } | Sort-Object -Unique
)
$markers | ForEach-Object { "  marker: $_" }
# The one list of known markers (tools/skip_markers.json, shared with check_bespoke_skips.py); missing or malformed fails the gate.
$skipMarkersFile = Join-Path $PSScriptRoot "skip_markers.json"
$knownMarkerNames = @()
try { $knownMarkerNames = @((Get-Content -LiteralPath $skipMarkersFile -Raw -Encoding UTF8 | ConvertFrom-Json).markers | ForEach-Object { [string]$_.name }) }
catch { "  skip marker list unreadable: $skipMarkersFile ($($_.Exception.Message))" }
if ($knownMarkerNames.Count -eq 0 -or @($knownMarkerNames | Where-Object { $_ -notmatch '^SKIP-[A-Z0-9]+(-[A-Z0-9]+)*$' }).Count -gt 0) {
    "  skip marker list empty or malformed: $skipMarkersFile"
    "Chain gate: FAILED"; exit 1
}
# A skipped GPU-required test passes natively (CppUnitTest has no Inconclusive), so the gate fails on every marker that means
# GPU evidence was not produced: no GPU/hardware, no baseline renderer (identity-vs-baseline tests), incompatible baseline, no
# PQ output, no original shader/motion engine/filter clip, occluded/failed readback, missing before timing reference.
$gpuEvidence = @("SKIP-NO-GPU *", "SKIP-NO-HARDWARE *", "SKIP-NO-BASELINE *", "SKIP-INCOMPATIBLE-BASELINE *", "SKIP-NO-PQ-OUTPUT *",
    "SKIP-NO-ORIGINAL *", "SKIP-NO-ENGINE *", "SKIP-NO-CLIP *", "SKIP-READBACK *", "SKIP-NO-BEFORE *")
$noGpu = @($markers | Where-Object { $m = $_; @($gpuEvidence | Where-Object { $m -like $_ }).Count -gt 0 })
$noGpu | ForEach-Object { "  GPU evidence missing (skipped, fails the gate): $_" }
# Inputs the rig may lack, display-limited checks and opt-ins: listed as not run, not failed.
# SKIP-READBACK (DXGI occlusion / broken readback) and SKIP-NO-BEFORE (fails under VP_TEST_REQUIRE_HARDWARE=1 since B2 9ae9551be)
# are in $gpuEvidence above. SKIP-FORK-ONLY-PL0004 (Beta-host evidence) and SKIP-PARKED-NETS (owner-parked) stay listed here.
# tools/test_run_chain_gate_markers.py fails when a marker a test can emit is in neither list; runtime unclassified markers also fail closed.
# Not-run kinds are every listed marker that is not GPU evidence (derived from the shared list, so the lists cannot disagree).
$notRunKinds = @($knownMarkerNames | Where-Object { $n = $_; @($gpuEvidence | Where-Object { $_ -eq "$n *" }).Count -eq 0 } | ForEach-Object { "$_ *" })
$unknownMarkers = @()
$markers | Where-Object { $m = $_; $noGpu -notcontains $m } | ForEach-Object {
    $m = $_
    $isNotRun = @($notRunKinds | Where-Object { $m -like $_ }).Count -gt 0
    if ($isNotRun) { "  evidence not run (input absent / display or opt-in limited): $m" }
    else { $unknownMarkers += $m; "  unclassified skip marker (fails the gate): $m" }
}
# A requested dedicated job whose test skipped produced no evidence: the markers fail the gate (the tests themselves
# fail under the REQUIRE env; this catches a bespoke log-and-return that bypasses RequireOrSkip).
$dedicatedMarkers = @{ Footage = "SKIP-NO-FOOTAGE *"; Corpus = "SKIP-NO-CORPUS *"; Bench = "SKIP-OPT-IN *" }
$noDedicated = @()
foreach ($job in $dedicatedJobs) { $pat = $dedicatedMarkers[$job]; $noDedicated += @($markers | Where-Object { $_ -like $pat }) }
if ($Calibration) { $noDedicated += @($markers | Where-Object { $_ -like "SKIP-NO-METER *" -or $_ -like "SKIP-NO-PROJECTOR *" }) }
# P6 S5: a requested soak (-Soak, VP_SOAK_ENDURANCE=1 or VP_SOAK_CHAOS=1) that logged SKIP-SOAK-OPT-IN did not run: fail.
# Not requested, the marker stays in $notRunKinds (listed as not run above), like any other opt-in.
if ($soakRequested) { $noDedicated += @($markers | Where-Object { $_ -like "SKIP-SOAK-OPT-IN *" }) }
$noDedicated | ForEach-Object { "  dedicated job evidence missing (skipped, fails the gate): $_" }
$noTiming = @()
if ($onScreenRequested) {
    $noTiming = @($markers | Where-Object { $_ -like "SKIP-NO-DISPLAY-TIMING *" })
    $noTiming | ForEach-Object { "  on-screen run without display timing (inconclusive, fails the gate): $_" }
}
$coverageFailed = $false
$covFilter = if ($EvaluateTrx) { $CoverageFilter } elseif (-not $NoTrxCoverage) { ConvertTo-VpNamesOnlyFilter $filter } else { "" }
if ($covFilter -and -not $NoTrxCoverage) {
    $covScript = Join-Path $PSScriptRoot "check_trx_coverage.py"
    if (-not (Test-Path -LiteralPath $covScript -PathType Leaf)) {
        "  TRX coverage checker missing: $covScript"
        $coverageFailed = $true
    } else {
        $ErrorActionPreference = "Continue"
        $covArgs = @("--filter", $covFilter, "--trx", $trx)
        foreach ($bp in $BetaTrx) {
            if ($bp) { $covArgs += @("--beta-trx", $bp) }
        }
        & python -I $covScript @covArgs 2>&1 | ForEach-Object { "$_" }
        $covExit = $LASTEXITCODE
        $ErrorActionPreference = "Stop"
        if ($covExit -ne 0) {
            "  TRX coverage check FAILED (check_trx_coverage.py exit $covExit)"
            $coverageFailed = $true
        }
    }
}
$expectedRedFailed = $false
if ($ExpectedRedTrx) {
    $verdictScript = Join-Path $PSScriptRoot "expected_red_verdict.py"
    if (-not (Test-Path -LiteralPath $verdictScript -PathType Leaf)) {
        "  expected-red verdict script missing: $verdictScript"
        $expectedRedFailed = $true
    } else {
        $ErrorActionPreference = "Continue"
        & python -I $verdictScript $ExpectedRedTrx --use-pinned-fragments --require-fragments 2>&1 | ForEach-Object { "$_" }
        $erExit = $LASTEXITCODE
        $ErrorActionPreference = "Stop"
        if ($erExit -ne 0) {
            "  expected-red verdict FAILED (expected_red_verdict.py exit $erExit)"
            $expectedRedFailed = $true
        }
    }
}
$gateOtherFail = $results.Count -eq 0 -or $bad.Count -gt 0 -or $noTiming.Count -gt 0 -or $coverageFailed -or $expectedRedFailed
if ($gateOtherFail -or $noGpu.Count -gt 0 -or $unknownMarkers.Count -gt 0 -or $noDedicated.Count -gt 0) { "Chain gate: FAILED"; exit 1 }
if ($LoopTier) {
    # The loop tier holds D:\codex\GPU-QUIET itself and runs unattended; SKIP-NO-RIG (exit 0) is reported, not failed.
    & (Join-Path $PSScriptRoot "looprig\run_loop_tier.ps1") -Mode $LoopTierMode -AllowBattery:$AllowBattery -BuildDir (Split-Path -Parent $Dll) | ForEach-Object { "$_" }
    if ($LASTEXITCODE -ne 0) { "Chain gate: FAILED (loop tier)"; exit 1 }
}
"Chain gate: PASSED"
exit 0
