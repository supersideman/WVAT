@echo off
rem ============================================================
rem  WVAT Simulator - desktop window (no browser)
rem
rem  [1] PC direct   : watch -> Bluetooth -> PC  (mode B, recommended)
rem  [2] Phone relay : watch -> phone gateway (mode A, reverse polling)
rem  [3] Local only  : simulate without any watch
rem
rem  In mode 1 the serial port is auto-detected (OV+PING -> OV+PONG).
rem  If the phone still holds the HC-05 link, disconnect it in the
rem  phone app first (HC-05 can only talk to one host at a time).
rem ============================================================
title WVAT Simulator (desktop)
setlocal
set PY=%USERPROFILE%\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe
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
"%PY%" -u industrial_sim.py --gui --watch auto --quiet --no-hmi
goto done

:phone
"%PY%" -u industrial_sim.py --gui --remote http://192.168.43.1:8711 --quiet --no-hmi
goto done

:local
"%PY%" -u industrial_sim.py --gui --quiet --no-hmi
goto done

:done
if errorlevel 1 pause
