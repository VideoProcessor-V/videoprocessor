# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
<#
The expected-red lane (upstream PR pending): the UpstreamPrExpectedRed tests assert a fix that Bill has not merged,
so each must FAIL with an assertion. Selection from tools/gen_test_filters.py --expected-red, a vstest run with
/Logger:trx, then tools/expected_red_verdict.py (exit 0 only when the count matches and every test failed with an
assertion; a pass means Bill fixed it upstream and the test moves to Cpu).

  run_expected_red.ps1                    # run and judge
  run_expected_red.ps1 -Dll <test dll> -TrxPath <file>
#>
param(
    [string]$Dll = (Join-Path $PSScriptRoot "..\x64\Release\VideoProcessor-Test.dll"),
    [string]$TrxPath = (Join-Path ([IO.Path]::GetTempPath()) "expected-red.trx")
)
$ErrorActionPreference = 'Stop'
$python = (Get-Command python -ErrorAction Stop).Source
$tests = (& $python (Join-Path $PSScriptRoot 'gen_test_filters.py') --expected-red).Trim()
if ($LASTEXITCODE -ne 0 -or -not $tests) { throw "gen_test_filters.py --expected-red selected no tests" }
if (-not (Test-Path -LiteralPath $Dll)) { throw "test DLL not found: $Dll" }
$vstest = Get-ChildItem "C:\Program Files\Microsoft Visual Studio" -Recurse -Filter vstest.console.exe -ErrorAction SilentlyContinue |
    Where-Object { $_.FullName -like "*TestPlatform*" } |
    Select-Object -First 1
if (-not $vstest) { throw "vstest.console.exe not found" }
if (Test-Path -LiteralPath $TrxPath) { Remove-Item -LiteralPath $TrxPath -Force }
$trxDir = Split-Path -Parent $TrxPath
$trxName = Split-Path -Leaf $TrxPath
# vstest exits non-zero because the tests fail by design; the verdict script is the judge.
& $vstest.FullName $Dll /Platform:x64 "/Tests:$tests" "/Logger:trx;LogFileName=$trxName" "/ResultsDirectory:$trxDir" | Out-Host
if (-not (Test-Path -LiteralPath $TrxPath)) { throw "vstest wrote no TRX: $TrxPath" }
& $python (Join-Path $PSScriptRoot 'expected_red_verdict.py') $TrxPath
exit $LASTEXITCODE
