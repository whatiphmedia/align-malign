@echo off
setlocal
rem Auto Malign Live test runner (milestone 4.1b). Double-click, or: run-live-test.bat probe4
rem 1) updates the AutoMalign Remote Script if this build has a newer one, 2) runs a plan, 3) writes one summary file.
set "HERE=%~dp0"
for /f "usebackq delims=" %%D in (`powershell -NoProfile -Command "[Environment]::GetFolderPath('MyDocuments')"`) do set "DOCS=%%D"
set "RS=%DOCS%\Ableton\User Library\Remote Scripts\AutoMalign"
set "SRC=%HERE%..\Ableton Live control surface\AutoMalign\__init__.py"

set "PY="
where py >nul 2>&1 && set "PY=py -3"
if not defined PY ( where python >nul 2>&1 && set "PY=python" )
if not defined PY (
  echo Python 3 is not installed. Get it from https://www.python.org/downloads/ ^(tick "Add python.exe to PATH"^), then run this again.
  pause & exit /b 1
)

if exist "%SRC%" (
  fc /b "%SRC%" "%RS%\__init__.py" >nul 2>&1
  if errorlevel 1 (
    if not exist "%RS%" mkdir "%RS%"
    copy /Y "%SRC%" "%RS%\__init__.py" >nul
    if exist "%RS%\__pycache__" rmdir /S /Q "%RS%\__pycache__"
    echo The AutoMalign Remote Script was updated.
    echo In Live: Settings ^> Link, Tempo ^& MIDI ^> Control Surface: set None, then AutoMalign ^(or restart Live^).
    pause
  )
)

%PY% "%HERE%live_test_runner.py" %*
echo.
pause
