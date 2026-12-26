#include "EnginePaths.h"

#include <mutex>
#include <system_error>
#include <utility>

#if defined(_WINDOWS)
#include <Windows.h>
#endif

#include "Assets/Discovery/Mounts.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Project/Project.h"
#include "Project/UserRegistry.h"


namespace frt::paths
{
namespace
{
project::SProjectDescriptor Project;
bool bHasProject = false;
std::filesystem::path ShaderRootOverride;

std::filesystem::path CurrentDir ()
{
	std::error_code ec;
	const std::filesystem::path dir = std::filesystem::current_path(ec);
	return ec ? std::filesystem::path(".") : dir;
}

// The file Core's code was loaded from: Core.dll in the engine's Binaries, or - monolithic - the
// executable itself.
std::filesystem::path GetCoreModuleFile ()
{
#if defined(_WINDOWS)
	HMODULE module = nullptr;
	if (GetModuleHandleExW(
		GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCWSTR>(&GetCoreModuleFile), &module))
	{
		return platform::GetModulePath(module);
	}
#endif
	return {};
}

// The packaged game this process is (Project.h: FindRunningPackage), read once; File is empty for
// anything else.
const project::SProjectDescriptor& GetPackage ()
{
	static const project::SProjectDescriptor package = []
	{
		project::SProjectDescriptor descriptor;
		if (const std::filesystem::path file = project::FindRunningPackage(); !file.empty())
		{
			project::SProjectDescriptor::Load(file, descriptor);
		}
		return descriptor;
	}();
	return package;
}

// The engine's runtime files - content and config: Core/ in a checkout, the engine directory
// itself in a package.
std::filesystem::path GetEngineFilesDir ()
{
	return IsPackaged() ? GetEngineDir() : GetEngineDir() / "Core";
}

std::filesystem::path ResolveEngineDir ()
{
	// A package has its own copy of what the engine reads, whatever it sits in.
	if (IsPackaged())
	{
		return GetPackage().GetDir() / "Engine";
	}
	// Core's own location: the checkout it was built in.
	if (const std::filesystem::path core = GetCoreModuleFile(); !core.empty())
	{
		if (std::filesystem::path dir = project::FindEngineDirAbove(core.parent_path()); !dir.empty())
		{
			return dir;
		}
	}
	// A monolithic executable in the project's Binaries: the project's engine.
	if (bHasProject)
	{
		if (std::filesystem::path dir = project::ResolveEngineDir(Project); !dir.empty())
		{
			return dir;
		}
	}
	if (std::filesystem::path dir = project::FindEngineDirAbove(CurrentDir()); !dir.empty())
	{
		return dir;
	}
	// No engine anywhere: lookups fail where they are made, naming the path they tried.
	return CurrentDir();
}
}


const std::filesystem::path& GetEngineDir ()
{
	static const std::filesystem::path dir = ResolveEngineDir();
	return dir;
}

bool IsPackaged ()
{
	return !GetPackage().File.empty();
}

bool SetProject (const project::SProjectDescriptor& InProject)
{
	Project = InProject;
	bHasProject = !Project.File.empty();
	return bHasProject;
}

bool HasProject ()
{
	return bHasProject;
}

const project::SProjectDescriptor& GetProject ()
{
	return Project;
}

std::filesystem::path GetProjectDir ()
{
	return bHasProject ? Project.GetDir() : std::filesystem::path();
}

std::filesystem::path GetEngineContentDir ()
{
	return GetEngineFilesDir() / "Content";
}

std::filesystem::path GetShaderRootDir ()
{
	return ShaderRootOverride.empty() ? GetEngineContentDir() / "Shaders" : ShaderRootOverride;
}

void SetShaderRootOverride (const std::filesystem::path& Directory)
{
	ShaderRootOverride = Directory.empty() ? std::filesystem::path() : platform::NormalizePath(Directory);
}

std::filesystem::path GetProjectContentDir ()
{
	return bHasProject ? GetProjectDir() / "Content" : std::filesystem::path();
}

std::filesystem::path GetProjectBinariesDir ()
{
	if (IsPackaged())
	{
		return GetPackage().GetDir();
	}
	return bHasProject ? GetProjectDir() / "Binaries" / FRT_PLATFORM_NAME : std::filesystem::path();
}

std::filesystem::path GetLocalDir ()
{
	// A package may be read-only, and every user shares it: its runs write to the user's.
	if (IsPackaged())
	{
		return project::GetGameUserDataDir(GetPackage().Name);
	}
	return (bHasProject ? GetProjectDir() : GetEngineDir()) / "Local";
}

std::filesystem::path GetCaptureDir ()
{
	return GetLocalDir() / "Captures";
}

std::filesystem::path GetProfilingDir ()
{
	return GetLocalDir() / "Profiling";
}

std::filesystem::path GetEngineConfigPath ()
{
	return GetEngineFilesDir() / "Config" / "Engine.ini";
}

std::filesystem::path GetProjectConfigPath ()
{
	return bHasProject ? GetProjectDir() / "Config" / "Game.ini" : std::filesystem::path();
}

std::filesystem::path GetUserConfigPath ()
{
	// Local/ is never tracked: this is the only config file the running game writes.
	return GetLocalDir() / "UserSettings.ini";
}

std::filesystem::path GetEditorUserDir ()
{
	return GetEngineDir() / "Local" / "Editor";
}


// The installed table is read from any thread and replaced whole: a mutex around the pointer (no
// std::atomic<std::shared_ptr>: its load is not lock-free on MSVC either, and this is never hot).
namespace
{
std::mutex MountTableMutex;
std::shared_ptr<const assets::CMountTable> MountTable;
}


void SetMountTable (std::shared_ptr<const assets::CMountTable> Table)
{
	const std::lock_guard lock(MountTableMutex);
	MountTable = std::move(Table);
}

std::shared_ptr<const assets::CMountTable> GetMountTable ()
{
	const std::lock_guard lock(MountTableMutex);
	return MountTable;
}

std::optional<FString> ToMountPath (const std::filesystem::path& Absolute)
{
	const std::shared_ptr<const assets::CMountTable> table = GetMountTable();
	return table != nullptr ? table->ToMountPath(Absolute) : std::nullopt;
}

std::optional<std::filesystem::path> FromMountPath (FStringView MountPath)
{
	const std::shared_ptr<const assets::CMountTable> table = GetMountTable();
	return table != nullptr ? table->FromMountPath(MountPath) : std::nullopt;
}
}
