#include "Engine/GameModule.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <system_error>

#include "BuildConfig.h"
#include "EnginePaths.h"
#include "GameInstance.h"
#include "Assets/AssetTypes.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Validation/DataValidator.h"
#include "Config/Config.h"
#include "Jobs/WorkerPool.h"
#include "Log/Log.h"
#include "Platform/Module.h"
#include "Platform/ModuleRelease.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "Project/Project.h"
#include "Reflect/TypeRegistry.h"


#if FRT_MONOLITHIC
// The game is compiled into the executable, with the launcher's code (Premake: gameProject).
// These references bind to its exports. A link without a game - Core-Test, if it
// ever reaches this file - binds them to the fallbacks instead of failing, and Load() reports
// that no game is linked in. x64 names: C symbols carry no leading underscore.
extern "C" ::frt::GameInstance* FrtCreateGame ();
extern "C" unsigned int FrtGameModuleAbi ();
extern "C" const char* FrtGameModuleName ();
extern "C" void FrtRegisterGameTypes (::frt::SGameTypeRegistrar* Registrar) noexcept;

extern "C" ::frt::GameInstance* FrtCreateGameNotLinked ()
{
	return nullptr;
}

extern "C" unsigned int FrtGameModuleAbiNotLinked ()
{
	return 0u;
}

extern "C" const char* FrtGameModuleNameNotLinked ()
{
	return "";
}

// No game, no types: the host registers Core's alone.
extern "C" void FrtRegisterGameTypesNotLinked (::frt::SGameTypeRegistrar* /*Registrar*/) noexcept {}
#pragma comment(linker, "/ALTERNATENAME:FrtCreateGame=FrtCreateGameNotLinked")
#pragma comment(linker, "/ALTERNATENAME:FrtGameModuleAbi=FrtGameModuleAbiNotLinked")
#pragma comment(linker, "/ALTERNATENAME:FrtGameModuleName=FrtGameModuleNameNotLinked")
#pragma comment(linker, "/ALTERNATENAME:FrtRegisterGameTypes=FrtRegisterGameTypesNotLinked")
#endif


namespace frt::assets
{
// Game asset types open with module ABI 10 (M9a decisions 7, 8): module-owned registrations (Assets/AssetTypes.h), each
// kept by name across reloads and released with its module; one whose GetPool() answers non-null, one without a decoder
// and one that takes a Core type's name are refused with one warning.
SAssetTypeRegistrar MakeAssetTypeRegistrar (const reflect::SRegisterContext& Context)
{
	return MakeModuleAssetTypeRegistrar(Context);
}
}


namespace frt
{
namespace
{
/**
 * The barrier's drain (§6.7 step 3): queued work dropped, running work waited for. In dev builds the exports of external
 * tools still running end first (M9c decision 18's hard cancel, CExternalTools::AbortRunning): a tool step blocks its worker
 * for the export's duration, up to ToolTimeoutSec, which would hold the module reload; it ends unretried and commits nothing.
 */
void AbortToolsAndDrain (jobs::CWorkerPool& Pool)
{
#if FRT_WITH_DEV_TOOLS
	assets::CExternalTools::Get().AbortRunning();
#endif
	Pool.CancelAllAndDrain();
}
}


struct CGameModule::SReleasedType
{
	reflect::TypeId Type = reflect::InvalidTypeId;
	reflect::SSchemaRecord Schema;
};


namespace
{
// The registrar the module's FrtRegisterGameTypes gets: the type registry's own
// (reflect::MakeTypeRegistrar), counted on the way, so a host and its tests can tell what a module
// registered.
struct SCountingRegistrar
{
	reflect::STypeRegistrar Inner;
	uint32 Offered = 0u;
	uint32 Refused = 0u;

	static bool Register (void* Context, const reflect::STypeDesc* Type)
	{
		SCountingRegistrar& self = *static_cast<SCountingRegistrar*>(Context);
		++self.Offered;
		const bool bAccepted = self.Inner.Register != nullptr && self.Inner.Register(self.Inner.Context, Type);
		if (!bAccepted)
		{
			++self.Refused;
		}
		return bAccepted;
	}
};


// One asset member of the registrar (Engine/GameTypes.h) the module's FrtRegisterGameTypes gets: Core's adapter's, counted
// on the way into Count (CGameModule::GetAssetRegistrations). A refusal is counted, never fatal.
template <typename TRegistrar, typename TObject>
struct TCountingMember
{
	TRegistrar Inner;
	CGameModule::SRegistrationCount* Count = nullptr;

	static bool Register (void* Context, const TObject* Object)
	{
		TCountingMember& self = *static_cast<TCountingMember*>(Context);
		++self.Count->Offered;
		const bool bAccepted = self.Inner.Register != nullptr && self.Inner.Register(self.Inner.Context, Object);
		if (!bAccepted)
		{
			++self.Count->Refused;
		}
		return bAccepted;
	}

	[[nodiscard]] TRegistrar Make () { return TRegistrar { this, &Register }; }
};


// The reflected types whose descriptors lie in Image (bound, registered by that module), with their schema records.
// The registry's view of a module (design §6.1): it alone knows which TypeIds a module's FrtRegisterGameTypes and the
// closures of its types ended up with.
template <typename F>
void ForEachTypeOfImage (const platform::SModuleImage& Image, F&& Visit)
{
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	const uint32 count = registry.GetCount();
	for (uint32 index = 0u; index < count; ++index)
	{
		const reflect::TypeId type = static_cast<reflect::TypeId>(index);
		const reflect::STypeInfo* info = registry.Get(type);
		if (info != nullptr && info->bBound && info->Desc != nullptr && Image.Contains(info->Desc))
		{
			Visit(type, *info);
		}
	}
}

#if !FRT_MONOLITHIC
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

#if FRT_WITH_GAME_HOT_RELOAD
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

// Copies left by this process or by processes that have exited. Whatever is still open - a
// debugger can hold a PDB a while after the unload - stays until a later Load.
void RemoveStaleCopies (const std::filesystem::path& Root)
{
	std::error_code ec;
	for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(Root, ec))
	{
		// <pid>-<n>: the process that made the copy. Anything else is no one's (pid 0).
		const FString name = FString::FromPath(entry.path().filename());
		const uint32 pid = name.View().SplitFirst('-').Left.ToUInt32().value_or(0u);
		if (pid == platform::GetCurrentProcessId() || !platform::IsProcessAlive(pid))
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
	const std::filesystem::path dir =
		root / FString::Format("{}-{}", platform::GetCurrentProcessId(), ++generation).ToPath();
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


CGameModule::CGameModule (jobs::CWorkerPool* InPool)
	: Pool(InPool)
{}

CGameModule::~CGameModule ()
{
	Unload();
}

bool CGameModule::Load (FStringView InName)
{
	return LoadFrom(InName, nullptr);
}

bool CGameModule::Load (FStringView InName, const std::filesystem::path& Directory)
{
	return LoadFrom(InName, &Directory);
}

bool CGameModule::Fail (FString Message)
{
	if (!bQuiet)
	{
		std::fprintf(stderr, "[game] %s\n", Message.CStr());
	}
	LoadError = std::move(Message);
	// Whatever was released for this Load, and the types the released module took with it, the
	// listeners hear of even though no module replaced them (NotifyLoaded).
	NotifyLoaded();
	return false;
}

FString CGameModule::DescribeAbiMismatch (FStringView Module, uint32 BuiltAbi)
{
	const uint32 builtVersion = BuiltAbi >> 16u;
	if (builtVersion != 0u && builtVersion < FRT_GAME_API_VERSION)
	{
		return FString::Format(
			"{} was built for game API version {}, this engine is {}: apply README.md's 'ABI version {}' edits, "
			"then rebuild it",
			Module, builtVersion, FRT_GAME_API_VERSION, FRT_GAME_API_VERSION);
	}
	return FString::Format(
		"{} was built for another engine ABI (0x{:08x}, expected 0x{:08x}): rebuild it", Module, BuiltAbi,
		FRT_GAME_MODULE_ABI);
}

bool CGameModule::LoadFrom (FStringView InName, const std::filesystem::path* Directory)
{
	// A copy first: InName may be Name itself (a reload), which Unload clears.
	const FString requested(InName);
	// Whether Unload runs the barrier now: only with a module loaded (RegisterTypes needs one before it, see there).
	const bool bBarrierInUnload = Handle != nullptr;
	Unload();
	LoadError.Clear();
	bMissing = false;
	RegisteredTypes = 0u;
	RefusedTypes = 0u;
	AssetRegistrations = {};
#if FRT_MONOLITHIC
	(void)Directory;
	(void)bBarrierInUnload;   // nothing is ever released: the game is the executable (its types register once, at start-up)
	const unsigned int abi = FrtGameModuleAbi();
	if (abi == 0u)
	{
		Name = requested;
		return Fail("no game module is linked into this executable");
	}
	if (abi != FRT_GAME_MODULE_ABI)
	{
		Name = requested;
		return Fail(DescribeAbiMismatch("the linked game module", abi));
	}
	CreateFunction = &FrtCreateGame;
	RegisterFunction = &FrtRegisterGameTypes;
	Image = platform::GetModuleImage(nullptr);
	Name = FrtGameModuleName();
	if (Name.IsEmpty())
	{
		Name = requested;
	}
	else if (!requested.IsEmpty() && requested != Name && !bQuiet)
	{
		std::fprintf(
			stderr, "[game] module '%s' requested, but this executable is built with '%s'\n", requested.CStr(),
			Name.CStr());
	}
	RegisterTypes();
	if (!bQuiet)
	{
		std::printf("[game] module '%s' linked in\n", Name.CStr());
	}
	NotifyLoaded();
	return true;
#else
	// The project's binaries; the host's own directory when it runs without a project.
	const std::filesystem::path directory = Directory != nullptr ? *Directory
		: paths::HasProject() ? paths::GetProjectBinariesDir()
		: GetExecutableDir();
	const std::filesystem::path source = directory / MakeModuleFileName(requested);
	std::filesystem::path path = source;
	// Kept whether or not the load succeeds: a host retries a failed one with the next build.
	Name = requested;
#if FRT_WITH_GAME_HOT_RELOAD
	// Taken before the copy, so a build finishing during it still reads as newer.
	SourcePath = source;
	SourceWriteTime = GetWriteTime(source);
#endif
	if (std::error_code ec; !std::filesystem::exists(source, ec))
	{
		// Not built (yet): nothing to copy or load, and no copy directory left behind for it.
		bMissing = true;
		return Fail(
			FString::Format("cannot load game module '{}': {} is not built", requested, FString::FromPath(source)));
	}
#if FRT_WITH_GAME_HOT_RELOAD
	if (std::filesystem::path copy = MakeShadowCopy(source); !copy.empty())
	{
		path = copy;
	}
	else if (!bQuiet)
	{
		std::fprintf(
			stderr, "[game] cannot copy '%s' for hot reload; loading it in place\n", FString::FromPath(source).CStr());
	}
#endif
	// The module lives in the project, the engine (Core, third-party DLLs) beside the host: its
	// imports resolve from its own directory, then the application's (platform::LoadModule).
	platform::SModuleLoadError error;
	void* module = platform::LoadModule(path, &error);
#if FRT_WITH_GAME_HOT_RELOAD
	if (module == nullptr && path != source)
	{
		if (!bQuiet)
		{
			std::fprintf(
				stderr, "[game] cannot load the copy '%s' (error %u); loading the module in place\n",
				FString::FromPath(path).CStr(), error.Code);
		}
		std::error_code ec;
		std::filesystem::remove_all(path.parent_path(), ec);
		path = source;
		module = platform::LoadModule(path, &error);
	}
#endif
	if (module == nullptr)
	{
		// M9a decision 1: a module built for an older game API version may never reach the version check below - its imports
		// of what a later version removed or re-typed do not resolve, and the loader refuses the file before FrtGameModuleAbi
		// can answer - so the refusal names the note too.
		return Fail(FString::Format(
			"cannot load game module '{}' ({}), error {}{}{}; a module built for an older game API version fails "
			"here when it calls what this engine removed: apply README.md's 'ABI version {}' edits, then rebuild it",
			requested, FString::FromPath(path), error.Code, error.Message.IsEmpty() ? "" : ": ", error.Message,
			FRT_GAME_API_VERSION));
	}

	// A module refused below goes with its hot-reload copy, as Unload takes a loaded one's: nothing of a build that did not
	// load stays in the project's binaries (AssetTool loads the module on every run, the pre-commit hook's included).
	const auto refuse = [&] (FString Message)
	{
		platform::UnloadModule(module);
#if FRT_WITH_GAME_HOT_RELOAD
		if (path != source)
		{
			std::error_code ec;
			std::filesystem::remove_all(path.parent_path(), ec);
		}
#endif
		return Fail(std::move(Message));
	};
	using AbiFunction = unsigned int (*)();
	using RegisterTypesFunction = void (*)(SGameTypeRegistrar*) noexcept;
	const auto abi = platform::FindModuleFunction<AbiFunction>(module, "FrtGameModuleAbi");
	const auto create = platform::FindModuleFunction<GameInstance* (*)()>(module, "FrtCreateGame");
	if (abi == nullptr || create == nullptr)
	{
		return refuse(
			FString::Format("'{}' is not a game module (no FRT_IMPLEMENT_GAME_MODULE)", FString::FromPath(source)));
	}
	if (const unsigned int built = abi(); built != FRT_GAME_MODULE_ABI)
	{
		return refuse(DescribeAbiMismatch(FString::Format("'{}'", FString::FromPath(source)), built));
	}
	// Every module of this ABI has it (FRT_IMPLEMENT_GAME_MODULE); a hand-written one may not.
	const auto registerTypes = platform::FindModuleFunction<RegisterTypesFunction>(module, "FrtRegisterGameTypes");
	if (registerTypes == nullptr)
	{
		return refuse(FString::Format(
			"'{}' exports no FrtRegisterGameTypes (no FRT_IMPLEMENT_GAME_MODULE): rebuild it",
			FString::FromPath(source)));
	}

	// Registering changes the type registry, which workers read lock-free between barriers (Reflect/TypeRegistry.h): the
	// asset registry's Analyze jobs, gathering and snapshot writes. A load that released a module had its barrier in
	// Unload; one that released none - the first load, or the next build after a load that failed, whose Fail announced
	// the gone types and so let rescans and an idle snapshot write start - runs one now, with nothing to unload: the
	// listeners' Gate and Discard see the drain (the asset registry re-issues what it dropped once NotifyLoaded comes) and
	// the epoch moves on, so whatever resolved against the registry before (a Data Browser's columns) resolves again.
	if (!bBarrierInUnload && Pool != nullptr)
	{
		platform::SModuleReleaseSteps steps;
		steps.DrainPool = [this] { AbortToolsAndDrain(*Pool); };
		platform::RunModuleRelease(platform::SModuleImage {}, steps);
		Pool->BumpEpoch();
		bReleasedSinceLoad = true;
	}
	Handle = module;
	CreateFunction = create;
	RegisterFunction = registerTypes;
	Image = platform::GetModuleImage(module);
	LoadedPath = path;
	RegisterTypes();
	if (!bQuiet)
	{
		std::printf("[game] module '%s' loaded\n", Name.CStr());
	}
	NotifyLoaded();
	return true;
#endif
}

void CGameModule::RegisterTypes ()
{
	// The build its functions belong to (design §6.3.1 "CodeStamp"): a rebuilt module re-gathers only the types that
	// declare functions.
	CodeStamp = platform::GetModuleBuildStamp(Image);
	const reflect::SRegisterContext context { Image, CodeStamp, Name.View() };
	SCountingRegistrar counting { reflect::MakeTypeRegistrar(context) };
	// The one assembly of the registrar (ABI 9, M6 decision 2): every member counted, AssetTypes refusing in every
	// configuration, and the dev members - importers, builders and validators, which only dev builds run - left null in
	// Release, where the module's Add returns false without reaching Core.
	TCountingMember<assets::SAssetTypeRegistrar, assets::IAssetType> assetTypes {
		assets::MakeAssetTypeRegistrar(context), &AssetRegistrations.AssetTypes
	};
	SGameTypeRegistrar registrar;
	registrar.Types = reflect::STypeRegistrar { &counting, &SCountingRegistrar::Register };
	registrar.AssetTypes = assetTypes.Make();
#if FRT_WITH_DEV_TOOLS
	TCountingMember<assets::SImporterRegistrar, assets::IAssetImporter> importers {
		assets::MakeImporterRegistrar(context), &AssetRegistrations.Importers
	};
	TCountingMember<assets::SBuilderRegistrar, assets::IAssetBuilder> builders {
		assets::MakeBuilderRegistrar(context), &AssetRegistrations.Builders
	};
	TCountingMember<assets::SValidatorRegistrar, assets::IDataValidator> validators {
		assets::MakeValidatorRegistrar(context), &AssetRegistrations.Validators
	};
	registrar.Importers = importers.Make();
	registrar.Builders = builders.Make();
	registrar.Validators = validators.Make();
#endif
	RegisterFunction(&registrar);
	RegisteredTypes = counting.Offered;
	RefusedTypes = counting.Refused;
	reflect::FinalizeRegistrations();
}

void CGameModule::NotifyLoaded ()
{
	if (!bReleasedSinceLoad && !IsLoaded())
	{
		return;   // nothing was released and nothing loaded: nothing changed
	}
	// Changed: a type of the new module that is new, or whose schema record differs from the one it had (a rebind keeps
	// the TypeId, by name or FormerTypeNames), and a type of the released module that the new one did not register again
	// (gone: a released-type stub now).
	std::vector<uint16> changed;
	std::vector<reflect::TypeId> kept;
	if (IsLoaded())
	{
		ForEachTypeOfImage(Image, [&] (reflect::TypeId Type, const reflect::STypeInfo& Info)
		{
			const auto released = std::find_if(
				ReleasedTypes.begin(), ReleasedTypes.end(),
				[Type] (const SReleasedType& Released) { return Released.Type == Type; });
			if (released == ReleasedTypes.end() || !(released->Schema == Info.Schema))
			{
				changed.push_back(Type);
			}
			if (released != ReleasedTypes.end())
			{
				kept.push_back(Type);
			}
		});
	}
	for (const SReleasedType& released : ReleasedTypes)
	{
		if (std::find(kept.begin(), kept.end(), released.Type) == kept.end())
		{
			changed.push_back(released.Type);
		}
	}
	std::sort(changed.begin(), changed.end());
	ReleasedTypes.clear();
	bReleasedSinceLoad = false;
	platform::NotifyModuleLoaded(platform::SModuleLoadInfo { IsLoaded() ? Image : platform::SModuleImage {}, changed });
}

void CGameModule::Unload ()
{
	ForgetBuildLook();
#if !FRT_MONOLITHIC
	if (Handle)
	{
		// Before anything is released: which types the module had, and their schema records, for the next Load.
		ReleasedTypes.clear();
		ForEachTypeOfImage(Image, [this] (reflect::TypeId Type, const reflect::STypeInfo& Info)
		{
			ReleasedTypes.push_back(SReleasedType { Type, Info.Schema });
		});
		bReleasedSinceLoad = true;

		void* const module = Handle;
		const platform::SModuleImage image = Image;
		platform::SModuleReleaseSteps steps;
		if (Pool != nullptr)
		{
			// All of it, because Core code (builders, decoders, Analyze) calls the module's code through descriptors:
			// queued work dropped, running work waited for, every completion discarded, a new epoch started.
			steps.DrainPool = [this] { AbortToolsAndDrain(*Pool); };
		}
		steps.Unload = [module] { platform::UnloadModule(module); };
		platform::RunModuleRelease(image, steps);
		if (Pool != nullptr)
		{
			// Work submitted while the listeners ran is of the old types too (M5 decision 25).
			Pool->BumpEpoch();
		}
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
	RegisterFunction = nullptr;
	Image = {};
	CodeStamp = {};
	Name.Clear();
	SourcePath.clear();
	LoadedPath.clear();
	SourceWriteTime = 0;
}

bool CGameModule::IsNewerBuild (const std::filesystem::path& Path, int64 LoadedWriteTime)
{
#if FRT_WITH_GAME_HOT_RELOAD
	// Watched from the first Load on, loaded or not.
	if (Path.empty())
	{
		return false;
	}
	const int64 writeTime = GetWriteTime(Path);
	// No DLL at all (a clean, or a link that failed and deleted it) is nothing to reload yet.
	if (writeTime == 0 || writeTime == LoadedWriteTime)
	{
		return false;
	}
	std::filesystem::path pdb = Path;
	pdb.replace_extension(".pdb");
	return platform::IsFileWriteFinished(Path) && platform::IsFileWriteFinished(pdb);
#else
	(void)Path;
	(void)LoadedWriteTime;
	return false;
#endif
}

bool CGameModule::HasNewerBuild () const
{
	return IsNewerBuild(SourcePath, SourceWriteTime);
}


// Shared with the task that looks, which may outlive the module: it holds nothing else of it.
struct CGameModule::BuildLook_T
{
	std::filesystem::path Path;
	int64 LoadedWriteTime = 0;
	std::function<void()> BeforeForTest;
	// Held while the files are asked: IsFileWriteFinished opens the DLL for itself alone, and a copy of it would fail then.
	std::mutex Mutex;
	bool bForgotten = false;
	std::atomic<bool> bDone = false;
	bool bNewer = false;


	void Run ()
	{
		const std::scoped_lock lock(Mutex);
		if (!bForgotten)
		{
			if (BeforeForTest)
			{
				BeforeForTest();
			}
			bNewer = IsNewerBuild(Path, LoadedWriteTime);
			bDone.store(true, std::memory_order_release);
		}
	}
};


void CGameModule::ForgetBuildLook ()
{
	if (BuildLook != nullptr)
	{
		{
			const std::scoped_lock lock(BuildLook->Mutex);
			BuildLook->bForgotten = true;
		}
		BuildLook.reset();
	}
}

void CGameModule::LookForNewerBuild (bool bNow)
{
	bNow = bNow || Pool == nullptr;
	// One that nobody holds any more and that did not end was dropped by a drain of the pool.
	const bool bUnderWay =
		BuildLook != nullptr && (BuildLook.use_count() > 1 || BuildLook->bDone.load(std::memory_order_acquire));
	if (SourcePath.empty() || (bUnderWay && !bNow))
	{
		return;
	}
	ForgetBuildLook();
	BuildLook = std::make_shared<BuildLook_T>();
	BuildLook->Path = SourcePath;
	BuildLook->LoadedWriteTime = SourceWriteTime;
	BuildLook->BeforeForTest = BeforeBuildLookForTest;
	if (bNow)
	{
		BuildLook->Run();
		return;
	}
	Pool->Submit(jobs::EWorkPriority::High, jobs::NoCancelGroup, [look = BuildLook] { look->Run(); });
}

bool CGameModule::TakeNewerBuild ()
{
	if (BuildLook == nullptr || !BuildLook->bDone.load(std::memory_order_acquire))
	{
		return false;
	}
	const bool bNewer = BuildLook->bNewer;
	BuildLook.reset();
	return bNewer;
}

void* CGameModule::FindSymbol (const char* SymbolName) const
{
	return Handle != nullptr ? platform::FindModuleSymbol(Handle, SymbolName) : nullptr;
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
