@echo off
rem Builds Critters.dll (x64) with the Visual Studio 2022 Build Tools.
rem Optional arguments are passed to the compiler (extra sources / defines).
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul || exit /b 1
cd /d "%~dp0"
if not exist build\obj mkdir build\obj
set SRC=engine.cpp actor_spider.cpp actor_sparks.cpp actor_pet.cpp
if exist actor_cat.cpp set SRC=%SRC% actor_cat.cpp
if exist actor_ants.cpp set SRC=%SRC% actor_ants.cpp
if exist recorder.cpp set SRC=%SRC% recorder.cpp
rc /nologo /fo build\obj\Critters.res Critters.rc || exit /b 1
cl /nologo /LD /O2 /EHsc /std:c++17 /W3 /MP /DUNICODE /D_UNICODE /DNOMINMAX /I. %SRC% %* ^
   /Fo:build\obj\ /Fe:build\Critters.dll ^
   /link build\obj\Critters.res user32.lib gdi32.lib shell32.lib ole32.lib dwmapi.lib windowscodecs.lib || exit /b 1
echo Built build\Critters.dll
