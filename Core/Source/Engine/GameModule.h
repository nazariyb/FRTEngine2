#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Precision.h"
#include "Containers/String.h"
#include "Engine/GameTypes.h"
#include "Platform/ModuleImage.h"


namespace frt
{
class GameInstance;
}


namespace frt::jobs
{
class CWorkerPool;
}


namespace frt::config
{
class CConfig;
}


// The contract between the hosts and a game module: GameInstance's interface and the types it
// passes, including those whose inline code the module compiles itself - the string types
// (Containers/String.h) and ImGui's, as UI/ImGuiConfig.h configures them (32-bit ImWchar,
// IMGUI_USE_WCHAR32). Every name, text and path the game-facing types take or hold is an engine
// string type (FString / FStringView / FStringLiteral) or a std::filesystem::path. Bump on any
// change to them.
//
// Since 8 (asset manager M5, design §6.3.1, §14.7) it covers reflection too: Core reads the
// descriptor tables a module's image holds and calls the functions they point at, and the module
// calls Core back. So the contract also names
// - the descriptors (Reflect/TypeDesc.h): STypeDesc, SFieldDesc, SFieldMeta, SEnumDesc and
//   SEnumEntry, SContainerOps, SCustomOps, SUpgradeStep, SComputedTagDesc; SComputedValue, the one
//   value type a computed tag or a custom value's tag hands Core; SValidateContext with its
//   SValidateLookup table of registry lookups;
// - the registrar a module registers its types through without importing a Core symbol:
//   SGameTypeRegistrar (Engine/GameTypes.h) and reflect::STypeRegistrar, identical in every
//   configuration, and the fourth export, FrtRegisterGameTypes, calling GameInstance::RegisterTypes;
// - the reference value types at their final layout: assets::TAssetRef, TSoftAssetRef (8 bytes),
//   TRowRef, TSoftRowRef and SRowKey (16 bytes) (Assets/AssetRef.h);
// - the opaque handles upgraders take, reflect::SDataNodeRef and SUpgradeContext, and the exported
//   accessors of reflect::HDataNode and CDataTreeBuilder (Reflect/DataTree.h), which a module's
//   builtin custom ops call (CDataTreeBuilder's are all out of line, so no private member of it is
//   compiled into a module; a custom op writes events, never Finish). The function pointers'
//   signatures are pinned as well; a custom op reports a read failure as a message (FString), so
//   SDiagnostic was not part of the contract in 8 (it is from 9, below).
// Since 9 (asset manager M6, design §10.7, §14.7, M6 decision 2) game code reaches the asset
// runtime and implements the pipeline's interfaces, so the contract also names
// - SGameContext's Assets, WorldAssets and ModuleAssets (GameInstance.h), and the registrar's five
//   members { Types; AssetTypes; Importers; Builders; Validators; } (80 bytes,
//   Engine/GameTypes.h), each a POD with an inline Add, the dev members null in Release.
//   AssetTypes refused every registration in 9 (game asset types open with 10, below);
// - the vtables of IAssetImporter, IAssetBuilder, IBuildContext and IDataValidator
//   (Assets/Pipeline/Importers/AssetImporter.h, Assets/Pipeline/Builders/AssetBuilder.h,
//   Assets/Validation/DataValidator.h): each virtual's signature, in declaration order (the
//   vtable's order), and the types they pass - SImporterDesc; SAnalyzeContext, SAnalyzeInput and
//   SAnalyzeResult with the elements of its vectors (STagDecl and STagValue, SSubEntryDecl and
//   SPendingType, SEdgeDecl, SDiagnostic, which so joins the contract); SResolvedSettings with
//   SSettingValue, SProvenance, SSettingsSchema and SSettingsField; SAssetBuilderInfo, SBlobView,
//   SBuildAssetInfo, SBuildOutputs and SBuildOutputValue, SBuildRequest, STargetView and SAssetId;
//   SDataValidatorInfo, SDataValidatorLookup and SDataValidateContext with their function pointers;
//   the enums they carry; and CKeyWriter, whose size and the offset of the Error member its inline
//   HasError and GetError read are pinned (its other members are out of line). The vtable rule:
//   IBuildContext, which Core implements and the game calls, grows only by appending virtuals;
//   IAssetImporter, IAssetBuilder and IDataValidator, which the game implements and Core calls,
//   are frozen at 9, and a new virtual Core calls needs a bump;
// - SEnumEntry::FormerNames (40 bytes); SAssetRefConst and FRT_ASSET (Assets/AssetRefConst.h);
//   HAsset, TAssetHandle, TAssetPtr and CStreamableHandle (8 bytes each) and TAssetClone
//   (Assets/Runtime/); the reference value types' member functions; CDataTree's inline code.
//   The out-of-line rule: inline code in a game-visible runtime type touches no slot column - it
//   calls exported functions (Assets/Runtime/SlotApi.h) - and CAssetManager, CStreamableManager
//   and CLoadSet reach game code by reference only, so the slot table's layout is never module
//   ABI;
// - what that code passes and reads by value (Assets/Runtime/StreamableManager.h, SlotApi.h,
//   Priorities.h): SStreamingStats (SlotsPerState sized AssetStateCapacity, not AssetStateCount),
//   SStreamableChange and SLoadingPhaseScope, and the values of EAssetState, ELoadPriority,
//   EAssetChange and EPumpScope, which only grow by appending;
// - the function wrappers those members take, whose inline code the module compiles
//   (Functional/): TFunctionRef (PumpUntil, ICatalog::ForEachHardDependency) and TUniqueFunction
//   with its manager protocol, EFunctionOp (CStreamableHandle::OnComplete: Core relocates,
//   destroys and invokes a callable through functions the module instantiated);
// - ICatalog's const queries with SCatalogEntry (Assets/Catalog/Catalog.h), which game code
//   reaches through CAssetManager::GetCatalog and CStreamableManager::GetCatalog: ICatalog, which
//   Core implements and the game calls, grows only by appending virtuals, like IBuildContext.
// Since 10 (asset manager M9a, design §14.7; M9a decisions 1-8) models, meshes and materials are
// assets in game code, and game asset types register. Added to the contract:
// - the payloads: graphics::SRenderModel { TAssetHandle<SMesh> Mesh; TAssetSpan<TAssetHandle
//   <SMaterial>> Materials; } (Graphics/Model.h, 32 bytes), graphics::SMesh (Graphics/Mesh.h:
//   TAssetSpan streams and Sections, bounds, Flags; 128 bytes) with SMeshSection (64 bytes,
//   Assets/Types/MeshTypes.h), and SMaterial's v10 layout (Graphics/Render/Material.h: its texture
//   paths are TSoftAssetRef<STexture> ids; SourcePath, LastWriteTime, Version, RuntimeIndex, the
//   shader names, the raster members and their enums are gone); payloads are read-only (TAssetPtr
//   hands out const payloads); Comp_RenderModel { TAssetPtr<SRenderModel> Model; bool bVisible; }
//   (12 bytes); assets::TAssetSpan (Assets/Runtime/AssetSpan.h, 24 bytes) with SAssetHeapBlock;
// - the functions that make them in code: MakeMesh and SRenderModel::FromMesh (a transient model,
//   TAssetPtr<SRenderModel>); graphics::STexture is not readable (only its 8-byte reference is,
//   decision 6);
// - IAssetType's vtable as built in M9a (~IAssetType, GetInfo, Decode, Finalize, Unload,
//   GetPlaceholder, GetPool, GetReloadCost; Assets/Runtime/AssetType.h) and what it passes:
//   EPlaceholder, EDecodeResult, EFinalizeResult, ETrimReason, SIssueOrder, SDecodeInput,
//   SDecodeOutput, SFinalizeContext (with its function pointers), SUnloadContext,
//   SResidencyContext, SAssetTypeInfo with EAssetRole and EReloadPolicy, SAssetHeapBlock,
//   SAssetHeapTag, EAssetHeapClass and CAssetHeap::Allocate's signature. The vtable rule:
//   IAssetType is frozen at 10 (a new virtual Core calls needs a bump); the contexts grow only by
//   appending members a game type may ignore. IResidencyPool, ITexturePool and IGeometryPool are
//   implemented and called by Core only and are not module ABI: a game asset type's GetPool()
//   answers null (its slots are CpuData) - SGameTypeRegistrar::AssetTypes accepts game asset types
//   now (MakeModuleAssetTypeRegistrar: module-owned registrations, released with their module,
//   decision 8), refusing one whose GetPool() answers non-null, one without a decoder and one that
//   takes a Core type's name;
// - the two members IBuildContext appended in M9a, GetIntermediate and GetSubAssetRemap.
// A narrower contract with no layout or vtable change (M9a amendment 2d1f0e63), which needs no game edit: the build
// service runs IAssetImporter::Translate as a Translate step of its own only for an importer whose Core row names a
// TranslateBuilder (Model.Gltf; a game importer only through Core-Test's SetTranslateRowForTest seam). Such a step reads
// only its source and the files it names: GetUpstream answers it Missing with BUILD001, as GetIntermediate does, and a
// Translate that returns NeedInputs there fails with BUILD001. A game builder that calls its own importer's Translate
// in-process hands it the builder's context, whose GetUpstream answers as any builder's (NotReady, then NeedInputs).
// Since 11 (asset manager M10, design §14.4, §14.7) every asset a game uses comes through the asset
// manager: nothing makes one from a path any more, and no file is written because a game asked for it.
// - SGameContext (GameInstance.h) is five references: World, Assets, WorldAssets, ModuleAssets and
//   Config, 40 bytes. An input map, a material and a model are named with FRT_ASSET, loaded through a
//   load set (Preload, WaitUntilComplete) and taken with CAssetManager::LoadNow, which loads nothing
//   after that wait and, unlike TryGet, also gives the handle of one that did not load;
// - the input payloads a game reads (Input/InputActionData.h): SInputActionData, SInputActionEntry,
//   SInputActionMapData and SInputActionState; and the object that turns a map and a device into
//   states, input::CInputMapEvaluator (Input/InputMapEvaluator.h: one pointer, every member out of
//   line). The engine evaluates no map: whoever reads the actions owns an evaluator. With them the
//   frame it reads them in, SGameFrame and SGameInput (GameInstance.h), and what a game makes of the
//   actions for the fly camera, graphics::SFlyCameraInput, with UpdateFlyCamera (Graphics/FlyCamera.h);
// - CAssetManager's typed surface (Assets/Manager/AssetManager.h) and the value types it passes: the
//   primary asset names (SPrimaryAssetId, Assets/PrimaryAssetId.h, 32 bytes), the queries
//   (SAssetQuery with its term structs, Assets/Registry/AssetQuery.h) and the identity of an asset
//   made in code (SDerivedIdentity, Assets/Runtime/StreamableManager.h). Its members are exported and
//   not virtual, so one is added without a bump; what is pinned is each signature. SCatalogView and
//   what it is made of stay Core's own (Catalog.h only declares the name);
// - IComponentPool's two version accessors, GetVersion and GetStructuralVersion (ECS/ComponentPool.h):
//   a module compiles the vtable of the pool of each component it names, and Core calls it, so a
//   virtual added there needs a bump;
// - the members appended within 10 are part of it now: IBuildContext::RunTool, HasTranslate and
//   GetSubAssetRenames, SAnalyzeContext::Mounts, and ICatalog's later virtuals up to HasPathLookup.
//
// A module of an older version is refused at load, the message naming README.md's 'ABI version 11'
// note. The edits that note lists are proved by the frozen copy, Core-Test/FrozenTemplates/v10 (each
// marked "// MIGRATION v11:"), and by Core-Test/Engine/MigrationNoteV11Test.cpp for those neither
// template needed.
// Core-Test/Engine/GameModuleAbiTest.cpp pins every size and offset of them, so a layout change
// fails to compile until this number goes up with it.
//
// Each bump replaces Core-Test/FrozenTemplates/v<N> with the templates of the version before it,
// so the build proves that game code written for it still compiles (a rebuild is all a game
// needs, unless the bump's migration note in README.md says otherwise).
#define FRT_GAME_API_VERSION 11u

#if defined(FRT_HEADLESS)
#define FRT_GAME_MODULE_HEADLESS 1u
#else
#define FRT_GAME_MODULE_HEADLESS 0u
#endif

// What a module and the host loading it must agree on to share types: API version, headless
// layouts, real-number precision.
#define FRT_GAME_MODULE_ABI ((FRT_GAME_API_VERSION << 16u) | (FRT_GAME_MODULE_HEADLESS << 8u) | FRT_REAL_PRECISION)

/**
 * Makes a project a game module: one line in the game's sources, e.g.
 *     FRT_IMPLEMENT_GAME_MODULE(MyGame)
 * The game is a DLL the hosts (Launcher, Editor) load, finding these exports by name - or, in a
 * monolithic build, compiled into the game's own executable (with the launcher's code), where
 * Core calls them directly. A constructor that throws
 * yields null: no exception may cross the C boundary.
 */
#if FRT_MONOLITHIC
#define FRT_GAME_MODULE_EXPORT extern "C"
#else
#define FRT_GAME_MODULE_EXPORT extern "C" __declspec(dllexport)
#endif

// The game project's name (Premake: gameProject), so a monolithic executable can say which game
// it was built with.
#ifndef FRT_GAME_MODULE_NAME
#define FRT_GAME_MODULE_NAME ""
#endif

// FrtRegisterGameTypes: the game's reflected types (TGame::RegisterTypes; GameInstance's own
// registers none). The host calls it after the ABI check and before the asset stage starts.
// noexcept: an exception thrown while registering ends the process instead of crossing the C
// boundary.
#define FRT_IMPLEMENT_GAME_MODULE(TGame)\
	FRT_GAME_MODULE_EXPORT ::frt::GameInstance* FrtCreateGame () { try { return new TGame(); } catch (...) { return nullptr; } }\
	FRT_GAME_MODULE_EXPORT unsigned int FrtGameModuleAbi () { return FRT_GAME_MODULE_ABI; }\
	FRT_GAME_MODULE_EXPORT const char* FrtGameModuleName () { return FRT_GAME_MODULE_NAME; }\
	FRT_GAME_MODULE_EXPORT void FrtRegisterGameTypes (::frt::SGameTypeRegistrar* Registrar) noexcept\
	{\
		if (Registrar)\
		{\
			TGame::RegisterTypes(*Registrar);\
		}\
	}


namespace frt
{
/**
 * A game module: a DLL holding a game (Unreal's game modules; Handmade Hero's game DLL). The
 * launcher and the editor are generic executables that load one by name, so neither is built
 * per game, and the game's code stays a unit that can be rebuilt while running. In a monolithic
 * (Release) build there is no module: the game is its own executable, the engine linked in.
 *
 * One owner (design §6.1 "Module start-up and release"): CEngine holds the process's game module
 * (SEngineDesc::GameModule, CEngine::GetGameModule) and loads it in StartUp, after the worker pool
 * and before the asset stage, so the game's reflected types are registered before anything is
 * scanned. No host keeps one of its own; tests make their own.
 *
 * Load: the module's file, the ABI check, then its types - FrtRegisterGameTypes through the
 * registrar of reflect::MakeTypeRegistrar and, from ABI 9, the asset members' adapters
 * (MakeAssetTypeRegistrar, MakeImporterRegistrar, MakeBuilderRegistrar, MakeValidatorRegistrar; the
 * last three in dev builds only), under the module's image and build stamp
 * (platform::GetModuleBuildStamp) - and reflect::FinalizeRegistrations; then every module-release
 * listener's OnModuleLoaded learns which types changed (platform::NotifyModuleLoaded). The
 * registration always happens behind a barrier, because it changes the type registry that pool work
 * reads lock-free (Reflect/TypeRegistry.h): Unload's when a module was loaded, else one with no
 * image and nothing to unload (the first load, or the next build after a load that failed), with
 * its drain and its new epoch. A monolithic build calls the linked game's FrtRegisterGameTypes
 * directly, once, at start-up.
 *
 * Unload, the only place a game DLL is freed, runs the module-release barrier
 * (platform::RunModuleRelease, design §6.7, M5 decision 29): Gate, the worker pool's drain
 * (CancelAllAndDrain: no work of the module's code still runs or is queued), Discard, Callbacks,
 * ReleaseImage, ReleaseTypes, ReleaseModule (the type, component and CPU-profiler adapters
 * CEngine::StartUp registers, CCoreModuleReleaseListener), Verify (Debug), the unload itself,
 * AfterUnload, and then a new pool epoch, so a completion of work submitted during the release is
 * discarded too. Everything whose code lives in the module - game instances, and worlds the game
 * populated (their component pools are instantiated in it) - must be destroyed before Unload().
 *
 * Hot reload (FRT_WITH_GAME_HOT_RELOAD): a host polls HasNewerBuild, or LookForNewerBuild and
 * TakeNewerBuild where its frames must not wait for the drive, destroys all of the above
 * and has the engine reload it (CEngine::ReloadGameModule: Load(GetName()) again).
 */
class FRT_CORE_API CGameModule
{
public:
	// Pool: the worker pool the barrier drains and whose epoch it bumps after the unload (the
	// engine's); null for none (a test that runs no work).
	explicit CGameModule (jobs::CWorkerPool* Pool = nullptr);
	~CGameModule ();
	CGameModule (const CGameModule&) = delete;
	CGameModule& operator= (const CGameModule&) = delete;

	// Unloads the module loaded so far (Unload), then loads
	// <project>/Binaries/<platform>/<Name>-<Configuration>.dll (without a project: from the
	// executable's directory), checks it was built against this engine's ABI and registers its
	// types (see the class comment). With FRT_WITH_GAME_HOT_RELOAD the DLL is loaded from a copy,
	// so the build can overwrite it while it runs (see HasNewerBuild). Monolithic builds: the game
	// linked into the executable, whose name GetName() then returns; asking for another one only
	// logs that it is not there. Logs and returns false otherwise (GetLoadError says why) -
	// keeping the name, and with hot reload watching the build still, so that a fixed build can be
	// loaded the same way.
	bool Load (FStringView Name);
	// The same from Directory: <Directory>/<Name>-<Configuration>.dll (the engine's frozen
	// templates, which build outside any project).
	bool Load (FStringView Name, const std::filesystem::path& Directory);
	// The barrier (see the class comment); nothing when no module is loaded.
	void Unload ();
	bool IsLoaded () const { return CreateFunction != nullptr; }
	// The module last asked for, loaded or not.
	const FString& GetName () const { return Name; }
	// Why the last Load failed, in one line; empty after one that succeeded, and before any.
	const FString& GetLoadError () const { return LoadError; }
	// GetLoadError's text for a module, called Module in it, whose FrtGameModuleAbi answered BuiltAbi, another than
	// FRT_GAME_MODULE_ABI: the same for a DLL and for the game linked into a monolithic executable. One of an older game API
	// version may need source edits first, so its text names README.md's 'ABI version <N>' note; any other difference
	// (headless, precision, a newer version) a rebuild settles.
	static FString DescribeAbiMismatch (FStringView Module, uint32 BuiltAbi);
	// The last Load failed because there was no module file at all: not built yet (a fresh clone, a
	// clean), which a tool host takes in its stride, unlike a build that is there and does not load.
	bool IsMissing () const { return bMissing; }

	// The loaded module's image (the executable's in a monolithic build); empty when none is loaded.
	const platform::SModuleImage& GetImage () const { return Image; }
	// The file actually loaded - with hot reload the copy - while the module is loaded; empty
	// otherwise and in monolithic builds.
	const std::filesystem::path& GetLoadedPath () const { return LoadedPath; }
	// The build its types were registered under (platform::GetModuleBuildStamp); zeros when none
	// is loaded.
	const platform::SCodeStamp& GetCodeStamp () const { return CodeStamp; }
	// A symbol the loaded module exports besides the game's own (platform::FindModuleSymbol): a
	// tool's or a test's hook. Null when none is loaded, it exports no such name, or in a
	// monolithic build.
	void* FindSymbol (const char* SymbolName) const;
	// The types the module's FrtRegisterGameTypes handed the registrar at the last Load (each one a
	// FRT_REGISTER_TYPES entry; the types they bring along are not counted), and how many of
	// them the type registry refused.
	uint32 GetRegisteredTypeCount () const { return RegisteredTypes; }
	uint32 GetRefusedTypeCount () const { return RefusedTypes; }


	// What the module handed the registrar's asset members at the last Load (ABI 9, M6 decision 2), counted apart from
	// the types: a refused registration never fails a load. Offered counts the calls that reached Core (a member Core left
	// null - Importers, Builders and Validators in Release - reaches nothing), Refused those Core turned down (AssetTypes
	// always, in ABI 9).
	struct SRegistrationCount
	{
		uint32 Offered = 0u;
		uint32 Refused = 0u;
	};


	struct SAssetRegistrations
	{
		SRegistrationCount AssetTypes;
		SRegistrationCount Importers;
		SRegistrationCount Builders;
		SRegistrationCount Validators;
	};


	const SAssetRegistrations& GetAssetRegistrations () const { return AssetRegistrations; }

	// Prints nothing, not even failures (a tool host, whose standard output is its own; it reports
	// GetLoadError itself). Off by default: Load says what it loaded on stdout, failures on stderr.
	void SetQuiet (bool bInQuiet) { bQuiet = bInQuiet; }

	// FRT_WITH_GAME_HOT_RELOAD: the module's DLL was rebuilt since the last Load - which may
	// have failed - and the linker is done with it. Reloading is Load(GetName()) once
	// everything holding the module's code is gone. Always false otherwise.
	bool HasNewerBuild () const;
	// HasNewerBuild asked on the pool, for a host that asks every few frames: a drive that is busy answers after a second at
	// times. One look at a time; nothing before the first Load. bNow, or no pool: asked here, and whatever a worker is at is
	// waited for and forgotten. Owner thread, as TakeNewerBuild, which says once that a look found a newer build.
	void LookForNewerBuild (bool bNow = false);
	[[nodiscard]] bool TakeNewerBuild ();
	// Runs where a look runs, right before it asks for the files.
	void SetBeforeBuildLookForTest (std::function<void()> Before) { BeforeBuildLookForTest = std::move(Before); }
	// FRT_WITH_GAME_HOT_RELOAD: the DLL the build writes, which HasNewerBuild watches. Empty
	// otherwise.
	const std::filesystem::path& GetBuildPath () const { return SourcePath; }

	// A new game instance; null if the game's constructor failed.
	std::unique_ptr<GameInstance> CreateGame () const;

	// [Game] Module from the config (-Game:Module=<Name> on the command line); by default the
	// project's module (paths::GetProject).
	static FString GetConfiguredName (const config::CConfig& Config);

private:
	// A type the module had registered and the schema record it had (reflect::SSchemaRecord), taken
	// before the release, so the next Load can tell which types changed.
	struct SReleasedType;
	struct BuildLook_T;

	// HasNewerBuild of any build: the one at Path, against the write time that the loaded one had.
	static bool IsNewerBuild (const std::filesystem::path& Path, int64 LoadedWriteTime);
	void ForgetBuildLook ();
	bool LoadFrom (FStringView Name, const std::filesystem::path* Directory);
	bool Fail (FString Message);
	void RegisterTypes ();
	void NotifyLoaded ();

	jobs::CWorkerPool* Pool = nullptr;
	void* Handle = nullptr;
	GameInstance* (*CreateFunction)() = nullptr;
	void (*RegisterFunction)(SGameTypeRegistrar*) noexcept = nullptr;
	FString Name;
	FString LoadError;
	platform::SModuleImage Image;
	platform::SCodeStamp CodeStamp;
	uint32 RegisteredTypes = 0u;
	uint32 RefusedTypes = 0u;
	SAssetRegistrations AssetRegistrations;
	bool bQuiet = false;
	bool bMissing = false;
	// The types of the module released last, until the next Load compares against them.
	std::vector<SReleasedType> ReleasedTypes;
	bool bReleasedSinceLoad = false;
	// FRT_WITH_GAME_HOT_RELOAD: the build output, the copy actually loaded, and the output's
	// write time when it was copied. In every build, so the layout does not vary.
	std::filesystem::path SourcePath;
	std::filesystem::path LoadedPath;
	int64 SourceWriteTime = 0;
	std::function<void()> BeforeBuildLookForTest;
	std::shared_ptr<BuildLook_T> BuildLook;   // LookForNewerBuild's; null: none is under way, and nothing is to be told
};
}
