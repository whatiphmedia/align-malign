@echo off
setlocal
rem Auto Malign Probe4 installer (milestone 4.0). Run from the Probe4 folder of the build zip. Close Live first.

net session >nul 2>&1
if errorlevel 1 (
  echo Asking for administrator rights to copy into Program Files...
  powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
  exit /b
)

set "HERE=%~dp0"
set "VST3=%CommonProgramFiles%\VST3"
for /f "usebackq delims=" %%D in (`powershell -NoProfile -Command "[Environment]::GetFolderPath('MyDocuments')"`) do set "DOCS=%%D"
set "RS=%DOCS%\Ableton\User Library\Remote Scripts\AutoMalign"

echo.
echo [1/3] Probe plugin  -^> %VST3%
if not exist "%HERE%Auto Malign Probe4.vst3" ( echo   MISSING: Auto Malign Probe4.vst3 next to this file & goto :fail )
if not exist "%VST3%" mkdir "%VST3%"
robocopy "%HERE%Auto Malign Probe4.vst3" "%VST3%\Auto Malign Probe4.vst3" /E /NFL /NDL /NJH /NJS /NP >nul
if errorlevel 8 ( echo   copy FAILED - is Live still open? & goto :fail )
echo   OK

echo [2/3] Remote Script -^> %RS%
set "SRC=%HERE%..\Ableton Live control surface\AutoMalign\__init__.py"
if not exist "%SRC%" ( echo   MISSING: %SRC% & goto :fail )
if not exist "%RS%" mkdir "%RS%"
copy /Y "%SRC%" "%RS%\__init__.py" >nul || ( echo   copy FAILED & goto :fail )
if exist "%RS%\__pycache__" rmdir /S /Q "%RS%\__pycache__"
echo   OK

echo [3/3] Extension
set "ABLX="
for %%F in ("%HERE%*.ablx" "%USERPROFILE%\Downloads\auto-malign-set-dump-*.ablx") do if exist "%%~fF" set "ABLX=%%~fF"
if not defined ABLX goto :noablx
echo   Found "%ABLX%"
explorer /select,"%ABLX%"
goto :done
:noablx
echo   Not found. Put auto-malign-set-dump-0.3.0.ablx next to this file or in Downloads.
:done

echo.
echo Done. In Live (2 clicks left):
echo   a) Settings ^> Extensions: drag the .ablx from the Explorer window onto that page.
echo   b) Settings ^> Link, Tempo ^& MIDI ^> Control Surface: pick AutoMalign
echo      (if it is already picked, set it to None and back).
echo Then rescan plug-ins if "Auto Malign Probe4" doesn't show, and follow PROBE4.md from "Set".
echo.
pause
exit /b 0

:fail
echo.
echo Install stopped. Nothing else was changed.
pause
exit /b 1
