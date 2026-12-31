@echo off
setlocal

set "CONFIG=Debug"
if /I "%~1"=="release" set "CONFIG=Release"

rem Fetch the submodules (WIL and LIEF) if either is missing.
set "FETCH_SUBMODULES="
if not exist "%~dp0external\wil\include\wil\resource.h" set "FETCH_SUBMODULES=1"
if not exist "%~dp0external\lief\CMakeLists.txt" set "FETCH_SUBMODULES=1"
if defined FETCH_SUBMODULES (
    git -C "%~dp0." submodule update --init
    if errorlevel 1 exit /b %errorlevel%
)

cmake -S . -B build
if errorlevel 1 exit /b %errorlevel%

cmake --build build --config %CONFIG%
exit /b %errorlevel%
