@echo off
rem ============================================================
rem  WVAT Simulator + HMI (visual dashboard)
rem
rem  Double-click this file:
rem    1) starts the simulator in reverse-polling mode
rem    2) opens the browser dashboard at http://127.0.0.1:8712
rem
rem  Before running:
rem    - Phone hotspot on, PC connected to it
rem    - Phone: WVAT Go open, watch connected
rem
rem  If the phone IP differs, pass it as an argument:
rem    start_sim_hmi.cmd http://192.168.43.1:8711
rem ============================================================
title WVAT Simulator + HMI
set PY=%USERPROFILE%\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe
cd /d "%~dp0"

set TARGET=%1
if "%TARGET%"=="" set TARGET=http://192.168.43.1:8711

echo.
echo   WVAT simulator + HMI
echo   --------------------
echo   Sync to : %TARGET%
echo   Panel   : http://127.0.0.1:8712
echo   (keep this window open; close it to stop)
echo.

start "WVAT Sim" "%PY%" -u industrial_sim.py --remote %TARGET% --hmi 8712
timeout /t 2 /nobreak >nul
start "" http://127.0.0.1:8712

echo   Dashboard opened in your browser.
echo   Stop with Ctrl+C in the "WVAT Sim" window.
echo.
pause
