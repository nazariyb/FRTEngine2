----------------------------------------------
---------------  Core-Test  ------------------
----------------------------------------------
project "Core-Test"
	location (rootpath("%{prj.name}"))

	kind "ConsoleApp"

	-- Flat like everything else: every binary it loads, third-party ones included, carries its
	-- build type in its name, so it can sit beside the other configurations' binaries.
	flatBinaries()

	files
	{
		rootpath("%{prj.name}/**.h"),
		rootpath("%{prj.name}/**.cpp"),
		-- The part of AssetTool that tests check without running it (Core-Test/AssetTool): the
		-- commandlet context's option and mount rules. Compiled in every configuration, Release
		-- included, where there is no AssetTool to run.
		rootpath("AssetTool/Source/CommandletContext.cpp"),
		-- The part of the editor that they check without it (Core-Test/Editor): the waiting steps of a
		-- scripted run, which know neither the editor nor its window.
		rootpath("Editor/Source/SmokeSequence.cpp"),
	}
	-- Core-TestModule's sources (below); the tests include its header and load the DLL.
	removefiles { rootpath("%{prj.name}/TestModule/**.cpp") }
	-- Game sources of the frozen templates (below): games of their own, never test code.
	removefiles { rootpath("%{prj.name}/FrozenTemplates/**") }
	-- Core-TestGame's and Core-TestGameStale's sources (below): game modules the tests load.
	removefiles { rootpath("%{prj.name}/TestGame/**") }

	includedirs
	{
		-- Tests live directly under Core-Test/, not in a Source/ subdirectory, so the
		-- project root is what makes TestCommon.h reachable from ECS/ and Math/.
		rootpath("%{prj.name}"),
		rootpath("AssetTool/Source"),
		rootpath("Editor/Source"),
	}

	-- More of the editor (Core-Test/Editor, Core-Test/Input/KeyScopesTest.cpp): which command gets a
	-- key, the queue of dialogs, what closing asks, the line about the commands, and the layout. None
	-- of it knows the engine. Only where the editor itself is built: Debug and Development.
	filter { "configurations:not Release*", "configurations:not *-Headless" }
		files
		{
			rootpath("Editor/Source/CommandDialogs.cpp"),
			rootpath("Editor/Source/CommandLine.cpp"),
			rootpath("Editor/Source/DialogQueue.cpp"),
			rootpath("Editor/Source/EditorClosing.cpp"),
			rootpath("Editor/Source/EditorInput.cpp"),
			rootpath("Editor/Source/EditorLayout.cpp"),
		}
	filter {}

	defines { "_CONSOLE" }

	-- AssetTool: its tests run the executable beside Core-Test (Core-Test/AssetTool). The test game modules and
	-- the frozen templates: Core-Test/Engine/GameModuleTest.cpp loads them (Debug and Development, the frozen Demo
	-- in Development only, where it builds its world beside the live Demo's; in Release the test games build nothing
	-- and the tests that need them skip).
	dependson { "Core-TestModule", "AssetTool", "Core-TestGame", "Core-TestGameStale", "FrozenTemplate-Blank", "FrozenTemplate-Demo" }

	useCore()
	useGoogleTest()
	-- Assimp's headers, and its import library where Core is a DLL (in Release the executable links Assimp with Core,
	-- coreDependencies): the model kernel's tests build synthetic Assimp scenes (Assets/Builders/ModelKernelTest.cpp, M9a
	-- piece K9a, decision 18). No other test names an Assimp type: models reach the tests through Core's import and the
	-- kernel.
	useAssimp()
	linkThirdParty({ "configurations:not Release*" }, { "assimp" })
	usePrecompiledHeader("TestPch.h", rootpath("%{prj.name}/TestPch.cpp"))


----------------------------------------------
------------  Core-TestModule  ---------------
----------------------------------------------
-- A stand-in for a game module: a DLL that the module-release tests load, subscribe from and unload
-- (Core-Test/TestModule/TestModule.h). It compiles Core's header-only templates and links nothing of
-- Core, so it is a DLL in every configuration, Release (where Core is static) included. No
-- precompiled header, like a game module: the headers it includes must stand on their own.
project "Core-TestModule"
	location (rootpath("Core-Test/TestModule"))

	kind "SharedLib"

	flatBinaries()

	files
	{
		rootpath("Core-Test/TestModule/**.h"),
		rootpath("Core-Test/TestModule/**.cpp"),
	}

	includedirs
	{
		rootpath("Core/Source"),
		rootpath("Core-Test"),
	}

	filter "platforms:Win64"
		defines { "WIN64", "_WINDOWS" }
	filter {}

	engineWarnings()
	engineSourceCharset()
	applyPrecision()


----------------------------------------------
---------  Core-TestGame(Stale)  -------------
----------------------------------------------
-- Real game modules for the tests (Core-Test/TestGame/TestGame.h): FRT_IMPLEMENT_GAME_MODULE, linking Core the way a
-- game does (useCore, no precompiled header), loaded through CGameModule beside Core-Test. Core-TestGame is the game
-- the module tests load, unload with work in flight and reload (Core-Test/Engine/GameModuleTest.cpp); its
-- RegisterTypes reads FRT_TEST_GAME_VARIANT, and its reflected types arrive with the registry's port (F5).
-- Core-TestGameStale is a game built for the ABI version before this one, which the loader must refuse. Debug and
-- Development only: Release links the game into the executable (Core-Test links none), so there the projects build
-- nothing, like AssetTool.
local function testGameProject(Name, SourceDir)
	project (Name)
	location (rootpath("Core-Test/TestGame/" .. SourceDir))

	kind "SharedLib"
	filter "configurations:Release*"
		kind "Utility"
	filter {}
	-- As a game's (gameProject): hot reload loads a copy, and the DLL names its PDB without a directory.
	filter "configurations:not Release*"
		linkoptions { "/PDBALTPATH:%{cfg.buildtarget.basename}.pdb" }
	filter {}

	defines { 'FRT_GAME_MODULE_NAME="%{prj.name}"' }

	flatBinaries()

	files
	{
		rootpath("Core-Test/TestGame/*.h"),
		rootpath("Core-Test/TestGame/" .. SourceDir .. "/**.h"),
		rootpath("Core-Test/TestGame/" .. SourceDir .. "/**.cpp"),
	}

	includedirs
	{
		rootpath("Core-Test"),
	}

	useCore()
end

testGameProject("Core-TestGame", "Game")
testGameProject("Core-TestGameStale", "Stale")


----------------------------------------------
-----------  FrozenTemplate-<Name>  ----------
----------------------------------------------
-- The game module ABI's compile test (Engine/GameModule.h, FRT_GAME_API_VERSION; design §16.1 item 7):
-- Core-Test/FrozenTemplates/v<N>/ holds the templates' game sources exactly as they were at ABI
-- version N, the version before the current one, and each is built as the game it is - by
-- gameProject itself, so with every define, include and link a real game gets - against today's
-- headers. When game code written for the previous version stops compiling, the engine's build
-- fails here, before any game finds out. Debug and Development build each as a DLL; Release as the
-- monolithic game executable (FRT.bat verify builds it with --nightly). Binaries and intermediates
-- go to Intermediate/FrozenTemplates/<Name>, never beside the tracked sources, and starting one from
-- the IDE never opens the frozen project (gameProject passes no -Project= for an OutputDir build).
--
-- Rule: the frozen copy is edited only by edits a migration note (README.md, the bump's commit)
-- lists, each marked "// MIGRATION v<N>:" in the source. Of version 11's (asset manager M10) the Demo
-- has the input map's load, its evaluator, the fly camera's reading, which is game code since, and the
-- call that takes its models and materials after the preload; Blank needs none. A game that held models
-- and materials by path makes the whole of those two edits (Core-Test/Engine/MigrationNoteV11Test.cpp
-- compiles and runs them: version 10's templates had neither). A milestone that bumps the version
-- replaces the copy with its predecessor's templates.
for _, name in ipairs({ "Blank", "Demo" }) do
	local dir = rootpath("Core-Test/FrozenTemplates/v10/" .. name)
	gameProject({
		File = path.join(dir, name .. ".frtproject"),
		Dir = dir,
		Name = name,
		Module = "FrozenTemplate-" .. name,
		OutputDir = rootpath("Intermediate/FrozenTemplates/" .. name),
	})
end
