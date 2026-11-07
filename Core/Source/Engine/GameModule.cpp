#include "Engine/GameModule.h"

#include <atomic>
#include <cstdio>
#include <system_error>

#if defined(_WINDOWS)
#include <Windows.h>
#endif

#include "BuildConfig.h"
#include "EnginePaths.h"
#include "GameInstance.h"
#include "Config/Config.h"
#include "ECS/ComponentRegistry.h"
#include "Profiler/CpuProfiler.h"
#include "Platform/Platform.h"
#include "Project/Project.h"


#if FRT_MONOLITHIC
// The game is compiled into the executable, with the launcher's code (Premake: gameProject).
// These references bind to its exports. A link without a game - Core-Test, if it
// ever reaches this file - binds them to the fallbacks instead of failing, and Load() reports
// that no game is linked in. x64 names: C symbols carry no leading underscore.
extern "C" ::frt::GameInstance* FrtCreateGame ();
extern "C" unsigned int FrtGameModuleAbi ();
extern "C" const char* FrtGameModuleName ();
extern "C" void FrtRegisterGameTypes (::frt::SGameTypeRegistrar* Registrar) noexcept;
extern "C" ::frt::GameInstance* FrtCreateGameNotLinked () { return nullptr; }
extern "C" unsigned int FrtGameModuleAbiNotLinked () { return 0u; }
extern "C" const char* FrtGameModuleNameNotLinked () { return ""; }
// No game, no types: the host registers Core's alone.
extern "C" void FrtRegisterGameTypesNotLinked (::frt::SGameTypeRegistrar* /*Registrar*/) noexcept {}
#pragma comment(linker, "/ALTERNATENAME:FrtCreateGame=FrtCreateGameNotLinked")
#pragma comment(linker, "/ALTERNATENAME:FrtGameModuleAbi=FrtGameModuleAbiNotLinked")
#pragma comment(linker, "/ALTERNATENAME:FrtGameModuleName=FrtGameModuleNameNotLinked")
#pragma comment(linker, "/ALTERNATENAME:FrtRegisterGameTypes=FrtRegisterGameTypesNotLinked")
#endif


namespace frt
{
namespace
{
#if !FRT_MONOLITHIC && defined(_WINDOWS)
std::filesystem::path GetExecutableDir ()
{
	if (const std::filesystem::path executable = platform::GetExecutablePath(); !executable.empty())
	{
		return executable.parent_path();
	}
	std::error_code ec;
	return std::filesystem::current_path(ec);
}

// Outside Release the build names binaries <Project>-<Configuration> (Premake/common.lua), and
// only non-monolithic builds have a module file at all.
std::filesystem::path MakeModuleFileName (FStringView Name)
{
	return FString::Format("{}-{}.dll", Name, FRT_CONFIG_NAME).ToPath();
}
#endif

#if FRT_WITH_GAME_HOT_RELOAD && defined(_WINDOWS)
// Hot reload: the loader keeps a loaded DLL open, so the linker could not overwrite the build
// output while the game runs. The module is loaded from a copy instead, on a short path
// (LoadLibrary is limited to MAX_PATH):
//     <exe dir>/HotReload/<pid>-<n>/<Module>-<Configuration>.dll|.pdb
// The game project links with /PDBALTPATH:<Module>-<Configuration>.pdb, so the DLL names its
// PDB without a directory and the debugger takes the copy beside the loaded DLL, leaving the
// build's own PDB free for the next link too.
int64 GetWriteTime (const std::filesystem::path& Path)
{
	std::error_code ec;
	const auto time = std::filesystem::last_write_time(Path, ec);
	return ec ? 0 : static_cast<int64>(time.time_since_epoch().count());
}

// False while another process - the linker - has the file open. A missing file is finished.
bool IsWriteFinished (const std::filesystem::path& Path)
{
	const HANDLE file = CreateFileW(Path.c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
	{
		return GetLastError() == ERROR_FILE_NOT_FOUND;
	}
	CloseHandle(file);
	return true;
}

bool IsProcessAlive (DWORD Pid)
{
	const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, Pid);
	if (!process)
	{
		return GetLastError() == ERROR_ACCESS_DENIED;
	}
	DWORD exitCode = 0u;
	const bool bAlive = GetExitCodeProcess(process, &exitCode) && exitCode == STILL_ACTIVE;
	CloseHandle(process);
	return bAlive;
}

// Copies left by this process or by processes that have exited. Whatever is still open - a
// debugger can hold a PDB a while after FreeLibrary - stays until a later Load.
void RemoveStaleCopies (const std::filesystem::path& Root)
{
	std::error_code ec;
	for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(Root, ec))
	{
		// <pid>-<n>: the process that made the copy. Anything else is no one's (pid 0).
		const FString name = FString::FromPath(entry.path().filename());
		const DWORD pid = name.View().SplitFirst('-').Left.ToUInt32().value_or(0u);
		if (pid == GetCurrentProcessId() || !IsProcessAlive(pid))
		{
			std::error_code removeEc;
			std::filesystem::remove_all(entry.path(), removeEc);
		}
	}
}

// The DLL (and its PDB) copied to a directory of their own; empty on failure.
std::filesystem::path MakeShadowCopy (const std::filesystem::path& Source)
{
	static std::atomic<uint32> generation = 0u;

	const std::filesystem::path root = Source.parent_path() / "HotReload";
	RemoveStaleCopies(root);

	std::error_code ec;
	const std::filesystem::path dir = root / FString::Format("{}-{}", GetCurrentProcessId(), ++generation).ToPath();
	std::filesystem::create_directories(dir, ec);
	const std::filesystem::path copy = dir / Source.filename();
	if (ec || !std::filesystem::copy_file(Source, copy, std::filesystem::copy_options::overwrite_existing, ec))
	{
		return {};
	}
	std::filesystem::path pdb = Source;
	pdb.replace_extension(".pdb");
	if (std::filesystem::exists(pdb, ec))
	{
		// Without it the game still runs, only without symbols.
		std::filesystem::copy_file(pdb, dir / pdb.filename(), std::filesystem::copy_options::overwrite_existing, ec);
	}
	return copy;
}
#endif
}

CGameModule::~CGameModule ()
{
	Unload();
}

bool CGameModule::Load (FStringView InName)
{
	// A copy first: InName may be Name itself (a reload), which Unload clears.
	const FString requested(InName);
	Unload();
#if FRT_MONOLITHIC
	const unsigned int abi = FrtGameModuleAbi();
	if (abi == 0u)
	{
		std::fprintf(stderr, "[game] no game module is linked into this executable\n");
		return false;
	}
	if (abi != FRT_GAME_MODULE_ABI)
	{
		std::fprintf(stderr, "[game] the linked game module was built for another engine ABI (0x%08x, expected 0x%08x)\n",
			abi, FRT_GAME_MODULE_ABI);
		return false;
	}
	CreateFunction = &FrtCreateGame;
	Name = FrtGameModuleName();
	if (Name.IsEmpty())
	{
		Name = requested;
	}
	else if (!requested.IsEmpty() && requested != Name)
	{
		std::fprintf(stderr, "[game] module '%s' requested, but this executable is built with '%s'\n", requested.CStr(), Name.CStr());
	}
	std::printf("[game] module '%s' linked in\n", Name.CStr());
	return true;
#elif defined(_WINDOWS)
	// The project's binaries; the host's own directory when it runs without a project.
	const std::filesystem::path source = (paths::HasProject() ? paths::GetProjectBinariesDir() : GetExecutableDir()) / MakeModuleFileName(requested);
	std::filesystem::path path = source;
	// Kept whether or not the load succeeds: a host retries a failed one with the next build.
	Name = requested;
#if FRT_WITH_GAME_HOT_RELOAD
	// Taken before the copy, so a build finishing during it still reads as newer.
	SourcePath = source;
	SourceWriteTime = GetWriteTime(source);
	if (std::filesystem::path copy = MakeShadowCopy(source); !copy.empty())
	{
		path = copy;
	}
	else
	{
		std::fprintf(stderr, "[game] cannot copy '%s' for hot reload; loading it in place\n", FString::FromPath(source).CStr());
	}
#endif
	// The module lives in the project, the engine (Core, third-party DLLs) beside the host: its
	// imports resolve from its own directory, then the application's.
	constexpr DWORD searchFlags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
	HMODULE module = LoadLibraryExW(path.c_str(), nullptr, searchFlags);
#if FRT_WITH_GAME_HOT_RELOAD
	if (!module && path != source)
	{
		const DWORD error = GetLastError();
		std::fprintf(stderr, "[game] cannot load the copy '%s' (error %lu); loading the module in place\n", FString::FromPath(path).CStr(), error);
		std::error_code ec;
		std::filesystem::remove_all(path.parent_path(), ec);
		path = source;
		module = LoadLibraryExW(path.c_str(), nullptr, searchFlags);
	}
#endif
	if (!module)
	{
		const DWORD error = GetLastError();
		std::fprintf(stderr, "[game] cannot load game module '%s' (%s), error %lu\n", requested.CStr(), FString::FromPath(path).CStr(), error);
		return false;
	}

	using AbiFunction = unsigned int (*) ();
	const AbiFunction abi = reinterpret_cast<AbiFunction>(GetProcAddress(module, "FrtGameModuleAbi"));
	const auto create = reinterpret_cast<GameInstance* (*) ()>(GetProcAddress(module, "FrtCreateGame"));
	if (!abi || !create)
	{
		std::fprintf(stderr, "[game] '%s' is not a game module (no FRT_IMPLEMENT_GAME_MODULE)\n", FString::FromPath(source).CStr());
		FreeLibrary(module);
		return false;
	}
	if (abi() != FRT_GAME_MODULE_ABI)
	{
		std::fprintf(stderr, "[game] '%s' was built for another engine ABI (0x%08x, expected 0x%08x): rebuild it\n",
			FString::FromPath(source).CStr(), abi(), FRT_GAME_MODULE_ABI);
		FreeLibrary(module);
		return false;
	}

	Handle = module;
	CreateFunction = create;
#if FRT_WITH_GAME_HOT_RELOAD
	LoadedPath = path;
#endif
	std::printf("[game] module '%s' loaded\n", Name.CStr());
	return true;
#else
	return false;
#endif
}

void CGameModule::Unload ()
{
#if !FRT_MONOLITHIC && defined(_WINDOWS)
	if (Handle)
	{
		// Taken while the module is loaded: its headers go with it.
		const platform::SModuleImage image = platform::GetModuleImage(Handle);
		// CPU scopes the module's code recorded still name it by the address of their literals until
		// they are collected; collected names are copies (Profiler/CpuProfiler.h).
		profiler::CCpuProfiler::CollectPending();
		// The component types the module registered first refer to its image (their names,
		// their functions).
		CComponentRegistry::Get().ReleaseModule(image);
		// Unloading still runs the module's code (DLL_PROCESS_DETACH, its static destructors), which
		// may record scopes after the collection above: collected again once their names are gone.
		FreeLibrary(static_cast<HMODULE>(Handle));
		profiler::CCpuProfiler::ReleaseModule(image);
	}
#endif
#if FRT_WITH_GAME_HOT_RELOAD
	if (!LoadedPath.empty() && LoadedPath != SourcePath)
	{
		// May fail while a debugger still holds the PDB; the next Load removes it.
		std::error_code ec;
		std::filesystem::remove_all(LoadedPath.parent_path(), ec);
	}
#endif
	Handle = nullptr;
	CreateFunction = nullptr;
	Name.Clear();
	SourcePath.clear();
	LoadedPath.clear();
	SourceWriteTime = 0;
}

bool CGameModule::HasNewerBuild () const
{
#if FRT_WITH_GAME_HOT_RELOAD && defined(_WINDOWS)
	// Watched from the first Load on, loaded or not.
	if (SourcePath.empty())
	{
		return false;
	}
	const int64 writeTime = GetWriteTime(SourcePath);
	// No DLL at all (a clean, or a link that failed and deleted it) is nothing to reload yet.
	if (writeTime == 0 || writeTime == SourceWriteTime)
	{
		return false;
	}
	std::filesystem::path pdb = SourcePath;
	pdb.replace_extension(".pdb");
	return IsWriteFinished(SourcePath) && IsWriteFinished(pdb);
#else
	return false;
#endif
}

std::unique_ptr<GameInstance> CGameModule::CreateGame () const
{
	frt_assert(CreateFunction);
	return std::unique_ptr<GameInstance>(CreateFunction ? CreateFunction() : nullptr);
}

FString CGameModule::GetConfiguredName (const config::CConfig& Config)
{
	FString configured = Config.Get("Game", "Module", "");
	if (!configured.IsEmpty())
	{
		return configured;
	}
	return paths::HasProject() ? paths::GetProject().Module : FString();
}
}
