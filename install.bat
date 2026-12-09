@echo off
rem Copies the plugin and its pets into Notepad++ (asks for administrator rights). Close Notepad++ first.
net session >nul 2>&1
if errorlevel 1 (
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b
)
set "DEST=%ProgramFiles%\Notepad++\plugins\Critters"
if not exist "%DEST%" mkdir "%DEST%"
copy /y "%~dp0build\Critters.dll" "%DEST%\Critters.dll"
if errorlevel 1 (echo Copy failed - is Notepad++ still open? & pause & exit /b 1)
xcopy /e /i /y /q "%~dp0pets" "%DEST%\pets" >nul
echo Installed. Start Notepad++ and use Plugins ^> Critters.
pause
