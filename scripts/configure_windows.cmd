@echo off
setlocal EnableExtensions

for %%I in ("%~dp0..") do set "NANE_ROOT=%%~fI"
set "NANE_CONFIG=%~1"
if not defined NANE_CONFIG set "NANE_CONFIG=Release"
set "NANE_ASAN_FLAGS="
set "NANE_COMPACT_FLAGS="
if /I "%~2"=="--compact" (
    if /I not "%NANE_CONFIG%"=="Debug" exit /b 2
    set "NANE_COMPACT_FLAGS=-DNANE_COMPACT_DEBUG=ON"
) else if /I "%NANE_CONFIG%"=="Debug" (
    set "NANE_COMPACT_FLAGS=-DNANE_COMPACT_DEBUG=OFF"
)

if /I "%NANE_CONFIG%"=="Debug" (
    set "NANE_BUILD_DIR=%NANE_ROOT%\build\windows-debug"
    set "NANE_CMAKE_BUILD_TYPE=Debug"
    set "NANE_VALIDATION=ON"
) else if /I "%NANE_CONFIG%"=="Release" (
    set "NANE_BUILD_DIR=%NANE_ROOT%\build\windows-release"
    set "NANE_CMAKE_BUILD_TYPE=Release"
    set "NANE_VALIDATION=OFF"
) else if /I "%NANE_CONFIG%"=="ASan" (
    set "NANE_BUILD_DIR=%NANE_ROOT%\build\windows-asan"
    set "NANE_CMAKE_BUILD_TYPE=RelWithDebInfo"
    set "NANE_VALIDATION=ON"
    rem Preserve MSVC defaults: dependency RAII must unwind on C++ exceptions.
    set NANE_ASAN_FLAGS="-DCMAKE_CXX_FLAGS=/DWIN32 /D_WINDOWS /EHsc /fsanitize=address"
) else (
    echo Usage: %~nx0 [Debug^|Release^|ASan]
    exit /b 2
)

set "NANE_CMAKE=C:\Program Files\CMake\bin\cmake.exe"
if not exist "%NANE_CMAKE%" (
    for %%I in (cmake.exe) do set "NANE_CMAKE=%%~$PATH:I"
)
if not exist "%NANE_CMAKE%" (
    echo CMake was not found.
    exit /b 1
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

set "NANE_NINJA=%NANE_ROOT%\.tools\ninja.exe"
if not exist "%NANE_NINJA%" (
    for %%I in (ninja.exe) do if not "%%~$PATH:I"=="" set "NANE_NINJA=%%~$PATH:I"
)
if not exist "%NANE_NINJA%" (
    echo Downloading Ninja 1.12.1...
    if not exist "%NANE_ROOT%\.tools" mkdir "%NANE_ROOT%\.tools"
    powershell.exe -NoProfile -ExecutionPolicy Bypass -Command ^
        "$ErrorActionPreference='Stop';" ^
        "$zip='%NANE_ROOT%\.tools\ninja-win.zip';" ^
        "Invoke-WebRequest -UseBasicParsing -Uri 'https://github.com/ninja-build/ninja/releases/download/v1.12.1/ninja-win.zip' -OutFile $zip;" ^
        "Expand-Archive -Path $zip -DestinationPath '%NANE_ROOT%\.tools' -Force;" ^
        "Remove-Item $zip"
    if errorlevel 1 exit /b 1
)

call "%NANE_VCVARS%" amd64
if errorlevel 1 exit /b 1

"%NANE_CMAKE%" ^
    -S "%NANE_ROOT%" ^
    -B "%NANE_BUILD_DIR%" ^
    -G Ninja ^
    -DCMAKE_MAKE_PROGRAM="%NANE_NINJA%" ^
    -DCMAKE_BUILD_TYPE="%NANE_CMAKE_BUILD_TYPE%" ^
    -DNANE_ENABLE_VALIDATION="%NANE_VALIDATION%" ^
    -DBUILD_TESTING=ON ^
    %NANE_COMPACT_FLAGS% %NANE_ASAN_FLAGS%

exit /b %errorlevel%
