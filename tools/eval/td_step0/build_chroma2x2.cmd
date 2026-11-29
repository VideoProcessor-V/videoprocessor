@echo off
rem TD v2 Step 0 chroma 2x2 tool (TD chroma x slot-95 chroma upscale). One translation unit, built against an
rem r2/fix-scaler source export whose src\ holds the scaling.chroma_upscale CPU model (ChromaCfl.h) - rule 24: that model is the
rem specification of the upscaler, so the tool includes it instead of re-implementing it. Same v142 toolset as the harness.
rem Usage: build_chroma2x2.cmd <fix-scaler export root> <output dir> [tool source dir]
rem   e.g. git archive e6458ff04 src | tar -x -C <root>   then   build_chroma2x2.cmd <root> <out>
setlocal
set ROOT=%~1
set OUT=%~2
set HSRC=%~3
if "%HSRC%"=="" set HSRC=%~dp0
if not exist "%OUT%" mkdir "%OUT%"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.29 >nul 2>&1
cl /nologo /std:c++17 /O2 /EHsc /MD /DNDEBUG /DNOMINMAX /W3 /wd4996 ^
  /I "%ROOT%\src" /I "%ROOT%\src\VideoProcessor-Lib" ^
  "%HSRC%\chroma2x2.cpp" /Fo"%OUT%\\" /Fe"%OUT%\chroma2x2.exe" /link /nologo > "%OUT%\build.log" 2>&1
set RC=%ERRORLEVEL%
type "%OUT%\build.log"
echo rc=%RC%
exit /b %RC%
