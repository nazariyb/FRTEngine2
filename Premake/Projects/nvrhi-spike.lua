-----------------------------------------
-------------  NvrhiSpike  --------------
-----------------------------------------
-- The nvrhi feasibility spike's test program (Tools/NvrhiSpike/Source): a console program that
-- creates a D3D12 device the way the engine does (Agility SDK), wraps it in nvrhi and checks, on
-- the GPU, the features the renderer depends on: SM 6.6 directly indexed bindless, the engine's
-- root layout, SM 6.9 SER ray tracing pipelines, inline ray queries, and interop with native
-- D3D12 resources and command lists. Then the same checks through nvrhi's Vulkan backend with
-- SPIR-V from the same HLSL. Shaders are compiled at run time with the vendored DXC. Not part of
-- the engine; Default configurations of Debug and Development only.
project "NvrhiSpike"
	location (rootpath("Tools/NvrhiSpike"))

	kind "ConsoleApp"
	filter "configurations:Release* or *-Headless"
		kind "Utility"
	filter {}

	flatBinaries()

	cppdialect "C++20"

	files
	{
		rootpath("Tools/NvrhiSpike/Source/**.h"),
		rootpath("Tools/NvrhiSpike/Source/**.cpp"),
		rootpath("Tools/NvrhiSpike/Shaders/**.hlsl"),
	}

	-- Compiled at run time, not by MSBuild.
	filter "files:**.hlsl"
		buildaction "None"
	filter {}

	includedirs
	{
		-- The Agility SDK's d3d12.h ahead of the Windows SDK's (and of nvrhi's compat shim).
		path.join(thirdPartyDir, "D3D12Agility/include"),
		path.join(thirdPartyDir, "Dxc/inc"),
	}

	libdirs { path.join(thirdPartyDir, "Dxc/lib/x64") }
	links { "d3d12", "dxgi", "dxcompiler" }

	defines { "_CONSOLE", "NOMINMAX", "WIN32_LEAN_AND_MEAN", "UNICODE", "_UNICODE" }

	useNvrhi()
	copyRuntimeFiles()
	engineWarnings()
