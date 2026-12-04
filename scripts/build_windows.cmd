@echo off
setlocal EnableExtensions

for %%I in ("%~dp0..") do set "NANE_ROOT=%%~fI"
set "NANE_CONFIG=%~1"
if not defined NANE_CONFIG set "NANE_CONFIG=Release"

if /I "%NANE_CONFIG%"=="Debug" (
    set "NANE_BUILD_DIR=%NANE_ROOT%\build\windows-debug"
) else if /I "%NANE_CONFIG%"=="Release" (
    set "NANE_BUILD_DIR=%NANE_ROOT%\build\windows-release"
) else if /I "%NANE_CONFIG%"=="ASan" (
    set "NANE_BUILD_DIR=%NANE_ROOT%\build\windows-asan"
) else (
    echo Usage: %~nx0 [Debug^|Release^|ASan]
    exit /b 2
)

if not exist "%NANE_BUILD_DIR%\build.ninja" (
    call "%NANE_ROOT%\scripts\configure_windows.cmd" "%NANE_CONFIG%"
    if errorlevel 1 exit /b 1
)

set "NANE_CMAKE=C:\Program Files\CMake\bin\cmake.exe"
if not exist "%NANE_CMAKE%" (
    for %%I in (cmake.exe) do set "NANE_CMAKE=%%~$PATH:I"
)

set "NANE_VCVARS="
for %%E in (Community Professional Enterprise BuildTools) do (
    if exist "%ProgramFiles%\Microsoft Visual Studio\2022\%%E\VC\Auxiliary\Build\vcvars64.bat" (
        set "NANE_VCVARS=%ProgramFiles%\Microsoft Visual Studio\2022\%%E\VC\Auxiliary\Build\vcvars64.bat"
    )
)
if not defined NANE_VCVARS (
    echo Visual Studio 2022 C++ tools were not found.
    exit /b 1
)
call "%NANE_VCVARS%" amd64
if errorlevel 1 exit /b 1

"%NANE_CMAKE%" --build "%NANE_BUILD_DIR%" --parallel
if errorlevel 1 exit /b 1

"%NANE_CMAKE%" --build "%NANE_BUILD_DIR%" --target test
exit /b %errorlevel%
