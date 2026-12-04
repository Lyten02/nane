@echo off
setlocal EnableExtensions

for %%I in ("%~dp0..") do set "NANE_ROOT=%%~fI"
set "NANE_EXE=%NANE_ROOT%\build\windows-release\bin\nane_icon_tool.exe"

if not exist "%NANE_EXE%" (
    call "%NANE_ROOT%\scripts\build_windows.cmd" Release
    if errorlevel 1 exit /b 1
)

pushd "%NANE_ROOT%"
"%NANE_EXE%" %*
set "NANE_EXIT=%errorlevel%"
popd
exit /b %NANE_EXIT%
