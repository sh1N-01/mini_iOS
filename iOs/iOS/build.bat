@echo off
gcc -Wall -Wextra -static main.c -o ios.exe
if %errorlevel%==0 (echo Build OK: ios.exe) else (echo Build FAILED)
