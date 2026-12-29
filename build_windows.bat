@echo off
rem build_windows.bat - build the KrakenSDR v2 suite on Windows (the
rem install.sh of the Windows build): installs MSYS2 if it isn't there (no
rem administrator rights needed), then runs windows\build.sh in its UCRT64
rem environment - packages, librtlsdr fork, heimdall.exe, kraken_doa.exe, the
rem decoder plugins and krakensdr.exe. Start the stack afterwards with run.bat.
rem
rem   build_windows.bat              build (incremental)
rem   build_windows.bat clean        clean rebuild
rem   set JOBS=4 / set MSYS2_ROOT=D:\msys64 before running to override
rem   set WIN_MARCH=-march=x86-64-v2 for a CPU without AVX2 (WINDOWS.md)
setlocal
cd /d "%~dp0"
rem the build scripts print UTF-8 (check marks, arrows)
chcp 65001 >nul

rem the folder comes back in a file: PowerShell writes its errors to stdout, so
rem reading its output here (for /f) would hide them
set "MSYS2_DIR="
set "MSYS2_RESULT=%TEMP%\kraken_msys2_%RANDOM%%RANDOM%.txt"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0windows\setup_msys2.ps1" -ResultFile "%MSYS2_RESULT%"
set "CODE=%errorlevel%"
if exist "%MSYS2_RESULT%" (
    for /f "usebackq tokens=1,* delims==" %%a in ("%MSYS2_RESULT%") do if "%%a"=="MSYS2_ROOT" set "MSYS2_DIR=%%b"
    del "%MSYS2_RESULT%"
)
if not defined MSYS2_DIR (
    echo.
    echo Error: MSYS2 could not be found or installed, exit code %CODE% - the reason is above.
    echo You can also install it yourself: https://www.msys2.org, into %SystemDrive%\msys64, then
    echo run build_windows.bat again. More in WINDOWS.md, Troubleshooting.
    goto :fail
)

if /i "%~1"=="clean" set CLEAN=1
set MSYSTEM=UCRT64
set CHERE_INVOKING=1
"%MSYS2_DIR%\usr\bin\bash.exe" -lc "windows/build.sh"
rem not "if errorlevel 1": the code of a program Windows stopped is negative
set "CODE=%errorlevel%"
if not "%CODE%"=="0" (
    echo.
    echo Error: windows/build.sh ended with exit code %CODE%
    goto :fail
)
echo.
echo Done. Start the stack with run.bat
endlocal
exit /b 0

:fail
echo.
echo Build FAILED - see the messages above.
endlocal
pause
exit /b 1
