$ErrorActionPreference = 'Continue'
$wt = 'D:\codex\videoprocessor\r2-u5'
$log = 'D:\codex\videoprocessor\r2-u5-build1.log'
$sum = 'D:\codex\videoprocessor\r2-u5-build1.summary.txt'
"PID $PID start $(Get-Date -Format s)" | Set-Content $sum
$slot = $null; $final = 'ABORT'
try {
  while ($true) {
    if (-not (Test-Path 'D:\codex\build-slots\PRIORITY') -and ((Get-PSDrive D).Free/1GB) -gt 40) {
      foreach ($s in 'slot1','slot2') { $d = "D:\codex\build-slots\$s"; cmd /c "mkdir `"$d`" 2>nul 1>nul"; if ($LASTEXITCODE -eq 0) { $slot = $d; break } }
      if ($slot) { "agent=r2-u5 pid=$PID build1 start=$(Get-Date -Format s)" | Set-Content "$slot\owner.txt" -Encoding ascii; break }
    }
    Start-Sleep 60
  }
  "slot $slot taken $(Get-Date -Format s)" | Add-Content $sum
  Get-ChildItem $wt -Recurse -Include *.iobj,*.ipdb -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue
  $env:CL_MPCount = '2'
  Set-Location $wt
  $msb = 'C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\amd64\MSBuild.exe'
  $common = @('/t:Build','/m:4','/p:Configuration=Release','/p:Platform=x64','/p:MagewellSdkRoot=C:\Program Files\MWCaptureSDK 3.3.1.1596\SDKv3','/v:minimal',"/p:SolutionDir=$wt\")
  & $msb src\VideoProcessor-VPRenderer\VideoProcessor-VPRenderer.vcxproj @common *> $log
  $rc1 = $LASTEXITCODE
  "renderer msbuild exit $rc1 $(Get-Date -Format s)" | Add-Content $sum
  if ($rc1 -eq 0) {
    & $msb tools\vp-scale-render\VpScaleRender.vcxproj /t:Build /p:Configuration=Release /p:Platform=x64 /v:minimal *>> $log
    $rc2 = $LASTEXITCODE
    "scalerender msbuild exit $rc2 $(Get-Date -Format s)" | Add-Content $sum
    if ($rc2 -eq 0) { $final = 'DONE' } else { $final = 'FAIL' }
  } else { $final = 'FAIL' }
} catch { "exception $_" | Add-Content $sum; $final = 'FAIL' }
finally {
  if ($slot) { Remove-Item "$slot\owner.txt" -Force -ErrorAction SilentlyContinue; cmd /c "rmdir `"$slot`""; "slot released $(Get-Date -Format s)" | Add-Content $sum }
  $final | Add-Content $sum
}
