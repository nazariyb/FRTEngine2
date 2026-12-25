@echo off
rem FRTEngine's command line: FRT.bat <command> [options]. FRT.bat --help lists everything.
rem   setup      registers this engine for projects to find, generates FRTEngine2.sln, turns the pre-commit
rem              hook on (once per checkout); setup --hooks[=off] only turns the hook on or off for this clone
rem   new        creates a project: FRT.bat new --name=MyGame [--template=Demo] [--layout=embedded] [--build]
rem   generate   (re)generates the engine's solution, or a project's (--project=<.frtproject file>)
rem   build      builds the engine, or a project (--config=Development|Debug|Release[-Headless])
rem   open       opens the solution
rem   package    cooks a project's content (AssetTool), builds its game in Release and writes it, with
rem              everything it runs with, to a directory that runs anywhere:
rem              FRT.bat package --project=<file> [--config=Release-Headless] [--output=<dir>]
rem   assets     the asset tool, for a project or the engine: FRT.bat assets <verb> [arguments]
rem              (FRT.bat assets help lists the verbs)
rem   style      checks the C++ style of the lines a change touches; --fix lays them out
rem              (Docs/CodeStyle.md): FRT.bat style [--fix] [--staged] [--all] [<file>...]
rem Premake/tools.lua has the details. A project has its own FRT.bat, which runs this one for it.
setlocal

rem Premake runs with the UTF-8 code page (ThirdParty\premake-5.0.0-beta2-windows\VERSION.txt), so
rem paths in any language work. The console is UTF-8 too while it runs, so that its output and the
rem tools it starts show them as written; then it goes back to its own code page.
set "FRT_CODE_PAGE="
for /f "tokens=2 delims=:." %%c in ('chcp 2^>nul') do set "FRT_CODE_PAGE=%%c"
chcp 65001 >nul 2>&1

"%~dp0ThirdParty\premake-5.0.0-beta2-windows\premake5.exe" --file="%~dp0premake5.lua" %*
set "FRT_EXIT_CODE=%errorlevel%"

if defined FRT_CODE_PAGE chcp %FRT_CODE_PAGE% >nul 2>&1
exit /b %FRT_EXIT_CODE%
