# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
<#
The expected-red lane (upstream PR pending): the UpstreamPrExpectedRed tests assert a fix that Bill has not merged,
so each must FAIL with its pinned expected failure message. Selection from tools/gen_test_filters.py --expected-red,
a vstest run with /Logger:trx, then tools/expected_red_verdict.py --use-pinned-fragments --require-fragments (exit 0
only when the count matches and every test failed with its expected message; a pass means Bill fixed it upstream and
the test moves to Cpu).

  run_expected_red.ps1                    # run and judge
  run_expected_red.ps1 -Dll <test dll> -TrxPath <file>
#>
param(
    [string]$Dll = (Join-Path $PSScriptRoot "..\x64\Release\VideoProcessor-Test.dll"),
    [string]$TrxPath = (Join-Path ([IO.Path]::GetTempPath()) "expected-red.trx")
)
$ErrorActionPreference = 'Stop'
$python = (Get-Command python -ErrorAction Stop).Source
$rawTests = & $python -I (Join-Path $PSScriptRoot 'gen_test_filters.py') --expected-red
$genExit = $LASTEXITCODE
$tests = if ($rawTests) { ($rawTests -join "`n").Trim() } else { '' }
if ($genExit -ne 0 -or -not $tests) { throw "gen_test_filters.py --expected-red selected no tests" }
if (-not (Test-Path -LiteralPath $Dll)) { throw "test DLL not found: $Dll" }
. (Join-Path $PSScriptRoot 'lib\VpTestPlatform.ps1')
$vstestExe = Get-VpWritableVstest -StageDir (Join-Path $env:TEMP 'vpv-writable-testplatform')
if (Test-Path -LiteralPath $TrxPath) { Remove-Item -LiteralPath $TrxPath -Force }
$trxDir = Split-Path -Parent $TrxPath
if (-not $trxDir) { $trxDir = (Get-Location).Path }
$trxName = Split-Path -Leaf $TrxPath
# vstest exits non-zero and writes "Test Run Failed." to stderr because the tests fail by design; lower
# ErrorActionPreference to Continue and stringify stderr so callers using 2>&1 never abort with NativeCommandError.
$ErrorActionPreference = 'Continue'
& $vstestExe $Dll /Platform:x64 "/Tests:$tests" "/Logger:trx;LogFileName=$trxName" "/ResultsDirectory:$trxDir" 2>&1 | ForEach-Object { "$_" }
$ErrorActionPreference = 'Stop'
if (-not (Test-Path -LiteralPath $TrxPath)) { throw "vstest wrote no TRX: $TrxPath" }
$ErrorActionPreference = 'Continue'
& $python -I (Join-Path $PSScriptRoot 'expected_red_verdict.py') $TrxPath --use-pinned-fragments --require-fragments 2>&1 | ForEach-Object { "$_" }
$verdictCode = $LASTEXITCODE
$ErrorActionPreference = 'Stop'
exit $verdictCode
