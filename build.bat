@echo off
setlocal

set "CONFIG=Debug"
if /I "%~1"=="release" set "CONFIG=Release"

if not exist "%~dp0external\wil\include\wil\resource.h" (
    git -C "%~dp0." submodule update --init
    if errorlevel 1 exit /b %errorlevel%
)

cmake -S . -B build
if errorlevel 1 exit /b %errorlevel%

cmake --build build --config %CONFIG%
exit /b %errorlevel%
