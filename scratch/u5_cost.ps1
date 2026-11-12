# U5-MEASURE cost chunk runner (scratch). One chunk = one (rate, rep) round of the listed arms in order, under GPU-QUIET.
# Usage: powershell -File u5_cost.ps1 -Rate 24 -Rep 1 [-Arms a,b,c]
param([int]$Rate = 24, [int]$Rep = 1, [string]$Arms = 'ctrl_ewa,cnn_artcnn,cnn_fsrcnnx,c_l4s,h5a,aa_ewa', [string]$Work = 'D:\codex\videoprocessor\r2-u5\cost', [int]$WaitMin = 20)
$ErrorActionPreference = 'Continue'
$tool = 'D:\codex\videoprocessor\r2-u5\x64\Release\VpScaleRender\VpScaleRender.exe'
$dllDir = 'D:\codex\videoprocessor\r2-u5\x64\Release\vprenderer'
$sum = 'D:\codex\videoprocessor\r2-u5\cost-summary.txt'
function Log($m) { for ($i = 0; $i -lt 5; $i++) { try { $fs = [IO.File]::Open($sum, 'Append', 'Write', 'ReadWrite'); $w = New-Object IO.StreamWriter($fs); $w.WriteLine(("{0} {1}" -f (Get-Date -Format s), $m)); $w.Close(); $fs.Close(); return } catch { Start-Sleep -Milliseconds 200 } } }
function TryLock($p) { cmd /c "mkdir `"$p`" 2>nul 1>nul"; return ($LASTEXITCODE -eq 0) }
function Cpu() { [math]::Round((Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples 10 | ForEach-Object { $_.CounterSamples[0].CookedValue } | Measure-Object -Average).Average, 0) }
function Gpu() { (& nvidia-smi --query-gpu=utilization.gpu,memory.used,clocks.sm,temperature.gpu,power.draw --format=csv,noheader) }
$armList = $Arms -split ','
$slot = $null; $quiet = $false; $final = 'ABORT'; $started = $null
try {
    Log "CHUNK rate=$Rate rep=$Rep pid=$PID arms=$Arms"
    $dl = (Get-Date).AddMinutes($WaitMin)
    while (-not $quiet -and (Get-Date) -lt $dl) {
        $h = (Get-Date).TimeOfDay
        $blockedWindow = ($h -ge [TimeSpan]::FromHours(4.75) -and $h -lt [TimeSpan]::FromHours(7))
        if (-not $blockedWindow -and -not (Test-Path 'D:\codex\build-slots\PRIORITY') -and -not (Test-Path 'D:\codex\GPU-QUIET')) {
            $cpu = Cpu
            if ($cpu -lt 30) {
                foreach ($s in 't4', 't5') { if (TryLock "D:\codex\test-slots\$s") { $slot = $s; break } }
                if ($slot) {
                    if (TryLock 'D:\codex\GPU-QUIET') {
                        $quiet = $true; $started = Get-Date
                        "agent=r2-u5 pid=$PID start=$(Get-Date -Format s) planned_end=$((Get-Date).AddMinutes(14).ToString('s'))" | Set-Content 'D:\codex\GPU-QUIET\owner.txt' -Encoding ascii
                    } else { cmd /c "rmdir `"D:\codex\test-slots\$slot`""; $slot = $null }
                }
            } else { Log "cpu $cpu% >= 30, waiting" }
        }
        if (-not $quiet) { Start-Sleep 60 }
    }
    if (-not $quiet) { Log 'CONTENDED: no quiet window'; throw 'contended' }
    Log "GPU-QUIET taken, slot $slot"
    $env:VP_TEST_SHADER_DIR = $dllDir; $env:VP_TEST_ADAPTER = 'NVIDIA'; $env:VP_TEST_GPU = 'hardware'
    foreach ($a in $armList) {
        $nm = "${a}_${Rate}_r$Rep"
        $job = "$Work\$nm\job.txt"
        $cpu0 = Cpu
        Log "$nm start cpu=$cpu0% gpu(util,memMiB,smMHz,C,W)=$(Gpu)"
        $p = Start-Process -FilePath $tool -ArgumentList $job -WorkingDirectory $Work -PassThru -WindowStyle Minimized -RedirectStandardOutput "$Work\$nm.stdout.txt"
        Log "$nm VpScaleRender PID $($p.Id)"
        if (-not $p.WaitForExit(4.5 * 60 * 1000)) { Log "TIMEOUT $nm"; Stop-Process -Id $p.Id -Force }
        $rc = $p.ExitCode
        Log "$nm done rc=$rc gpu(util,memMiB,smMHz,C,W)=$(Gpu)"
        Start-Sleep 3
    }
    $final = 'DONE'
} catch { Log "exception: $_"; $final = 'FAIL' } finally {
    if ($quiet) {
        Remove-Item 'D:\codex\GPU-QUIET\owner.txt' -ErrorAction SilentlyContinue; cmd /c "rmdir `"D:\codex\GPU-QUIET`""
        Log "GPU-QUIET released start=$($started.ToString('s')) end=$(Get-Date -Format s) dirGone=$(-not (Test-Path 'D:\codex\GPU-QUIET')) ownerGone=$(-not (Test-Path 'D:\codex\GPU-QUIET\owner.txt'))"
    }
    if ($slot) { cmd /c "rmdir `"D:\codex\test-slots\$slot`""; Log "slot $slot released gone=$(-not (Test-Path "D:\codex\test-slots\$slot"))" }
    Log "CHUNK $final rate=$Rate rep=$Rep"
}
