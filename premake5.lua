-- Hart's project-model exporter. A copy: its source is the Hart repository, so never edit it here.
-- Loaded first, so that it sees every script loaded after it. A Visual Studio action then also
-- writes <Workspace>.ProjectModel.json beside the solution and one compile_commands.json per
-- configuration (Intermediate/<Platform>/<Configuration>), for clangd and other tools.
local hartExport = dofile("Premake/ProjectModelExport.lua")
hartExport.compileCommandsDir = "Intermediate/{platform}/{configuration}"
hartExport.regenerate = { argv = { "cmd", "/c", "FRT.bat", "generate" }, cwd = "." }

ROOT_DIR = path.getabsolute(_SCRIPT_DIR or ".")

dofile("Premake/extensions.lua")
dofile("Premake/project.lua")
-- Before anything reads them: they may come from the checkout's remembered options.
dofile("Premake/options.lua")
dofile("Premake/common.lua")
dofile("Premake/tools.lua")
dofile("Premake/actions.lua")
dofile("Premake/thirdparty.lua")
-- After every newoption: FRT.bat assets forwards the --options none of them declared (tools.lua).
prepareAssetsAction()

-- The rest declares the solution, which only the IDE actions write.
if not (_ACTION and _ACTION:match("^vs")) then
	return
end

saveGenerationOptions()

-- --project: that project's solution (Premake/project.lua).
if _OPTIONS["project"] then
	targetProject = requireProject(_OPTIONS["project"])
end

dofile("Premake/workspace.lua")
if not bPrebuiltThirdParty then
	dofile("Premake/Projects/thirdparty.lua")
end
group (engineGroup)
dofile("Premake/Projects/core.lua")
dofile("Premake/Projects/core-test.lua")
dofile("Premake/Projects/launcher.lua")
dofile("Premake/Projects/editor.lua")
dofile("Premake/Projects/assettool.lua")
dofile("Premake/Projects/nvrhi-spike.lua")
group ""

if targetProject then
	gameProject(targetProject)
	gameEditorProject(targetProject)
end
