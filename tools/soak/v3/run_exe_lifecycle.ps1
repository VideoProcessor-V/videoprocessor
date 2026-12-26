param(
    [Parameter(Mandatory = $true)][string]$ExePath,
    [Parameter(Mandatory = $true)][string]$VpLogPath,
    [Parameter(Mandatory = $true)][string]$CfgPath,
    [Parameter(Mandatory = $true)][string]$VirtualCaptureCfg,
    [string]$DefaultCfg = "",
    [string]$CaptureDevice = "VP-V Virtual Test Capture [VIRTUAL CAPTURE]",
    [int]$Cycles = 20,
    [int]$MinFramesShown = 5,
    [double]$StartupWaitSec = 15.0,
    [double]$SettleSec = 2.0,
    [double]$CloseTimeoutSec = 15.0,
    [string]$HookProfileSwitch = "",
    [string]$HookConfigApply = "",
    [string]$HookForceRendererFail = "",
    [string]$GpuAdapter = "",
    [double]$MaxDropRatio = 0.01,
    [switch]$AllowUnverifiedDev,
    [switch]$AllowDirtyDev,
    [string]$ReportJson = "exe_lifecycle_report.json"
)

$ErrorActionPreference = "Stop"

# Locate KiCad bundled Python 3 first (no extra packages needed; script is stdlib-only),
# falling back cleanly to `python` on PATH.
$kicadPy = "C:\Program Files\KiCad\9.0\bin\python.exe"
if (Test-Path -LiteralPath $kicadPy) {
    $pythonExe = $kicadPy
} else {
    $cmd = Get-Command python -ErrorAction Stop
    $pythonExe = $cmd.Source
}

$scriptPath = Join-Path $PSScriptRoot "test_exe_lifecycle.py"
if (-not (Test-Path -LiteralPath $scriptPath)) {
    throw "Missing lifecycle suite script: $scriptPath"
}

$pyArgs = @(
    "-I",
    $scriptPath,
    "--exe", $ExePath,
    "--vp-log", $VpLogPath,
    "--cfg-path", $CfgPath,
    "--virtual-capture-cfg", $VirtualCaptureCfg,
    "--capture-device", $CaptureDevice,
    "--cycles", "$Cycles",
    "--min-frames-shown", "$MinFramesShown",
    "--startup-wait-sec", "$StartupWaitSec",
    "--settle-sec", "$SettleSec",
    "--close-timeout-sec", "$CloseTimeoutSec",
    "--report", $ReportJson
)

if ($DefaultCfg -ne "") { $pyArgs += @("--default-cfg", $DefaultCfg) }
if ($HookProfileSwitch -ne "") { $pyArgs += @("--hook-profile-switch", $HookProfileSwitch) }
if ($HookConfigApply -ne "") { $pyArgs += @("--hook-config-apply", $HookConfigApply) }
if ($HookForceRendererFail -ne "") { $pyArgs += @("--hook-force-renderer-fail", $HookForceRendererFail) }
if ($GpuAdapter -ne "") { $pyArgs += @("--gpu-adapter", $GpuAdapter) }
$pyArgs += @("--max-drop-ratio", "$MaxDropRatio")
if ($AllowUnverifiedDev) { $pyArgs += @("--allow-unverified-dev") }
if ($AllowDirtyDev) { $pyArgs += @("--allow-dirty-dev") }

& $pythonExe @pyArgs
exit $LASTEXITCODE
