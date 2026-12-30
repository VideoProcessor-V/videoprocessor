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
    [double]$SteadySec = 20.0,
    [double]$ColdStartupLimitSec = 15.0,
    [double]$StartupMaxFirstFrameMs = 0.0,
    [double]$StartupMaxStallMs = 0.0,
    [int]$StartupMaxDrops = -1,
    [double]$SourceSwitchDelaySec = 4.0,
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
    "--steady-sec", "$SteadySec",
    "--cold-startup-limit-sec", "$ColdStartupLimitSec",
    "--startup-max-first-frame-ms", "$StartupMaxFirstFrameMs",
    "--startup-max-stall-ms", "$StartupMaxStallMs",
    "--startup-max-drops", "$StartupMaxDrops",
    "--source-switch-delay-sec", "$SourceSwitchDelaySec",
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

# F4-04: Clear inherited soak/override env vars unless explicitly set by this script / child harness.
foreach ($envName in @(
    "VP_TEST_ADAPTER",
    "VP_VIRTUAL_CAPTURE_CONFIG",
    "VP_VPV_SOAK_OUTPUT_CAPTURE_PATH",
    "VP_VPV_SOAK_OUTPUT_CAPTURE_MAX_FRAMES",
    "VP_TEST_SHADER_CACHE_DIR"
)) {
    Remove-Item -Path "Env:$envName" -ErrorAction SilentlyContinue
}

& $pythonExe @pyArgs
if ($null -eq $LASTEXITCODE) {
    exit 1
} else {
    exit $LASTEXITCODE
}
