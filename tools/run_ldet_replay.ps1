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
	[string]$Adapter = 'NVIDIA',
	[string]$MarkdownOut = '',
	[string]$VsTestExe = '',
	[string]$PythonExe = 'C:\msys64\mingw64\bin\python.exe',
	[switch]$IncludeAcceptance,
	[switch]$RequireFootage,
	[switch]$AllowSkip,
	[int]$MaxMinutes = 20
)
$ErrorActionPreference = 'Stop'

$dllCandidates = @(
	(Join-Path $Repo 'src\VideoProcessor-Test\x64\Release\VideoProcessor-Test.dll'),
	(Join-Path $Repo 'x64\Release\VideoProcessor-Test.dll')
)
$dll = $dllCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $dll) {
	Write-Error "Test DLL not found in: $($dllCandidates -join ', ') (build Release|x64 first)"
	exit 1
}

$vstest = $VsTestExe
if (-not $vstest) {
	. (Join-Path $PSScriptRoot 'lib\VpTestPlatform.ps1')
	$vstest = Get-VpWritableVstest -StageDir (Join-Path $env:TEMP 'vpv-writable-testplatform')
}
if (-not $vstest -or -not (Test-Path $vstest)) {
	Write-Error "vstest.console.exe not found (pass -VsTestExe or install Visual Studio with TestPlatform)"
	exit 1
}

if (-not (Test-Path $PythonExe)) {
	$PythonExe = 'python'
}

if (-not $ResultsDir) {
	$ResultsDir = Join-Path $env:TEMP ('vp-ldet-replay-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
}
New-Item -ItemType Directory -Force $ResultsDir | Out-Null
$trxFileName = 'ldet-replay.trx'
$trxPath = Join-Path $ResultsDir $trxFileName
if (Test-Path $trxPath) {
	Remove-Item -Force $trxPath
}

$savedEnv = @{
	VP_TEST_GPU             = $env:VP_TEST_GPU
	VP_TEST_ADAPTER         = $env:VP_TEST_ADAPTER
	VP_TEST_REQUIRE_GPU     = $env:VP_TEST_REQUIRE_GPU
	VP_DEBUG_COMPUTE_ONCE   = $env:VP_DEBUG_COMPUTE_ONCE
	VP_LDET_CLIPS           = $env:VP_LDET_CLIPS
	VP_TEST_REQUIRE_FOOTAGE = $env:VP_TEST_REQUIRE_FOOTAGE
	VP_COMPUTE_ONCE_EXPECT  = $env:VP_COMPUTE_ONCE_EXPECT
	VP_COMPUTE_ONCE_BASELINE = $env:VP_COMPUTE_ONCE_BASELINE
}

$tests = if ($IncludeAcceptance) {
	'LDETRealClipReplaySuite,ComputeOnceRealClipAcceptance'
} else {
	'LDETRealClipReplaySuite'
}

try {
	$env:VP_TEST_GPU = 'hardware'
	if ($Adapter) {
		$env:VP_TEST_ADAPTER = $Adapter
	} else {
		Remove-Item Env:VP_TEST_ADAPTER -ErrorAction SilentlyContinue
	}
	if (-not $AllowSkip) {
		$env:VP_TEST_REQUIRE_GPU = '1'
	} else {
		Remove-Item Env:VP_TEST_REQUIRE_GPU -ErrorAction SilentlyContinue
	}
	$env:VP_DEBUG_COMPUTE_ONCE = '1'
	Remove-Item Env:VP_COMPUTE_ONCE_EXPECT -ErrorAction SilentlyContinue
	Remove-Item Env:VP_COMPUTE_ONCE_BASELINE -ErrorAction SilentlyContinue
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

	$vsArgLine = "`"$dll`" `"/Tests:$tests`" `"/Logger:trx;LogFileName=$trxFileName`" `"/ResultsDirectory:$ResultsDir`""
	$proc = Start-Process -FilePath $vstest -ArgumentList $vsArgLine -NoNewWindow -PassThru
	if (-not $proc.WaitForExit($MaxMinutes * 60 * 1000)) {
		& taskkill.exe /PID $proc.Id /T /F 2>&1 | Out-Null
		$proc.WaitForExit(5000) | Out-Null
		Write-Error "vstest exceeded $MaxMinutes minutes and process tree was terminated"
		exit 1
	}

	if (-not (Test-Path $trxPath)) {
		Write-Error "Expected TRX file not produced: $trxPath"
		exit 1
	}

	$checker = Join-Path $Repo 'tools\check_ldet_replay.py'
	$pyArgs = @('-I', $checker, $trxPath, '--markdown')
	if ($AllowSkip) {
		$pyArgs += '--allow-skip'
	}
	$clipCount = if ($Clips) {
		@($Clips.Split(',') | ForEach-Object { $_.Trim() } | Where-Object { $_ -ne '' }).Count
	} else {
		5
	}
	$expectedClips = $clipCount + $(if ($IncludeAcceptance) { 2 } else { 0 })
	$pyArgs += @('--expected-clips', "$expectedClips")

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
