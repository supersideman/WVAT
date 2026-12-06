@echo off
rem ============================================================
rem  WVAT simulator - REVERSE polling mode (recommended)
rem
rem  The phone hosts a tiny sync service on port 8711; this PC
rem  connects to it every 200 ms to push plant status and pull
rem  pending commands. Works without touching Windows Firewall.
rem
rem  Before running:
rem    1) Phone: turn on hotspot (its IP is usually 192.168.43.1)
rem    2) PC:   connect to that hotspot
rem    3) Phone: open WVAT Go, connect the watch (service starts)
rem
rem  If the phone IP differs, pass it as an argument:
rem    start_sim_remote.cmd http://192.168.43.1:8711
rem ============================================================
title WVAT Simulator (reverse polling)
set PY=%USERPROFILE%\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe
cd /d "%~dp0"

set TARGET=%1
if "%TARGET%"=="" set TARGET=http://192.168.43.1:8711

echo.
echo   WVAT simulator - reverse polling
echo   ---------------------------------
echo   Syncing to: %TARGET%
echo   (the phone must be running WVAT Go with the watch connected)
echo   Stop with Ctrl+C
echo.

"%PY%" -u industrial_sim.py --remote %TARGET%
echo.
pause
