# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
#
# P-BILL A4 red contract (Windows PowerShell 5.1, CPU only, no build needed):
#   1. tools/lib/VpTestPlatform.ps1 (dot-sourced): Resolve-VpTestPlatformDir, Get-VpWritableVstest -StageDir,
#      Clear-VpTransientStageDirs -StageDir, Save-VpStageScreenshots -StageDir -OutDir.
#   2. Lint: no tools/**/*.ps1 or tools/**/*.py (test_* excluded) resolves vstest.console.exe from Program Files
#      except tools/lib/VpTestPlatform.ps1. (Bill-owned tools/test_subtitle_motion_renderers.ps1 is a test_* file and
#      stays byte-identical.)
#   3. tools/soak/run_harness_soak.ps1 -EvaluateTrx <trx> -Tests <names> (offline, no run): exit 1 unless the executed
#      count equals the requested count and is > 0, every outcome is Passed and no SKIP- marker is in StdOut; exit 0 on
#      a clean TRX. A throw (exit 99 here) never counts as the promised exit 1.
#   4. Remove the inert VP_TEST_SCREENSHOT_DIR sets: no soak / matrix / capture-harness test (nor vp-scale-render)
#      sets it any more.
# Run: powershell -NoProfile -ExecutionPolicy Bypass -File tools/test_vp_testplatform.ps1
# Exit 0 when every check passes, 1 otherwise. Mirrors only into its own scratch folder and removes it afterwards.
param(
    [string]$ScratchRoot = (Join-Path ([IO.Path]::GetTempPath()) 'vp-testplatform-tests')
)
$ErrorActionPreference = 'Continue'
Set-StrictMode -Version Latest
$repo = Split-Path -Parent $PSScriptRoot
$lib = Join-Path $PSScriptRoot 'lib\VpTestPlatform.ps1'
$soak = Join-Path $PSScriptRoot 'soak\run_harness_soak.ps1'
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
function Get-Listing([string]$Dir) {
    $root = $Dir.TrimEnd('\') + '\'
    $rows = foreach ($f in (Get-ChildItem -LiteralPath $Dir -Recurse -Force -File)) {
        $f.FullName.Substring($root.Length) + ' ' + $f.Length + ' ' + $f.LastWriteTimeUtc.Ticks
    }
    return (($rows | Sort-Object) -join "`n")
}

$base = Join-Path $ScratchRoot ([guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Force -Path $base | Out-Null
try {
    # ---- 1. the shared TestPlatform helper ----
    Check (Test-Path -LiteralPath $lib -PathType Leaf) 'tools/lib/VpTestPlatform.ps1 exists'
    $libLoaded = $false
    if (Test-Path -LiteralPath $lib -PathType Leaf) {
        try {
            . $lib
            $libLoaded = $true
        }
        catch { Write-Host "dot-sourcing the helper threw: $($_.Exception.Message)" }
    }
    foreach ($fn in 'Resolve-VpTestPlatformDir', 'Get-VpWritableVstest', 'Clear-VpTransientStageDirs', 'Save-VpStageScreenshots') {
        Check ($libLoaded -and [bool](Get-Command -Name $fn -CommandType Function -ErrorAction SilentlyContinue)) "helper defines $fn"
    }
    if ($libLoaded -and (Get-Command Resolve-VpTestPlatformDir -ErrorAction SilentlyContinue)) {
        $src = Resolve-VpTestPlatformDir
        Check ((Test-Path -LiteralPath (Join-Path $src 'vstest.console.exe')) -and (Test-Path -LiteralPath (Join-Path $src 'testhost.exe'))) `
            'Resolve-VpTestPlatformDir returns a folder with vstest.console.exe and testhost.exe'
        $before = Get-Listing $src
        # A mirror onto its own source would let robocopy /MIR delete Visual Studio's files.
        foreach ($same in @($src, ($src.TrimEnd('\') + '\'), $src.ToUpperInvariant())) {
            $threw = $false
            try { Get-VpWritableVstest -StageDir $same | Out-Null } catch { $threw = $true }
            Check $threw "Get-VpWritableVstest refuses a StageDir equal to the source ($same)"
        }
        Check ((Get-Listing $src) -eq $before) 'the TestPlatform source is unchanged by the refusals'

        $stage = Join-Path $base 'stage'
        $vstest = Get-VpWritableVstest -StageDir $stage
        $stageFull = [IO.Path]::GetFullPath($stage).TrimEnd('\')
        Check ([string]$vstest -and [IO.Path]::GetFullPath([string]$vstest) -eq (Join-Path $stageFull 'vstest.console.exe')) `
            "Get-VpWritableVstest returns StageDir\vstest.console.exe ($vstest)"
        Check (Test-Path -LiteralPath (Join-Path $stage 'vstest.console.exe') -PathType Leaf) 'the mirror holds vstest.console.exe'
        Check (Test-Path -LiteralPath (Join-Path $stage 'testhost.exe') -PathType Leaf) 'the mirror holds testhost.exe (its folder is where screenshots\ lands)'
        Check (-not ([string]$vstest).StartsWith($src, [StringComparison]::OrdinalIgnoreCase)) 'the returned vstest is not the Program Files one'
        $again = Get-VpWritableVstest -StageDir $stage
        Check ([string]$again -eq [string]$vstest) 'a second call returns the same mirror'

        # Transient folders: screenshots\ is saved before cleanup; cleanup removes screenshots\ and shaders\ only.
        $fake = Join-Path $base 'fake-stage'
        New-Item -ItemType Directory -Force -Path (Join-Path $fake 'screenshots'), (Join-Path $fake 'shaders') | Out-Null
        $png = Join-Path $fake 'screenshots\capture-0001.png'
        [IO.File]::WriteAllBytes($png, [byte[]](1..64))
        Set-Content -LiteralPath (Join-Path $fake 'shaders\probe.glsl') -Value '//!HOOK MAIN' -Encoding ASCII
        Set-Content -LiteralPath (Join-Path $fake 'keep.txt') -Value 'keep' -Encoding ASCII
        $out = Join-Path $base 'saved'
        Save-VpStageScreenshots -StageDir $fake -OutDir $out
        $saved = @(Get-ChildItem -LiteralPath $out -Recurse -File -Filter 'capture-0001.png' -ErrorAction SilentlyContinue)
        Check ($saved.Count -eq 1) 'Save-VpStageScreenshots copies screenshots\ into OutDir'
        if ($saved.Count -eq 1) {
            Check ((Get-FileHash -LiteralPath $saved[0].FullName).Hash -eq (Get-FileHash -LiteralPath $png).Hash) 'the saved capture is byte-identical'
        }
        Clear-VpTransientStageDirs -StageDir $fake
        Check (-not (Test-Path -LiteralPath (Join-Path $fake 'screenshots'))) 'Clear-VpTransientStageDirs removes screenshots\'
        Check (-not (Test-Path -LiteralPath (Join-Path $fake 'shaders'))) 'Clear-VpTransientStageDirs removes shaders\'
        Check (Test-Path -LiteralPath (Join-Path $fake 'keep.txt')) 'Clear-VpTransientStageDirs leaves everything else'
    }

    # ---- 2. lint: vstest.console.exe comes only from the helper ----
    function Find-VstestFromProgramFiles([string]$Root) {
        $hits = @()
        foreach ($f in (Get-ChildItem -LiteralPath $Root -Recurse -File -Include '*.ps1', '*.py' -ErrorAction SilentlyContinue)) {
            if ($f.Name -like 'test_*') { continue }
            $rel = $f.FullName.Substring($Root.TrimEnd('\').Length + 1) -replace '\\', '/'
            if ($rel -ieq 'lib/VpTestPlatform.ps1') { continue }
            $text = [IO.File]::ReadAllText($f.FullName)
            if ($text -match 'vstest\.console' -and $text -match '(?i)Program Files|ProgramFiles|vswhere') { $hits += $rel }
        }
        return , $hits
    }
    # The lint itself can fail: a fixture runner with the old pattern is found, a helper user is not.
    $lintFixture = Join-Path $base 'lint-tools'
    New-Item -ItemType Directory -Force -Path (Join-Path $lintFixture 'probe'), (Join-Path $lintFixture 'lib') | Out-Null
    $bad = '$vstest = Get-ChildItem "C:\Program Files\Microsoft Visual Studio\*\*\Common7\IDE\Extensions\TestPlatform\vstest.console.exe"'
    Set-Content -LiteralPath (Join-Path $lintFixture 'probe\run_bad.ps1') -Value $bad -Encoding ASCII
    Set-Content -LiteralPath (Join-Path $lintFixture 'probe\run_good.ps1') -Value '$vstest = Get-VpWritableVstest -StageDir $StageDir' -Encoding ASCII
    Set-Content -LiteralPath (Join-Path $lintFixture 'lib\VpTestPlatform.ps1') -Value $bad -Encoding ASCII
    $fixtureHits = Find-VstestFromProgramFiles $lintFixture
    Check (($fixtureHits.Count -eq 1) -and ($fixtureHits[0] -eq 'probe/run_bad.ps1')) "the lint flags exactly the fixture offender ($($fixtureHits -join ', '))"
    $hits = Find-VstestFromProgramFiles $PSScriptRoot
    Check ($hits.Count -eq 0) "no tools script resolves vstest.console.exe from Program Files outside the helper: $($hits -join ', ')"

    # ---- 3. run_harness_soak.ps1 -EvaluateTrx ----
    Check (Test-Path -LiteralPath $soak -PathType Leaf) 'tools/soak/run_harness_soak.ps1 exists'
    if (Test-Path -LiteralPath $soak -PathType Leaf) {
        $tokens = $null
        $errors = $null
        $ast = [System.Management.Automation.Language.Parser]::ParseFile($soak, [ref]$tokens, [ref]$errors)
        $params = @{}
        if ($ast.ParamBlock) { foreach ($p in $ast.ParamBlock.Parameters) { $params[$p.Name.VariablePath.UserPath] = $p } }
        foreach ($name in 'TestDll', 'Tests', 'OutDir', 'StageDir', 'EvaluateTrx') {
            Check ($params.ContainsKey($name)) "run_harness_soak.ps1 has -$name"
        }
        if ($params.ContainsKey('Tests')) {
            $mandatory = @($params['Tests'].Attributes | Where-Object {
                    $_.TypeName.Name -eq 'Parameter' -and ($_.NamedArguments | Where-Object { $_.ArgumentName -eq 'Mandatory' })
                })
            Check ($mandatory.Count -gt 0) 'run_harness_soak.ps1 -Tests is mandatory (an explicit list)'
        }
        if ($params.ContainsKey('StageDir') -and $params['StageDir'].DefaultValue) {
            Check ($params['StageDir'].DefaultValue.Extent.Text -match 'vpv-writable-testplatform') 'the StageDir default is the shared writable mirror'
        }

        $a = 'VirtualHdmiExhaustiveSoakTests_Phase13A'
        $b = 'VirtualHdmiExhaustiveSoakTests_Phase13B'
        $okOut = 'Phase13 frames=500 dropped=0 skipped=0 captures=12'
        $cases = @(
            @{ Name = 'clean'; Want = 0; Results = @(
                    @{ Name = $a; Outcome = 'Passed'; StdOut = $okOut },
                    @{ Name = $b; Outcome = 'Passed'; StdOut = $okOut }) },
            @{ Name = 'count mismatch (one of two ran)'; Want = 1; Results = @(
                    @{ Name = $a; Outcome = 'Passed'; StdOut = $okOut }) },
            @{ Name = 'NotExecuted'; Want = 1; Results = @(
                    @{ Name = $a; Outcome = 'Passed'; StdOut = $okOut },
                    @{ Name = $b; Outcome = 'NotExecuted'; StdOut = '' }) },
            @{ Name = 'Failed'; Want = 1; Results = @(
                    @{ Name = $a; Outcome = 'Passed'; StdOut = $okOut },
                    @{ Name = $b; Outcome = 'Failed'; StdOut = 'Assert failed' }) },
            @{ Name = 'SKIP-NO-HARDWARE marker'; Want = 1; Results = @(
                    @{ Name = $a; Outcome = 'Passed'; StdOut = $okOut },
                    @{ Name = $b; Outcome = 'Passed'; StdOut = "SKIP-NO-HARDWARE ${b}: VP_TEST_GPU is not hardware" }) },
            @{ Name = 'SKIP-NO-FOOTAGE marker'; Want = 1; Results = @(
                    @{ Name = $a; Outcome = 'Passed'; StdOut = "start`nSKIP-NO-FOOTAGE ${a}: real clip library manifest unavailable`n" },
                    @{ Name = $b; Outcome = 'Passed'; StdOut = $okOut }) },
            @{ Name = 'zero tests'; Want = 1; Results = @() }
        )
        foreach ($c in $cases) {
            $trx = New-VpFixtureTrx -Path (Join-Path $base ('soak-' + ($c.Name -replace '[^A-Za-z0-9]', '-') + '.trx')) -Results $c.Results
            $r = Invoke-VpRunnerEvaluate -Script $soak -ArgumentText ("-EvaluateTrx '$trx' -Tests " + (Format-VpPsList @($a, $b)))
            Check ($r.Code -eq $c.Want) ("run_harness_soak -EvaluateTrx {0}: exit {1} (got {2}) {3}" -f $c.Name, $c.Want, $r.Code, $r.Text.Trim())
        }
        # The requested list is the contract: a clean two-test TRX does not satisfy a three-test request.
        $trx = New-VpFixtureTrx -Path (Join-Path $base 'soak-clean-2.trx') -Results $cases[0].Results
        $r = Invoke-VpRunnerEvaluate -Script $soak -ArgumentText ("-EvaluateTrx '$trx' -Tests " + (Format-VpPsList @($a, $b, ($a + 'C'))))
        Check ($r.Code -eq 1) "run_harness_soak -EvaluateTrx: 2 executed for 3 requested exits 1 (got $($r.Code))"
        $r = Invoke-VpRunnerEvaluate -Script $soak -ArgumentText ("-EvaluateTrx '" + (Join-Path $base 'missing.trx') + "' -Tests " + (Format-VpPsList @($a)))
        Check ($r.Code -eq 1) "run_harness_soak -EvaluateTrx: a missing TRX exits 1 (got $($r.Code))"
    }

    # ---- 4. no test sets the inert VP_TEST_SCREENSHOT_DIR any more ----
    $inert = @(
        'src\VP-V\tests\harness\VirtualHdmiSoakTests.cpp',
        'src\VP-V\tests\harness\VirtualHdmiExhaustiveSoakTests.cpp',
        'src\VP-V\tests\harness\VirtualHdmiSoakCommon.h',
        'src\VP-V\tests\harness\OriginalPathwayMatrixTests.cpp',
        'src\VP-V\tests\harness\RendererCaptureHarnessTests.cpp',
        'tools\vp-scale-render\VpScaleRenderCore.h'
    )
    foreach ($rel in $inert) {
        $path = Join-Path $repo $rel
        # A quoted literal is a set / save / clear of the variable; a comment may still name it.
        Check ((Test-Path -LiteralPath $path) -and -not (Select-String -LiteralPath $path -SimpleMatch '"VP_TEST_SCREENSHOT_DIR"' -Quiet)) `
            "$rel no longer sets VP_TEST_SCREENSHOT_DIR"
    }
    $preflight = Join-Path $repo 'src\VP-V\tests\harness\VirtualHdmiSoakPreflight.h'
    Check ((Test-Path -LiteralPath $preflight) -and (Select-String -LiteralPath $preflight -SimpleMatch 'tools/soak/run_harness_soak.ps1' -Quiet)) `
        'the soak preflight failure names tools/soak/run_harness_soak.ps1'
}
finally {
    if (Test-Path -LiteralPath $base) { Remove-Item -LiteralPath $base -Recurse -Force -ErrorAction SilentlyContinue }
}
Write-Host ("{0} passed, {1} failed" -f $script:pass, $script:fail)
if ($script:fail -gt 0) { exit 1 }
exit 0
