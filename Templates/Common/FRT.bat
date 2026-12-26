@echo off
rem This project's command line: its engine's FRT.bat, run for this project.
rem   FRT.bat setup       writes this project's IDE hints for .frt files (VS Code, JetBrains) and turns on
rem                       the engine's pre-commit hook for this project's clone (--hooks=off: off)
rem   FRT.bat generate    (re)generates the solution
rem   FRT.bat build       builds the game and the editor (--config=Debug|Development|Release[-Headless])
rem   FRT.bat open        opens the solution
rem   FRT.bat style       checks the C++ style of the files a change touches (--fix lays them out)
rem   FRT.bat package     builds the game in Release and writes it, with everything it runs with, to
rem                       a directory that runs anywhere (--output=<dir>; default Local\Packaged)
rem The engine is found the way the engine finds it (Core/Source/Project/Project.h in the engine):
rem FRT_ENGINE_DIR when set; else the .frtproject's Engine - a directory relative to this one, else
rem the name of an engine registered by its FRT.bat setup; else the nearest engine above this
rem directory.
setlocal EnableExtensions DisableDelayedExpansion

set "PROJECT_FILE="
set "PROJECT_COUNT=0"
for %%f in ("%~dp0*.frtproject") do (
	set "PROJECT_FILE=%%~ff"
	set /a PROJECT_COUNT+=1 >nul
)
if not defined PROJECT_FILE goto no_project
if not "%PROJECT_COUNT%"=="1" goto many_projects

rem The files read below are UTF-8: any user name, any folder.
set "CODE_PAGE="
for /f "tokens=2 delims=:." %%c in ('chcp') do set "CODE_PAGE=%%c"
chcp 65001 >nul

set "ENGINE_DIR=%FRT_ENGINE_DIR%"
if defined ENGINE_DIR goto run

rem Key=Value, spaces around either and quotes around the value ignored, as the engine reads it.
set "ENGINE="
for /f "usebackq eol=; tokens=1,* delims== " %%a in ("%PROJECT_FILE%") do if /i "%%a"=="Engine" set "ENGINE=%%~b"
if not defined ENGINE goto above

rem A directory: relative to the project, or absolute.
set "ENGINE_PATH=%~dp0%ENGINE%"
if "%ENGINE:~1,1%"==":" set "ENGINE_PATH=%ENGINE%"
if "%ENGINE:~0,2%"=="\\" set "ENGINE_PATH=%ENGINE%"
if exist "%ENGINE_PATH%\Engine.frtengine" for %%d in ("%ENGINE_PATH%") do set "ENGINE_DIR=%%~fd"
if defined ENGINE_DIR goto run

rem Else a registered name.
set "REGISTRY=%LOCALAPPDATA%\FRTEngine"
if defined FRT_USER_DATA_DIR set "REGISTRY=%FRT_USER_DATA_DIR%"
if exist "%REGISTRY%\Engines.ini" for /f "usebackq eol=; tokens=1,* delims== " %%a in ("%REGISTRY%\Engines.ini") do if /i "%%a"=="%ENGINE%" set "ENGINE_DIR=%%~b"
if defined ENGINE_DIR if exist "%ENGINE_DIR%\Engine.frtengine" goto run
set "ENGINE_DIR="

:above
for %%d in ("%~dp0.") do set "DIR=%%~fd"
:above_next
if exist "%DIR%\Engine.frtengine" goto above_found
for %%d in ("%DIR%\..") do set "PARENT=%%~fd"
if /i "%PARENT%"=="%DIR%" goto no_engine
set "DIR=%PARENT%"
goto above_next
:above_found
set "ENGINE_DIR=%DIR%"

:run
if defined CODE_PAGE chcp %CODE_PAGE% >nul
call "%ENGINE_DIR%\FRT.bat" %* "--project=%PROJECT_FILE%"
exit /b %errorlevel%

:no_engine
if defined CODE_PAGE chcp %CODE_PAGE% >nul
if defined ENGINE echo No engine "%ENGINE%": no directory of that name with an Engine.frtengine next to the project, and no engine registered under it. Run FRT.bat setup in the engine's checkout. 1>&2
if not defined ENGINE echo The project names no engine and is not inside one. 1>&2
exit /b 1

:no_project
echo No .frtproject file next to this script. 1>&2
exit /b 1

:many_projects
echo More than one .frtproject file next to this script: keep one. 1>&2
exit /b 1
