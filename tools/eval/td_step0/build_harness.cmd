@echo off
rem TD v2 Step 0 harness: one translation unit (+ the shared camera fitter's sources when built with /DTD_HAS_OPT),
rem the test project's v142 toolset and flags (see header of td_step0_harness.cpp).
rem libplacebo = the test project's DEFAULT ("standard", libplacebo-360, no VP_LIBPLACEBO_BETA), as TdV2 GPU tests use.
rem The 360 import library is a generated build artefact (not in git): pass its path as arg 3 or set VP_PL360_LIB.
rem Usage: build_harness.cmd <headers repo root> <output dir> [libplacebo-360.lib] [harness source dir] [extra cl defines] [second include root]
rem   e.g. the r2-td harness against the opt track's production headers (Fable arms, camera step, settings mapping), with
rem   r2-td's own test-support header (v2\tests\TdV2EvalInputs.h) found in the second root (searched AFTER the first):
rem   build_harness.cmd D:\codex\videoprocessor\r2-td-opt <out> <lib> D:\codex\videoprocessor\r2-td\tools\eval\td_step0 /DTD_HAS_OPT D:\codex\videoprocessor\r2-td
setlocal
set ROOT=%~1
set OUT=%~2
set PLLIB=%~3
set HSRC=%~4
set DEFS=%~5
set ROOT2=%~6
if "%ROOT%"=="" set ROOT=%~dp0..\..\..
if "%OUT%"=="" set OUT=%ROOT%\x64\td_step0
if "%PLLIB%"=="" set PLLIB=%VP_PL360_LIB%
if "%PLLIB%"=="" set PLLIB=%ROOT%\3rdparty\libplacebo\lib\libplacebo-360.lib
if "%HSRC%"=="" set HSRC=%ROOT%\tools\eval\td_step0
set INC2=
if not "%ROOT2%"=="" set INC2=/I "%ROOT2%\src"
set GM=
set CAM=
echo %DEFS% | findstr /C:"TD_HAS_OPT" >nul
if not errorlevel 1 set GM=%ROOT%\src\VP-V\modules\motion\estimation\global_model
if defined GM set CAM="%GM%\GlobalModelFit.cpp" "%GM%\GlobalModelGeometry.cpp" "%GM%\GlobalModelObjects.cpp" "%GM%\GlobalModelTemporal.cpp" "%GM%\StaticHypothesis.cpp" "%GM%\DynamicTexture.cpp" "%GM%\GlobalModelMeasurement.cpp" "%GM%\GlobalModelSearchHints.cpp"
if not exist "%OUT%" mkdir "%OUT%"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.29 >nul 2>&1
cl /nologo /std:c++17 /O2 /EHsc /MD /DNDEBUG /DNOMINMAX /W3 /wd4996 %DEFS% ^
  /I "%ROOT%\src" /I "%ROOT%\src\VideoProcessor-Lib" /I "%ROOT%\3rdparty\libplacebo\include" %INC2% ^
  "%HSRC%\td_step0_harness.cpp" %CAM% /Fo"%OUT%\\" /Fe"%OUT%\td_step0_harness.exe" ^
  /link /nologo "%PLLIB%" d3d11.lib dxgi.lib > "%OUT%\build.log" 2>&1
set RC=%ERRORLEVEL%
copy /y "%ROOT%\3rdparty\libplacebo\bin\*.dll" "%OUT%\" >nul
type "%OUT%\build.log"
echo rc=%RC%
exit /b %RC%
