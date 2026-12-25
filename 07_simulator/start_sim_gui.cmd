@echo off
rem ============================================================
rem  WVAT Simulator - desktop window (no browser, no console)
rem
rem  [1] PC direct   : watch -> Bluetooth -> PC  (mode B, recommended)
rem  [2] Phone relay : watch -> phone gateway (mode A, reverse polling)
rem  [3] Local only  : simulate without any watch
rem
rem  In mode 1 the serial port is auto-detected (OV+PING -> OV+PONG).
rem  If the phone still holds the HC-05 link, disconnect it in the
rem  phone app first (HC-05 can only talk to one host at a time).
rem
rem  The window is started with pythonw.exe (no black console).
rem  If it does not appear, run this from a terminal to see errors:
rem    python industrial_sim.py --gui --watch auto
rem ============================================================
title WVAT Simulator - launcher
setlocal
set PYDIR=%USERPROFILE%\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python
set PYW=%PYDIR%\pythonw.exe
cd /d "%~dp0"

echo.
echo   WVAT simulator - desktop window
echo   ---------------------------------------------
echo   [1] PC direct   (watch - Bluetooth - PC)     recommended
echo   [2] Phone relay (phone gateway + this PC)
echo   [3] Local only  (no watch)
echo.
set MODE=
set /p MODE=Choose 1/2/3 [default 1]:
if "%MODE%"=="" set MODE=1
if "%MODE%"=="2" goto phone
if "%MODE%"=="3" goto local

:pc
start "" "%PYW%" -u industrial_sim.py --gui --watch auto --quiet --no-hmi
goto done

:phone
start "" "%PYW%" -u industrial_sim.py --gui --remote http://192.168.43.1:8711 --quiet --no-hmi
goto done

:local
start "" "%PYW%" -u industrial_sim.py --gui --quiet --no-hmi
goto done

:done
exit /b 0
