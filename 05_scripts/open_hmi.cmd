@echo off
rem ============================================================
rem  WVAT - open the HMI dashboard (desktop shortcut target)
rem
rem  1) if the dashboard is already answering -> just open it
rem  2) if not -> start the simulator (reverse polling) then open it
rem
rem  Optional argument: phone sync URL, default http://192.168.43.1:8711
rem ============================================================
title WVAT HMI
setlocal
set PY=%USERPROFILE%\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe
set TARGET=%1
if "%TARGET%"=="" set TARGET=http://192.168.43.1:8711
cd /d "%~dp0..\07_simulator"
if errorlevel 1 goto nodir

rem --- is the panel already up? (api/state answers within 2s) ---
powershell -NoProfile -Command "try { Invoke-WebRequest -Uri 'http://127.0.0.1:8712/api/state' -UseBasicParsing -TimeoutSec 2 | Out-Null; exit 0 } catch { exit 1 }"
if not errorlevel 1 goto open

echo Starting simulator + HMI ...
start "WVAT Sim" "%PY%" -u industrial_sim.py --remote %TARGET% --hmi 8712
timeout /t 2 /nobreak >nul

:open
start "" http://127.0.0.1:8712
exit /b 0

:nodir
echo [ERROR] cannot find 07_simulator folder next to this script.
pause
exit /b 1
