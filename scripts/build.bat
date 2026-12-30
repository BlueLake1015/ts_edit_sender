@echo off
rem Builds everything and runs the tests: scripts\build.bat 2022|2026 [solution|cmake] [Release|Debug]
setlocal
cd /d "%~dp0.."
set year=%1
set how=%2
if "%year%"=="" set year=2022
if "%how%"=="" set how=solution
set config=%3
if "%config%"=="" set config=Release
set edition=
set folder=2022
if "%year%"=="2026" set folder=18
for %%e in (Enterprise Professional Community BuildTools) do if not defined edition if exist "%ProgramFiles%\Microsoft Visual Studio\%folder%\%%e\VC\Auxiliary\Build\vcvars64.bat" set edition=%%e
if not defined edition (
  echo Visual Studio %year% was not found
  exit /b 1
)
call "%ProgramFiles%\Microsoft Visual Studio\%folder%\%edition%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if "%TseQtDir%"=="" set TseQtDir=C:\Qt\6.8.3\msvc2022_64
if not "%TseFFmpegDir%"=="" set FFMPEG_ROOT=%TseFFmpegDir%

if "%how%"=="cmake" goto cmake
msbuild TsEditSender_vs%year%.sln -m -nologo -v:minimal -p:Configuration=%config% -p:Platform=x64 || exit /b 1
set bin=out\vs%year%\%config%
goto test

:cmake
cmake -G Ninja -S . -B build-%year% -DCMAKE_BUILD_TYPE=%config% -DCMAKE_PREFIX_PATH="%TseQtDir%" %TSE_CMAKE_OPTIONS% || exit /b 1
cmake --build build-%year% || exit /b 1
set PATH=%TseQtDir%\bin;%FFMPEG_ROOT%\bin;%PATH%
ctest --test-dir build-%year% -j 12 --output-on-failure
exit /b %errorlevel%

:test
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\run_tests.ps1 -Folder "%bin%"
exit /b %errorlevel%
