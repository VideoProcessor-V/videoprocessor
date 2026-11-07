@echo off
rem Copyright(C) 2026 VP-V contributors
rem SPDX-License-Identifier: GPL-3.0-only
rem Builds tools\td-cli\bin\td_bench.exe (S-16 stage-0 D3D11 GPU microbenchmark; no VP sources, no libraries beyond the Windows SDK).
rem Run from a Visual Studio x64 developer prompt (or after vcvars64.bat); one cl invocation, no solution build.
setlocal
where cl >nul 2>nul || call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
set SRC=%~dp0td_bench
set OUT=%~dp0bin
if not exist "%OUT%" mkdir "%OUT%"
cl /nologo /std:c++17 /EHsc /O2 /W3 /D_CRT_SECURE_NO_WARNINGS "%SRC%\td_bench.cpp" /Fo"%OUT%\\" /Fe"%OUT%\td_bench.exe" /link d3d11.lib dxgi.lib d3dcompiler.lib || exit /b 1
copy /y "%SRC%\td_bench.hlsl" "%OUT%\td_bench.hlsl" >nul
echo built %OUT%\td_bench.exe
