# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
<#
.SYNOPSIS
  Fail-closed runner for the VirtualHdmi harness soak tests (Phase13 and the other soak tests).
.DESCRIPTION
  Runs an explicit /Tests: list through a writable TestPlatform mirror (tools/lib/VpTestPlatform.ps1)
  so the test host can stage screenshots\ and shaders\ beside itself without elevation. Reads the TRX
  and exits 1 unless the executed count equals the requested count and is greater than 0, every
  outcome is Passed, and no SKIP- marker appears in any result output. On failure the TRX, the
  console output and the staged screenshots\ are kept in -OutDir.
  Every environment variable it sets is saved and restored.
.PARAMETER TestDll       the test DLL (required unless -EvaluateTrx).
.PARAMETER Tests         the test names (a list, or one comma-separated string); mandatory, explicit.
.PARAMETER OutDir        where the TRX, console output and failure artifacts go.
.PARAMETER StageDir      the writable TestPlatform mirror (default $env:TEMP\vpv-writable-testplatform).
.PARAMETER EvaluateTrx   evaluate an existing TRX against -Tests without running anything (offline).
#>
param(
    [string]$TestDll = '',
    [Parameter(Mandatory = $true)][string[]]$Tests,
    [string]$OutDir = '',
    [string]$StageDir = (Join-Path $env:TEMP 'vpv-writable-testplatform'),
    [string]$EvaluateTrx = '',
    [string]$Adapter = $env:VP_TEST_ADAPTER
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\lib\VpTestPlatform.ps1')

$names = @($Tests | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
if ($names.Count -eq 0) {
    Write-Host 'SOAK-RESULT FAIL requested=0 reason=no tests requested'
    exit 1
}

if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $env:TEMP ('vpv-harness-soak-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
}
$OutDir = [System.IO.Path]::GetFullPath($OutDir)

function Write-SoakVerdict {
    param([string[]]$Failures, [int]$Requested, [int]$Executed)
    foreach ($f in $Failures) { Write-Host "  FAIL: $f" }
    if ($Failures.Count -gt 0) {
        Write-Host "SOAK-RESULT FAIL requested=$Requested executed=$Executed failures=$($Failures.Count)"
        return 1
    }
    Write-Host "SOAK-RESULT PASS requested=$Requested executed=$Executed"
    return 0
}

if ($EvaluateTrx) {
    try {
        $summary = Get-VpTrxSummary -TrxPath $EvaluateTrx
    }
    catch {
        Write-Host "SOAK-RESULT FAIL requested=$($names.Count) reason=$($_.Exception.Message)"
        exit 1
    }
    $failures = @(Get-VpTrxFailures -Summary $summary -ExpectedCount $names.Count)
    exit (Write-SoakVerdict -Failures $failures -Requested $names.Count -Executed @($summary.Results).Count)
}

if ([string]::IsNullOrWhiteSpace($TestDll) -or -not (Test-Path -LiteralPath $TestDll -PathType Leaf)) {
    throw "TestDll not found on disk: $TestDll"
}
$TestDll = (Resolve-Path -LiteralPath $TestDll).Path
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$trx = Join-Path $OutDir 'harness-soak.trx'
$console = Join-Path $OutDir 'harness-soak.console.txt'
Remove-Item -LiteralPath $trx -ErrorAction SilentlyContinue

$vstest = Get-VpWritableVstest -StageDir $StageDir

$envNames = @('VP_TEST_GPU', 'VP_TEST_REQUIRE_HARDWARE', 'VP_TEST_ADAPTER')
$saved = @{}
foreach ($k in $envNames) { $saved[$k] = [Environment]::GetEnvironmentVariable($k, 'Process') }
$exitCode = 1
try {
    $env:VP_TEST_GPU = 'hardware'
    $env:VP_TEST_REQUIRE_HARDWARE = '1'
    if (-not [string]::IsNullOrWhiteSpace($Adapter)) { $env:VP_TEST_ADAPTER = $Adapter }

    Clear-VpTransientStageDirs -StageDir $StageDir
    $vstestArgs = @($TestDll, '/Platform:x64', "/Tests:$($names -join ',')", "/Logger:trx;LogFileName=$trx")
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
        $failures += @(Get-VpTrxFailures -Summary $summary -ExpectedCount $names.Count)
    }
    if ($vstestExit -ne 0) { $failures += "vstest exit code $vstestExit" }
    if ($failures.Count -gt 0) {
        $shots = Save-VpStageScreenshots -StageDir $StageDir -OutDir $OutDir
        Write-Host "Kept $shots screenshot file(s), the TRX and the console output in $OutDir"
    }
    $exitCode = Write-SoakVerdict -Failures $failures -Requested $names.Count -Executed $executed
}
finally {
    $ErrorActionPreference = 'Continue'
    foreach ($k in $envNames) { [Environment]::SetEnvironmentVariable($k, $saved[$k], 'Process') }
    try { Clear-VpTransientStageDirs -StageDir $StageDir }
    catch { Write-Warning ("Failed to clean transient directories under {0}: {1}" -f $StageDir, $_.Exception.Message) }
}
exit $exitCode
