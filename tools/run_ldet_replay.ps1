# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
#
# W6-2: Reproducible multi-clip L-DET real-clip replay runner.
# Runs LDETRealClipReplaySuite (and optionally ComputeOnceRealClipAcceptance) under
# VP_DEBUG_COMPUTE_ONCE=1 in a dedicated vstest.console.exe invocation, then gates the
# emitted TRX report via `python -I tools/check_ldet_replay.py`.
param(
	[string]$Repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path,
	[string]$ResultsDir = '',
	[string]$Clips = '',
	[string]$MarkdownOut = '',
	[string]$PythonExe = 'C:\msys64\mingw64\bin\python.exe',
	[switch]$IncludeAcceptance,
	[switch]$RequireFootage,
	[switch]$AllowSkip,
	[int]$MaxMinutes = 20
)
$ErrorActionPreference = 'Stop'

$dll = Join-Path $Repo 'x64\Release\VideoProcessor-Test.dll'
if (-not (Test-Path $dll)) {
	Write-Error "Test DLL not found: $dll (build Release|x64 first)"
	exit 1
}

$vstest = 'C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\TestWindow\vstest.console.exe'
if (-not (Test-Path $vstest)) {
	Write-Error "vstest.console.exe not found at $vstest"
	exit 1
}

if (-not (Test-Path $PythonExe)) {
	$PythonExe = 'python'
}

if (-not $ResultsDir) {
	$ResultsDir = Join-Path $env:TEMP ('vp-ldet-replay-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
}
New-Item -ItemType Directory -Force $ResultsDir | Out-Null

$savedEnv = @{
	VP_TEST_GPU             = $env:VP_TEST_GPU
	VP_TEST_REQUIRE_GPU     = $env:VP_TEST_REQUIRE_GPU
	VP_DEBUG_COMPUTE_ONCE   = $env:VP_DEBUG_COMPUTE_ONCE
	VP_LDET_CLIPS           = $env:VP_LDET_CLIPS
	VP_TEST_REQUIRE_FOOTAGE = $env:VP_TEST_REQUIRE_FOOTAGE
}

$tests = if ($IncludeAcceptance) {
	'LDETRealClipReplaySuite,ComputeOnceRealClipAcceptance'
} else {
	'LDETRealClipReplaySuite'
}

try {
	$env:VP_TEST_GPU = 'hardware'
	$env:VP_TEST_REQUIRE_GPU = '1'
	$env:VP_DEBUG_COMPUTE_ONCE = '1'
	if ($Clips) {
		$env:VP_LDET_CLIPS = $Clips
	} else {
		Remove-Item Env:VP_LDET_CLIPS -ErrorAction SilentlyContinue
	}
	if ($RequireFootage -or (-not $AllowSkip)) {
		$env:VP_TEST_REQUIRE_FOOTAGE = '1'
	} else {
		Remove-Item Env:VP_TEST_REQUIRE_FOOTAGE -ErrorAction SilentlyContinue
	}

	$vsArgs = @($dll, "/Tests:$tests", '/Logger:trx', "/ResultsDirectory:$ResultsDir")
	$proc = Start-Process -FilePath $vstest -ArgumentList $vsArgs -NoNewWindow -PassThru
	if (-not $proc.WaitForExit($MaxMinutes * 60 * 1000)) {
		Stop-Process -Id $proc.Id -Force
		$proc.WaitForExit()
		Write-Error "vstest exceeded $MaxMinutes minutes and was terminated"
		exit 1
	}

	$trx = Get-ChildItem $ResultsDir -Filter *.trx | Sort-Object LastWriteTime -Descending | Select-Object -First 1
	if (-not $trx) {
		Write-Error "No TRX file produced in $ResultsDir"
		exit 1
	}

	$checker = Join-Path $Repo 'tools\check_ldet_replay.py'
	$pyArgs = @('-I', $checker, $trx.FullName, '--markdown')
	if ($AllowSkip) {
		$pyArgs += '--allow-skip'
	}

	$output = & $PythonExe @pyArgs
	$rc = $LASTEXITCODE
	$output | ForEach-Object { Write-Output $_ }
	if ($MarkdownOut) {
		$output | Set-Content -Path $MarkdownOut -Encoding utf8
	}
	if ($proc.ExitCode -ne 0 -and $rc -eq 0) {
		Write-Error "vstest exited with code $($proc.ExitCode)"
		exit $proc.ExitCode
	}
	exit $rc
} finally {
	foreach ($k in $savedEnv.Keys) {
		if ($null -eq $savedEnv[$k]) {
			Remove-Item ("Env:" + $k) -ErrorAction SilentlyContinue
		} else {
			Set-Item ("Env:" + $k) $savedEnv[$k]
		}
	}
}
