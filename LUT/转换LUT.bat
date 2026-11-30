@echo off
setlocal enabledelayedexpansion
title Luminol LUT Baker
set "BASE=%~dp0"
set "SRC=%BASE%Folder"
set "OUT=%BASE%"
if not exist "%SRC%" (
  echo [ERROR] Folder not found: %SRC%
  pause
  exit /b 1
)
set "PY="
where py >nul 2>nul
if not errorlevel 1 set "PY=py -3.13"
if not defined PY (
  where python >nul 2>nul
  if not errorlevel 1 set "PY=python"
)
if not defined PY (
  echo [ERROR] Python not found. Please install Python 3 first.
  pause
  exit /b 1
)
echo # Lumix DC-S5 High-Precision 33x33x33 LUT Manifest (FAT32 8.3)> "%OUT%S5L.TXT"
set /a i=0
for /f "delims=" %%F in ('dir /b /a-d /on "%SRC%\*.cube" "%SRC%\*.vlt" 2^>nul') do (
  set /a i+=1
  set "NUM=00!i!"
  set "NUM=!NUM:~-3!"
  set "NAME=%%~nF"
  echo [!NUM!] %%~nxF
  %PY% "%BASE%bake_s5l.py" --input "%SRC%\%%~nxF" --out "%OUT%!NUM!.S5L" --size 33 --title "!NAME!"
  if errorlevel 1 (
    echo    [FAIL] %%~nxF
  ) else (
    echo !NUM!.S5L>> "%OUT%S5L.TXT"
  )
)
echo.
echo Done. Processed !i! file^(s^), manifest updated.
if not defined LUMINOL_NOPAUSE pause
