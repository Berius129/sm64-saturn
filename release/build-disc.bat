@echo off
rem SM64 Saturn: builds the disc image from your own Super Mario 64 (USA) ROM.
rem Drag the ROM onto this file. Needs Docker Desktop. The disc goes to a folder next to the ROM.
setlocal
set VERSION=0.1.0
if "%IMAGE%"=="" set IMAGE=ghcr.io/berius129/sm64-saturn-builder:%VERSION%

if "%~1"=="" (
  echo Drag your Super Mario 64 ^(USA^) ROM onto build-disc.bat.
  pause & exit /b 1
)
where docker >nul 2>nul || (
  echo Docker isn't installed. Get Docker Desktop from https://www.docker.com/products/docker-desktop/ and try again.
  pause & exit /b 1
)
docker info >nul 2>nul || (
  echo Docker isn't running. Start Docker Desktop, wait until it says it's running, and try again.
  pause & exit /b 1
)
set "ROMDIR=%~dp1"
set "ROMDIR=%ROMDIR:~0,-1%"
set "OUT=%~dp1SM64-Saturn"
if not exist "%OUT%" mkdir "%OUT%"
echo Building SM64 Saturn %VERSION% from %~nx1
echo (the first time, Docker downloads the builder: about 1 GB; building takes 10-20 minutes)
docker image inspect %IMAGE% >nul 2>nul || docker pull %IMAGE% || (
  echo Couldn't download %IMAGE%. Check your connection.
  pause & exit /b 1
)
docker run --rm -v "%ROMDIR%:/in:ro" -v "%OUT%:/out" -e "ROM=%~nx1" %IMAGE% || (
  echo The build failed ^(see the messages above^).
  pause & exit /b 1
)
echo.
echo Disc image: %OUT%\sm64sat.cue ^(Mednafen with the 4 MB cart: mednafen -ss.cart extram4 sm64sat.cue^). Don't share it.
explorer "%OUT%"
pause
