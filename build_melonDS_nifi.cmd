@echo off
rem Builds a melonDS_Nifi release into build\release-nifi\package, and zips it into release\. Nothing else in release\ is touched,
rem so a copy of melonDS run from release\melonDS_Nifi keeps its settings, saves and logs:
rem   melonDS.exe with the Qt, SDL and other MSYS2 DLLs it needs beside it (windeployqt6, then every other DLL it imports),
rem   firmware\esp32-uds-bridge-<ver>-uds-esp32s3.bin, the ESP32-S3 board's firmware (the uds line, the one with the DS side),
rem   firmware\uds-esp32-setup.exe, the flasher, which picks that image up from beside itself.
rem
rem   build_melonDS_nifi.cmd          everything
rem   build_melonDS_nifi.cmd nofw     melonDS only: no firmware or flasher (no ESP-IDF or VC-Adapter needed)
rem
rem Needs MSYS2's UCRT64 environment with melonDS's packages (BUILD.md: cmake, ninja, Qt 6, SDL2, ...); for the firmware, ESP-IDF
rem v6.1 and VC-Adapter's checkout (its firmware\esp32-uds-bridge\package-release-bin.ps1 and tools\). Set any of the paths below
rem before running this to override them. MSYS2's path must not contain spaces.
setlocal EnableExtensions EnableDelayedExpansion

if not defined MSYS2 set "MSYS2=E:\msys64"
if not defined VC_ADAPTER set "VC_ADAPTER=E:\bridge-firmware\VC-Adapter"
if not defined IDF_61 set "IDF_61=E:\Espressif\frameworks\esp-idf-v6.1"
if not defined IDF_TOOLS_PATH set "IDF_TOOLS_PATH=E:\Espressif"
rem The Python ESP-IDF 6.1's environment was made with (E:\Espressif\python_env\idf6.1_py3.12_env): it has to come first on PATH.
if not defined IDF_PYTHON set "IDF_PYTHON=%LOCALAPPDATA%\Programs\Python\Python312"

set "ROOT=%~dp0"
set "ROOT=%ROOT:~0,-1%"
set "BUILD=%ROOT%\build\release-nifi"
set "OUT=%BUILD%\package"
set "UCRT=%MSYS2%\ucrt64\bin"
set "WITH_FW=1"
if /i "%~1"=="nofw" set "WITH_FW=0"

if not exist "%UCRT%\gcc.exe" (
    echo MSYS2's UCRT64 compiler is not at %UCRT%: set MSYS2 to where MSYS2 is installed.
    exit /b 1
)

echo == Cleaning %OUT%
if exist "%OUT%" rmdir /s /q "%OUT%"
mkdir "%OUT%" || exit /b 1
if not exist "%ROOT%\release" mkdir "%ROOT%\release"

if "%WITH_FW%"=="1" (
    if not exist "%VC_ADAPTER%\firmware\esp32-uds-bridge\package-release-bin.ps1" (
        echo VC-Adapter is not at %VC_ADAPTER%: set VC_ADAPTER, or run with nofw.
        exit /b 1
    )
    mkdir "%OUT%\firmware"
    rem Before MSYS2 goes on PATH: ESP-IDF brings its own CMake, Ninja and Python.
    echo == Firmware: the uds line for the ESP32-S3 ^(ESP-IDF 6.1^)
    powershell -NoProfile -ExecutionPolicy Bypass -Command "$ErrorActionPreference = 'Stop'; try { $env:PATH = '%IDF_PYTHON%;' + $env:PATH; . '%IDF_61%\export.ps1' | Out-Null; if (-not (Get-Command idf.py -ErrorAction SilentlyContinue)) { throw 'ESP-IDF 6.1 did not set up (idf.py not found): check IDF_61, IDF_TOOLS_PATH and IDF_PYTHON' }; & '%VC_ADAPTER%\firmware\esp32-uds-bridge\package-release-bin.ps1' -Line uds -Chip esp32s3 -OutputDir '%OUT%\firmware'; exit 0 } catch { Write-Host $_; exit 1 }"
    if errorlevel 1 (
        echo The firmware build failed.
        exit /b 1
    )
)

set "PATH=%UCRT%;%PATH%"

if "%WITH_FW%"=="1" (
    echo == Flasher: uds-esp32-setup
    cmake -S "%VC_ADAPTER%\tools" -B "%BUILD%\tools" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=gcc -DCMAKE_EXE_LINKER_FLAGS=-static || exit /b 1
    cmake --build "%BUILD%\tools" --target uds-esp32-setup || exit /b 1
    copy /y "%BUILD%\tools\uds-esp32-setup.exe" "%OUT%\firmware\" >nul || exit /b 1
)

echo == melonDS
cmake -S "%ROOT%" -B "%BUILD%\melonDS" -G Ninja -DCMAKE_BUILD_TYPE=Release -DUSE_QT6=ON || exit /b 1
cmake --build "%BUILD%\melonDS" || exit /b 1
copy /y "%BUILD%\melonDS\melonDS.exe" "%OUT%\" >nul || exit /b 1

echo == Qt's DLLs and plugins
windeployqt6 --release --no-translations --no-system-d3d-compiler --no-opengl-sw "%OUT%\melonDS.exe" >nul || exit /b 1

rem MSYS2's SDL2 is now sdl2-compat, which loads SDL3.dll by name at run time: no import table lists it, so it is copied here.
if exist "%UCRT%\SDL2.dll" copy /y "%UCRT%\SDL2.dll" "%OUT%\" >nul
findstr /m /c:"SDL3.dll" "%OUT%\SDL2.dll" >nul 2>nul
if not errorlevel 1 (
    echo == SDL3.dll, for sdl2-compat
    copy /y "%UCRT%\SDL3.dll" "%OUT%\" >nul || exit /b 1
)

echo == The other DLLs from MSYS2
rem Every DLL that melonDS.exe, or a DLL or plugin already copied, imports from UCRT64, until a pass finds none missing.
:deps
set "COPIED=0"
for /r "%OUT%" %%f in (*.exe *.dll) do (
    for /f "tokens=3" %%d in ('objdump -p "%%~f" ^| findstr /c:"DLL Name:"') do (
        if not exist "%OUT%\%%d" if exist "%UCRT%\%%d" (
            copy /y "%UCRT%\%%d" "%OUT%\" >nul
            echo    %%d
            set "COPIED=1"
        )
    )
)
if "!COPIED!"=="1" goto deps

copy /y "%ROOT%\LICENSE" "%OUT%\LICENSE.txt" >nul
if exist "%ROOT%\nifi-release\README.txt" copy /y "%ROOT%\nifi-release\README.txt" "%OUT%\README-NiFi.txt" >nul

set "TAG=dev"
for /f %%h in ('git -C "%ROOT%" rev-parse --short HEAD 2^>nul') do set "TAG=%%h"
git -C "%ROOT%" diff --quiet HEAD -- 2>nul || set "TAG=!TAG!-dirty"
set "ZIP=%ROOT%\release\melonDS_Nifi-!TAG!.zip"
echo == Zipping into !ZIP!
powershell -NoProfile -Command "Compress-Archive -Path '%OUT%\*' -DestinationPath '!ZIP!' -Force" || exit /b 1

echo.
echo Done: %OUT%
echo       !ZIP!
if "%WITH_FW%"=="0" echo       ^(no firmware or flasher: built with nofw^)
exit /b 0
