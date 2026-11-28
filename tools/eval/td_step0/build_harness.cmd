@echo off
rem TD v2 Step 0 harness: one translation unit, the test project's v142 toolset and flags (see header of td_step0_harness.cpp).
rem libplacebo = the test project's DEFAULT ("standard", libplacebo-360, no VP_LIBPLACEBO_BETA), as TdV2 GPU tests use.
rem The 360 import library is a generated build artefact (not in git): pass its path as arg 3 or set VP_PL360_LIB.
rem Usage: build_harness.cmd <repo root> <output dir> [libplacebo-360.lib]
setlocal
set ROOT=%~1
set OUT=%~2
set PLLIB=%~3
if "%ROOT%"=="" set ROOT=%~dp0..\..\..
if "%OUT%"=="" set OUT=%ROOT%\x64\td_step0
if "%PLLIB%"=="" set PLLIB=%VP_PL360_LIB%
if "%PLLIB%"=="" set PLLIB=%ROOT%\3rdparty\libplacebo\lib\libplacebo-360.lib
if not exist "%OUT%" mkdir "%OUT%"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.29 >nul 2>&1
cl /nologo /std:c++17 /O2 /EHsc /MD /DNDEBUG /DNOMINMAX /W3 /wd4996 ^
  /I "%ROOT%\src" /I "%ROOT%\src\VideoProcessor-Lib" /I "%ROOT%\3rdparty\libplacebo\include" ^
  "%ROOT%\tools\eval\td_step0\td_step0_harness.cpp" /Fo"%OUT%\\" /Fe"%OUT%\td_step0_harness.exe" ^
  /link /nologo "%PLLIB%" d3d11.lib dxgi.lib > "%OUT%\build.log" 2>&1
set RC=%ERRORLEVEL%
copy /y "%ROOT%\3rdparty\libplacebo\bin\*.dll" "%OUT%\" >nul
type "%OUT%\build.log"
echo rc=%RC%
exit /b %RC%
