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
	}
	-- Core-TestModule's sources (below); the tests include its header and load the DLL.
	removefiles { rootpath("%{prj.name}/TestModule/**.cpp") }
	-- Game sources of the frozen templates (below): games of their own, never test code.
	removefiles { rootpath("%{prj.name}/FrozenTemplates/**") }

	includedirs
	{
		-- Tests live directly under Core-Test/, not in a Source/ subdirectory, so the
		-- project root is what makes TestCommon.h reachable from ECS/ and Math/.
		rootpath("%{prj.name}"),
		rootpath("AssetTool/Source"),
	}

	defines { "_CONSOLE" }

	-- AssetTool: its tests run the executable beside Core-Test (Core-Test/AssetTool).
	dependson { "Core-TestModule", "AssetTool" }

	useCore()
	useGoogleTest()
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
-- lists, each marked "// MIGRATION v<N>:" in the source. Version 8 (asset manager M5) lists none:
-- GameInstance::RegisterTypes is optional. A milestone that bumps the version replaces the copy
-- with its predecessor's templates.
for _, name in ipairs({ "Blank", "Demo" }) do
	local dir = rootpath("Core-Test/FrozenTemplates/v7/" .. name)
	gameProject({
		File = path.join(dir, name .. ".frtproject"),
		Dir = dir,
		Name = name,
		Module = "FrozenTemplate-" .. name,
		OutputDir = rootpath("Intermediate/FrozenTemplates/" .. name),
	})
end
