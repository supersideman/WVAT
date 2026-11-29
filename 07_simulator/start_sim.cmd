@echo off
rem ============================================================
rem  WVAT Industrial Simulator - double-click launcher
rem
rem  Simulates a sealed process chamber that people cannot enter:
rem  4 actuators (pump / heater / inlet / outlet), 4 sensors
rem  (temperature / pressure / level / gas), threshold alarms and
rem  fail-safe when the terminal goes silent for 10 seconds.
rem
rem  HTTP API on port 8710 (0.0.0.0 so a phone can reach it too).
rem ============================================================
title WVAT Industrial Simulator
set PY=%USERPROFILE%\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe
cd /d "%~dp0"

echo.
echo   WVAT industrial simulator
echo   -------------------------
echo   API: http://127.0.0.1:8710/status
echo   Stop with Ctrl+C
echo.

"%PY%" -u industrial_sim.py --port 8710 %*
echo.
pause
