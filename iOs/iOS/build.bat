@echo off
setlocal
pushd "%~dp0"

taskkill /F /IM ios.exe >nul 2>&1

gcc -Wall -Wextra -std=c99 -static -I. main.c proc.c sched.c kernel_ops.c shell.c sched_mod.c boot_splash.c -o ios.exe
set "BUILD_ERR=%errorlevel%"

if %BUILD_ERR%==0 (
    echo Build OK: "%~dp0ios.exe"
) else (
    echo Build FAILED
)

.\ios.exe

popd
exit /b %BUILD_ERR%