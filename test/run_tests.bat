@echo off
REM run_tests.bat - build and run the JSON parsing host tests on Windows.
REM
REM Needs a C++17 g++ on PATH (e.g. MinGW-w64 / MSYS2, or the toolchain that
REM ships with many Arduino setups). No make required. Double-click it, or run
REM it from a terminal. The window stays open at the end so you can read the
REM results.

REM Run from this script's own folder, so double-clicking works.
cd /d "%~dp0"

where g++ >nul 2>nul
if errorlevel 1 (
  echo ERROR: g++ not found on PATH.
  echo Install MinGW-w64 / MSYS2 and add its bin folder to PATH, then retry.
  echo.
  pause
  exit /b 1
)

REM Headers may be in the project root ^(..^) or under ..\src - search both.
set FLAGS=-std=c++17 -O0 -Wall -I. -I.. -I..\src

set RC=0

echo ------------------------------------------------------------
echo Building JSON regression suite ...
g++ %FLAGS% json_harness.cpp -o json_harness.exe
if errorlevel 1 ( echo BUILD FAILED: json_harness.cpp & set RC=1 & goto :origin )
echo Running JSON regression suite:
json_harness.exe
if errorlevel 1 set RC=1

:origin
echo ------------------------------------------------------------
echo Building origin check suite ...
g++ %FLAGS% origin_harness.cpp -o origin_harness.exe
if errorlevel 1 ( echo BUILD FAILED: origin_harness.cpp & set RC=1 & goto :result )
echo Running origin check suite:
origin_harness.exe
if errorlevel 1 set RC=1

:result
echo ------------------------------------------------------------
echo Building result answer suite ...
g++ %FLAGS% result_harness.cpp -o result_harness.exe
if errorlevel 1 ( echo BUILD FAILED: result_harness.cpp & set RC=1 & goto :crc )
echo Running result answer suite:
result_harness.exe
if errorlevel 1 set RC=1

:marker
echo ------------------------------------------------------------
echo Building firmware marker suite ...
g++ %FLAGS% marker_harness.cpp -o marker_harness.exe
if errorlevel 1 ( echo BUILD FAILED: marker_harness.cpp & set RC=1 & goto :done )
echo Running firmware marker suite:
marker_harness.exe
if errorlevel 1 set RC=1

:crc
echo ------------------------------------------------------------
echo Building image CRC suite ...
g++ %FLAGS% crc_harness.cpp -o crc_harness.exe
if errorlevel 1 ( echo BUILD FAILED: crc_harness.cpp & set RC=1 & goto :done )
echo Running image CRC suite:
crc_harness.exe
if errorlevel 1 set RC=1

:done
echo ------------------------------------------------------------
if "%RC%"=="0" (
  echo ALL TESTS PASSED.
) else (
  echo SOME TESTS FAILED ^(see output above^).
)
echo.
REM Keep the window open for double-click users; the VSCode task passes an
REM argument to skip the pause so the integrated terminal does not block.
if "%~1"=="" pause
exit /b %RC%