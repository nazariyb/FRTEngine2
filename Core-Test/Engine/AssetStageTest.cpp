// The asset stage (Engine/AssetStage.h; AssetManager-Design §8.1, §6.7, §9.1, §10.7; M6 decisions 4-6, 24-26, 37, 50, 52;
// piece K6): CAssetStage over a scratch project with non-ASCII paths, its own DDC (never the machine's), Core-TestGame as
// the game module, no window and no device. Invariants:
// - start-up and resolution: a cold start with no snapshot reads every engine font through ReadRaw, byte-equal to its file,
//   while the initial scan still runs, with no LOAD001 (decision 52); a stage with no project registry resolves them
//   through its private /Engine registry; an id a file added after the scan creates fails once with LOAD001; Resolve
//   answers a GUID constant, a path-only constant, a former path, Alias:Name and DataTable:T#Row with the same ids in dev
//   mode and in cooked mode over a loose cook, and a stale path hint resolves by GUID and logs one line (decisions 4, 5);
//   the [Assets] keys are read at StartUp (decision 38; M8 decision 35's GPU keys reach SStreamableDesc::Gpu, and an
//   IoStagingMB below 16 warns once where a GPU pool runs; M9b decision 16's BlasBuildsPerFrame reaches it too, 16 by
//   default, a set value as set and 0 kept as 0, the unlimited value); IsIdle counts a registry quiesced mid-scan as done; LoadNow by
//   text while the scan runs waits (a path for its record, a name for the scan) and an unknown name logs LOAD001 once;
// - the UI's fonts (design §14.6): CFontSet reads the four fonts through ReadRaw in a loading phase (no gameplay sync
//   load) and keeps no asset reference; a font that does not read is left out, a missing primary is ImGui's own font;
// - the hosts' services (decisions 25, 27, 52): the wait before BuildWorld completes a cold scan and logs the line
//   FRT.bat verify reads; the idle line comes once, after NoteWorldBuilt, counting each asset published since StartUp by
//   kind; the sync loads line comes once, at ShutDown, with the whole run's synchronous loads outside a phase and the
//   phases that held a request; the reload line reports the figures around a reload; an open document's edits load as
//   transient builds, an undo back to the file publishes the file's tree, and the dirty-documents hook builds the edit again
//   after a reload;
// - asset reload of data (decision 37): a rewritten document reloads into the same slot with ContentVersion + 1, one
//   Reloaded change; a malformed rewrite keeps the old payload and logs LOAD001 once, whether it breaks the $type or keeps
//   it and fails to build (a field of the wrong shape, a body that does not parse: the last good output decision 54 keeps
//   in service is no reload);
// - invariant 10: dev and cooked mode publish the same (id, change, ContentVersion) sequence and payload values;
// - V20 (decision 6): the exit destroys soft-cached game payloads before the image unmaps, the exit snapshot keeps the
//   game's type tables, and a second start (a child process) analyzes 0 records and hashes 0 files;
// - V22's unit half: Play-like sessions leave every slot's counts and state as they found them, and a leaked pointer
//   makes that check fail (the test asserts its own check can fail);
// - lifetimes (decision 50): a game-module static holding a Core asset is named by the exit's leak report and released
//   at DLL_PROCESS_DETACH without touching freed memory; the exit barrier clears the engine's Global set before its leak
//   report (M7 decision 6), so a slot the set alone holds is no leak and one a host's pointer holds too is reported once;
// - materials (M7 piece R7b; M9a decision 35): the exit barrier reports no leak for a world's materials once its load set and
//   its handles dropped them, and exactly one for a material a host's TAssetPtr still holds; a stage with no renderer
//   loads materials with the world's other assets and its idle line counts them (`material <m>`, `model 0, mesh 0`,
//   `sync loads 0`); a cooked-mode stage over a loose cook, given the package's mount table (CMountTable::ForPackage, decision 7), gives a material's decided
//   texture as its canonical id in the payload (M8 decision 11) and loads that cooked texture, claimed by id, into the
//   installed pool (decisions 4, 29), with no raw record; an unsaved edit of an open material document reloads the
//   material through a transient build (a payload swap in the same slot, ContentVersion + 1, decisions 23 and 26; M9a
//   decision 33) and an undo restores the file's value;
//   a pointer released after ShutDown is a no-op; a cooked stage
//   shuts down with Cached data and unloads every slot (the Release path); a ShutDown with no exit before it destroys a
//   worker-built table nobody finalized through its type although its drain moved the pool's epoch, and ends while the
//   initial scan is in flight; a barrier under a cooked stage points the never-loaded slots of the image at the sentinel;
// - V19 and decisions 24-26: reloads of Core-TestGame with the stage running - a table decode blocked inside the module
//   finishes before the old image unmaps, its output is freed before the resume and the re-issued decode runs the new
//   image's code (a child process: a deadlock fails instead of hanging); reads a backend holds report before the barrier
//   ends and are issued again; base -> base re-finalizes with 0 builds; base -> default changes the payload and the
//   Damage>=11 query; base -> renamed keeps the slot (a child process: renamed cannot share a process with base); base ->
//   layout rebuilds; base -> gone leaves held slots Unbound with LOAD001 and frees the rest; a dirty document's edit
//   survives with no DDC write; base -> field never serves an edit's transient build made for the old schema (no LOAD001,
//   no Failed change) to a held slot or to a load right after the hook; the empty-image barrier at the first module load is counted (M5's N6); a reload whose
//   build fails to load logs no LOAD001 and runs no dirty-documents hook.
// - textures (M8 decisions 4, 16, 31, 34): an engine-like stage - a GpuTextures pool over the fake device registered,
//   attached and installed as CRenderer::AttachAssets does - whose texture claims are released before the exit (as CEngine
//   releases the GPU scene's) exits with `0 leaked` through both exit paths (the exit barrier, then ShutDown; ShutDown alone)
//   and prints the pool's textures line, a claim still held is the one leak, and the renderer's detach (the drain, the
//   pump until idle, unregistered and uninstalled, ReleaseAll) leaves the stage to shut down; a stage with no pool (a
//   headless host's) fails a texture request once, naming that no GPU pool is installed (Development-Headless: no build).
// - the editor's commands (StartAssetCommands): made once, and only over a project's registry that runs; the stage's Pump makes a
//   requested plan, and the source folders are watched, from the start to the stop; an exit with a plan under way ends
//   them before the registry, and none are made after it, through both exit paths.
// Core-TestGame exists in Debug and Development only, and the dev pipeline in dev builds: in Release only the cooked
// stage's refusal, the idempotent shutdown and the font constants' GUIDs run.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Discovery/DiscoveryTestUtils.h"
#include "Assets/Meta/AssetWriterTestUtils.h"
#include "Assets/Meta/MigrationsTestUtils.h"
#include "Assets/Runtime/BoundedWaits.h"
#include "Assets/Runtime/FakeIoBackend.h"
#include "Assets/Registry/ToolRecordTestSupport.h"
#include "Assets/Tools/FakeExternalTool.h"
#include "Assets/Vcs/GitTestUtils.h"
#include "Log/LogCapture.h"
#include "TestGame/TestGame.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/BuiltinAssets.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSet.h"
#include "Assets/Editing/DocumentSnapshot.h"
#include "Assets/FileWatcherService.h"
#include "Assets/OwnerLock.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/Types/MeshType.h"
#include "Assets/Types/MeshTypes.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaTypes.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/DataTable.h"
#include "Assets/Types/RawType.h"
#include "Assets/Types/TextureType.h"
#include "Assets/Tools/ExternalTools.h"
#include "BuildConfig.h"
#include "Config/Config.h"
#include "Engine/AssetStage.h"
#include "Engine/Automation.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "EnginePaths.h"
#include "Graphics/MeshGeneration.h"
#include "Graphics/Model.h"
#include "Graphics/Render/Material.h"
#include "Assets/Types/MaterialType.h"
#include "Jobs/WorkerPool.h"
#include "Memory/MemoryPool.h"
#include "Platform/FileSystem.h"
#include "Platform/ModuleRelease.h"
#include "Platform/Platform.h"
#include "Platform/Thread.h"
#include "Platform/Timestamp.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

#if !defined(FRT_HEADLESS)
#include "imgui.h"

#include "Assets/Runtime/FakeCatalog.h"
#include "Graphics/FakeGeometryDevice.h"
#include "Graphics/FakeTextureDevice.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/Scene/GpuGeometryPool.h"
#include "Graphics/Render/Scene/GpuTexturePool.h"
#include "Graphics/Render/TextureAsset.h"
#include "UI/ImGuiFonts.h"
#endif

using namespace frt;
using namespace frt::assets;


// ---------------- What every configuration runs ----------------

// Release mounts a cook or does not start: with none, StartUp fails naming FRT.bat package, and the stage still shuts down
// cleanly (ShutDown after a failed StartUp, twice, and Pump after it, do nothing).
TEST(AssetStage, ACookedStageWithNoCookFailsNamingFrtBatPackageAndStillShutsDownTwice)
{
	const test::discovery::CDiscoveryTree tree("Стадія без куку 无");
	config::CConfig config;
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	CAssetStage stage;
	SAssetStageDesc desc;
	desc.Mode = EAssetStageMode::Cooked;
	desc.Config = &config;
	desc.Pool = &pool;
	desc.bHostBackend = false;
	desc.CookedContentDir = tree.Root / "Content";
	EXPECT_FALSE(stage.StartUp(desc));
	EXPECT_TRUE(stage.GetStartUpError().Contains("FRT.bat package")) << stage.GetStartUpError().CStr();
	EXPECT_TRUE(stage.GetStartUpError().Contains("AssetRegistry.bin")) << stage.GetStartUpError().CStr();
	EXPECT_FALSE(stage.IsStarted());
	EXPECT_EQ(stage.GetStreamableManager(), nullptr);
	stage.Pump(1u);
	stage.ShutDown();
	EXPECT_TRUE(stage.IsShutDown());
	stage.ShutDown();
	stage.Pump(2u);
}

// The engine's font constants carry the GUIDs of the committed metas beside the files (BuiltinAssets.h): parsed at compile
// time (pinned here byte by byte at the ends) and equal to what the metas say.
static_assert(builtin::RobotoMediumFont.Guid.Bytes[0] == 0x71u && builtin::RobotoMediumFont.Guid.Bytes[15] == 0x3cu);
static_assert(builtin::NotoSansCjkFont.Guid.Bytes[0] == 0xcfu && builtin::NotoSansCjkFont.Guid.Bytes[15] == 0x90u);
static_assert(builtin::NotoEmojiFont.Guid.Bytes[0] == 0xa4u && builtin::NotoEmojiFont.Guid.Bytes[15] == 0x2au);
static_assert(builtin::NotoSymbolsFont.Guid.Bytes[0] == 0x84u && builtin::NotoSymbolsFont.Guid.Bytes[15] == 0xa7u);
static_assert(std::size(builtin::UiFonts) == 4u);

TEST(AssetStage, TheBuiltinFontConstantsCarryTheGuidsOfTheCommittedMetas)
{
	for (const SAssetRefConst& font : builtin::UiFonts)
	{
		const FStringView path = font.Path;
		ASSERT_TRUE(path.StartsWith("/Engine/")) << FString(path).CStr();
		const std::filesystem::path meta =
			paths::GetEngineContentDir() / FString::Format("{}.meta", path.Mid(8u)).ToPath();
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(meta);
		ASSERT_TRUE(bytes.has_value()) << FString::FromPath(meta).CStr();
		const FString text(
			FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())));
		EXPECT_TRUE(text.Contains(FString::Format("Guid: {}", font.Guid.ToString()))) << FString(path).CStr() << "\n"
			<< text.CStr();
	}
}


#if FRT_WITH_DEV_TOOLS && !FRT_MONOLITHIC
namespace
{
using namespace frt::test_game;

// ---------------- The scratch project ----------------

// Hero: a Test.Named document (moved from /Project/Old/Hero.frt: its meta keeps the former path). Rifle and Pistol:
// TestGame.Weapon (Primary "Weapon"; Damage left to its C++ default). Ammo: a table of TestGame.AmmoRow. Blob: a Raw file.
#define FRT_STAGE_HERO_GUID "6b2f0c1d3e4a4f5b9c6d7e8f9a0b1c2d"
#define FRT_STAGE_RIFLE_GUID "7c3a1d2e4f5b405c8d7e9f0a1b2c3d4e"
#define FRT_STAGE_PISTOL_GUID "8d4b2e3f5a6c416d9e8f0a1b2c3d4e5f"
#define FRT_STAGE_AMMO_GUID "9e5c3f4a6b7d427e8f9a1b2c3d4e5f60"
#define FRT_STAGE_BLOB_GUID "a06d4a5b7c8e438f9a0b2c3d4e5f6071"
#define FRT_STAGE_LATE_GUID "b17e5b6c8d9f4490ab1c3d4e5f607182"

constexpr SAssetRefConst HeroRef = FRT_ASSET(FRT_STAGE_HERO_GUID, "/Project/Data/Hero.frt");
constexpr SAssetRefConst RifleRef = FRT_ASSET(FRT_STAGE_RIFLE_GUID, "/Project/Weapons/Rifle.frt");
constexpr SAssetRefConst PistolRef = FRT_ASSET(FRT_STAGE_PISTOL_GUID, "/Project/Weapons/Pistol.frt");
constexpr SAssetRefConst AmmoRef = FRT_ASSET(FRT_STAGE_AMMO_GUID, "/Project/Data/Ammo.frt");
constexpr SAssetRefConst BlobRef = FRT_ASSET(FRT_STAGE_BLOB_GUID, "/Project/Raw/Blob.bin");
constexpr SAssetRefConst LateRef = FRT_ASSET(FRT_STAGE_LATE_GUID, "/Project/Data/Late.frt");

constexpr FStringLiteral HeroText = "$type: Test.Named\nDisplayName: Hero\n";
constexpr FStringLiteral RifleText = "$type: TestGame.Weapon\n$version: 2\nDamageType: Fire\n";
constexpr FStringLiteral PistolText = "$type: TestGame.Weapon\n$version: 2\nRoundsPerMinute: 300\n";
constexpr FStringLiteral AmmoText =
	"$type: frt.DataTable\n$rowType: TestGame.AmmoRow\nRows:\n  Rifle556: { Damage: 9, Caliber: \"5.56\" }\n"
	"  Pistol9: { Speed: 250 }\n";
constexpr FStringLiteral BlobText = "raw bytes of the blob \xD0\x91\xD0\xBB\xD0\xBE\xD0\xB1";


// A Core asset type's reference target, as Core-TestGame names it: TAssetPtr<STestRawTarget> holds a frt.Raw slot.
struct STestRawTarget
{};
}


FRT_DECLARE_TYPE(STestRawTarget, "frt.Raw");


namespace
{
std::filesystem::path EngineDirOf (const std::filesystem::path& Root)
{
	return Root / "Engine";
}

std::filesystem::path ProjectDirOf (const std::filesystem::path& Root)
{
	return Root / FStringView("Проєкт 项目").ToPath();
}

std::filesystem::path DdcDirOf (const std::filesystem::path& Root)
{
	return Root / FStringView("Кеш DDC 缓存").ToPath();
}

bool WriteText (const std::filesystem::path& Path, FStringView Text)
{
	return platform::WriteFileBytes(Path, Text.AsBytes());
}

// Content below the project's Content/, with its meta (that GUID, those former paths).
bool WriteProjectFile (
	const std::filesystem::path& Root,
	FStringView Relative,
	FStringView Text,
	FStringView Guid,
	std::vector<FString> FormerPaths = {})
{
	const std::filesystem::path path = ProjectDirOf(Root) / "Content" / Relative.ToPath();
	SAssetMeta meta;
	meta.Guid = SGuid::Parse(Guid).value_or(SGuid {});
	meta.FormerPaths = std::move(FormerPaths);
	FString metaText;
	return meta.Guid.IsValid() && EmitMeta(meta, metaText) && WriteText(path, Text)
		&& WriteText(std::filesystem::path(path) += ".meta", metaText.View());
}

/**
 * The scratch project below Root: the rule files (the engine's fonts and the project's Raw/*.bin are frt.Raw), current
 * migrations at both roots (no MIG001), Hero, Rifle, Pistol, Ammo and Blob with their metas, and - with bFonts - a copy of
 * the engine's four fonts with their committed metas (about 7.5 MB).
 */
bool WriteProject (const std::filesystem::path& Root, bool bFonts)
{
	const std::filesystem::path engine = EngineDirOf(Root);
	const std::filesystem::path project = ProjectDirOf(Root);
	std::error_code ec;
	std::filesystem::create_directories(engine / "Content", ec);
	std::filesystem::create_directories(project / "Content", ec);
	bool bOk = WriteText(
		engine / "Config" / "Assets.yml", "FormatVersion: 1\nScan:\n  Raw: [ \"/Engine/Fonts/*.{ttf,otf}\" ]\n")
		&& WriteText(project / "Config" / "Assets.yml", "FormatVersion: 1\nScan:\n  Raw: [ \"/Project/Raw/*.bin\" ]\n");
	test::meta::WriteCurrentMigrations(engine);
	test::meta::WriteCurrentMigrations(project);
	bOk = bOk
		&& WriteProjectFile(Root, "Data/Hero.frt", HeroText, FRT_STAGE_HERO_GUID, { FString("/Project/Old/Hero.frt") });
	bOk = bOk && WriteProjectFile(Root, "Weapons/Rifle.frt", RifleText, FRT_STAGE_RIFLE_GUID);
	bOk = bOk && WriteProjectFile(Root, "Weapons/Pistol.frt", PistolText, FRT_STAGE_PISTOL_GUID);
	bOk = bOk && WriteProjectFile(Root, "Data/Ammo.frt", AmmoText, FRT_STAGE_AMMO_GUID);
	bOk = bOk && WriteProjectFile(Root, "Raw/Blob.bin", BlobText, FRT_STAGE_BLOB_GUID);
	if (bFonts)
	{
		const std::filesystem::path fonts = engine / "Content" / "Fonts";
		std::filesystem::create_directories(fonts, ec);
		for (const SAssetRefConst& font : builtin::UiFonts)
		{
			const FString name(FStringView(font.Path).Mid(14u));   // after "/Engine/Fonts/"
			const std::filesystem::path source = paths::GetEngineContentDir() / "Fonts" / name.ToPath();
			for (const std::filesystem::path& file : { source, std::filesystem::path(source) += ".meta" })
			{
				bOk = bOk
					&& std::filesystem::copy_file(
						file, fonts / file.filename(), std::filesystem::copy_options::overwrite_existing, ec);
			}
		}
	}
	return bOk;
}

SMountRoots RootsOf (const std::filesystem::path& Root, bool bProject = true)
{
	SMountRoots roots;
	roots.EngineDir = EngineDirOf(Root);
	roots.EngineContentDir = EngineDirOf(Root) / "Content";
	roots.EngineConfigDir = EngineDirOf(Root) / "Config";
	roots.ProjectDir = bProject ? ProjectDirOf(Root) : std::filesystem::path();
	return roots;
}

double NowSeconds ()
{
	return platform::TimestampToSeconds(platform::ReadTimestamp());
}


// A release listener that counts barriers (and the empty-image ones) and runs a hook in each phase.
class CPhaseListener final : public platform::IModuleReleaseListener
{
public:
	CPhaseListener () { bAdded = platform::AddModuleReleaseListener(*this); }

	virtual ~CPhaseListener () override
	{
		if (bAdded)
		{
			platform::RemoveModuleReleaseListener(*this);
		}
	}

	virtual void OnModuleRelease (platform::EModuleReleasePhase Phase, const platform::SModuleImage& Image) override
	{
		if (Phase == platform::EModuleReleasePhase::Gate)
		{
			++Barriers;
			EmptyBarriers += Image.Begin == nullptr && Image.End == nullptr ? 1u : 0u;
		}
		if (OnPhase)
		{
			OnPhase(Phase, Image);
		}
	}

	std::function<void(platform::EModuleReleasePhase, const platform::SModuleImage&)> OnPhase;
	uint32 Barriers = 0u;
	uint32 EmptyBarriers = 0u;
	bool bAdded = false;
};


/**
 * The stage over the scratch project at Root, with Core-TestGame loaded first (decision 39's order): a pool, the core
 * release listener, the module, a DDC below Root, a config ([AssetsEditor] VcsProvider=None: no git), optionally a watcher.
 * Usable in a child process (no GoogleTest): every step answers whether it worked.
 */
struct SStageWorld
{
	struct SOptions
	{
		EAssetStageMode Mode = EAssetStageMode::Dev;
		bool bProject = true;   // false: no project (the stage's private /Engine registry)
		bool bWriter = true;
		bool bLoadSnapshots = false;
		bool bWatcher = false;
		bool bWaitForScan = true;
		// The stage reads through CFakeIoBackend (ManualStep, cancelled reads reported at once) wrapping a blocking backend:
		// no read reaches the stage until the test completes it (Fake->CompleteNext and friends).
		bool bManualReads = false;
		FStringView Variant = "base";
		bool bLoadGame = true;
		std::function<void(const SAssetOp* Op)> OnFinishingAssetOp;
		// Cooked mode: the stage's mount table (a package's, CMountTable::ForPackage: what the cooked raw-file resolver maps
		// through, M7 decision 7) instead of the scratch tree's.
		std::shared_ptr<const CMountTable> CookedMounts;
	};


	explicit SStageWorld (const std::filesystem::path& InRoot, uint32 Threads = 4u)
		: Root(InRoot)
		, Variant("FRT_TEST_GAME_VARIANT", "base")
		, Pool(jobs::SWorkerPoolDesc { .ThreadCount = Threads, .Name = "FRT StageTest" })
		, Module(&Pool)
	{
		Module.SetQuiet(true);
		Config.SetOverride("AssetsEditor", "VcsProvider", "None");
		bDdc = Ddc.Open(DdcDirOf(Root));
	}

	~SStageWorld ()
	{
		Exit();
		Module.Unload();
		Watcher.reset();
		Ddc.Close();
	}

	FString LoadGame (FStringView InVariant)
	{
		platform::SetEnvironmentValue("FRT_TEST_GAME_VARIANT", InVariant);
		if (!Module.Load(ModuleName, GetTestBinariesDir()))
		{
			return Module.GetLoadError();
		}
		return Module.GetRefusedTypeCount() == 0u
			? FString()
			: FString(reflect::CTypeRegistry::Get().GetLastErrorText());
	}

	// Starts the stage (the game first, when asked): empty when it started (and, with bWaitForScan, scanned).
	FString Start (const SOptions& Options)
	{
		if (!bDdc)
		{
			return "the DDC did not open";
		}
		if (Options.bLoadGame && !Module.IsLoaded())
		{
			if (FString error = LoadGame(Options.Variant); !error.IsEmpty())
			{
				return error;
			}
		}
		Mounts = std::make_shared<const CMountTable>(CMountTable::Resolve(RootsOf(Root, Options.bProject), nullptr));
		if (Options.bWatcher && Watcher == nullptr)
		{
			SFileWatcherSettings settings;
			settings.SettleMs = 50u;
			Watcher = std::make_unique<CFileWatcherService>(settings);
			for (const SMount& mount : Mounts->GetMounts())
			{
				Watcher->AddMount(mount.ContentDir);
				Watcher->AddMount(mount.RulesFile.parent_path());
			}
		}
		if (Options.bManualReads && Fake == nullptr)
		{
			test::CFakeIoBackend::SDesc fake;
			fake.Seed = 7u;
			fake.Mode = test::CFakeIoBackend::EMode::ManualStep;
			fake.bReportCancelledAtOnce = true;
			Fake = std::make_unique<test::CFakeIoBackend>(fake);
			Inner = platform::CreateBlockingIoBackend();
			Fake->SetInner(Inner.get());
		}
		Stage = std::make_unique<CAssetStage>();
		SAssetStageDesc desc;
		desc.Mode = Options.Mode;
		desc.Config = &Config;
		desc.Pool = &Pool;
		desc.Backend = Options.bManualReads ? Fake.get() : nullptr;
		desc.bHostBackend = false;
		desc.Mounts =
			Options.Mode == EAssetStageMode::Cooked && Options.CookedMounts != nullptr ? Options.CookedMounts : Mounts;
		desc.Watcher = Options.bWatcher ? Watcher.get() : nullptr;
		desc.Ddc = &Ddc;
		desc.ProjectDir = Options.bProject ? ProjectDirOf(Root) : std::filesystem::path();
		desc.bAssetWriter = Options.bWriter;
		desc.OnFinishingAssetOp = Options.OnFinishingAssetOp;
		desc.bLoadSnapshots = Options.bLoadSnapshots;
		desc.CookedContentDir = GetCookedDir(ProjectDirOf(Root), GetCurrentTarget()) / "Content";
		if (!Stage->StartUp(desc))
		{
			return FString::Format("StartUp failed: {}", Stage->GetStartUpError());
		}
		if (Options.bWaitForScan && !WaitForScan())
		{
			return "the initial scan did not complete within 60 s";
		}
		return {};
	}

	// The module again, as CEngine::ReloadGameModule loads it (the barrier, the new build, the stage's resume), with the
	// variant InVariant; empty when it loaded.
	FString Reload (FStringView InVariant)
	{
		FString error = LoadGame(InVariant);
		Stage->OnModuleLoaded(Module);
		return error;
	}

	// Decision 52: what the hosts wait with before BuildWorld.
	bool WaitForScan ()
	{
		CStreamableManager& manager = Manager();
		return manager.PumpUntil([&] { return manager.IsInitialScanComplete(); }, 60.0);
	}

	// One frame of a host: the pool's completions, then the stage's full Pump.
	void Frame ()
	{
		Pool.PumpCompletions();
		Stage->Pump(++FrameNumber);
	}

	// Frames until Done holds after one (at most Seconds); returns whether it did. Done sees each frame's GetChanges.
	template <typename F>
	bool FramesUntil (F&& Done, double Seconds = 20.0)
	{
		const double deadline = NowSeconds() + Seconds;
		do
		{
			if (NowSeconds() > deadline)
			{
				return false;
			}
			Frame();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		while (!Done());
		return true;
	}

	bool WaitIdle (double Seconds = 30.0)
	{
		return FramesUntil([&] { return Assets().IsIdle(); }, Seconds);
	}

	// Decision 6's exit, then decision 50's shutdown; the module stays loaded only without bUnload.
	void Exit (bool bUnload = true)
	{
		if (Stage != nullptr)
		{
			if (bUnload)
			{
				Stage->UnloadGameModuleForExit(Module);
			}
			Stage->ShutDown();
			Stage.reset();
		}
	}

	// Cooks the project for this executable's target through the running dev stage's registry and build service.
	SCookResult Cook ()
	{
		SCookDesc desc;
		desc.Registry = Stage->GetCatalogRegistry();
		desc.Service = Stage->GetBuildService();
		desc.OutputDir = GetCookedDir(ProjectDirOf(Root), GetCurrentTarget());
		return RunCook(desc);
	}

	[[nodiscard]] CAssetManager& Assets () const { return Stage->GetAssets(); }
	[[nodiscard]] CStreamableManager& Manager () const { return *Stage->GetStreamableManager(); }
	[[nodiscard]] static CSlotTable& Table () { return *CSlotTable::GetCurrent(); }

	std::filesystem::path Root;
	test::CScopedEnvironment Variant;
	jobs::CWorkerPool Pool;
	const CCoreModuleReleaseListener Core;
	CGameModule Module;
	CDerivedDataCache Ddc;
	bool bDdc = false;
	config::CConfig Config;
	std::shared_ptr<const CMountTable> Mounts;
	std::unique_ptr<CFileWatcherService> Watcher;
	// Before the stage: they outlive it (decision 50's order: the stage drains the dispatcher before the backend goes).
	std::unique_ptr<platform::IIoBackend> Inner;
	std::unique_ptr<test::CFakeIoBackend> Fake;
	std::unique_ptr<CAssetStage> Stage;
	uint64 FrameNumber = 0u;
};


// A field of a payload, by its reflected name and offset (the test cannot name the module's structs).
template <typename T>
const T* FieldOf (const void* Payload, reflect::TypeId Type, FStringView Field)
{
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(Type);
	if (Payload == nullptr || info == nullptr)
	{
		return nullptr;
	}
	for (const reflect::SFieldInfo& field : info->Fields)
	{
		if (field.Name == Field)
		{
			return reinterpret_cast<const T*>(static_cast<const uint8*>(Payload) + field.Offset);
		}
	}
	return nullptr;
}

FString DisplayNameOf (HAsset Slot)
{
	const FString* name =
		FieldOf<FString>(assets::detail::GetPayload(Slot), SStageWorld::Table().GetType(Slot), "DisplayName");
	return name != nullptr ? *name : FString("<none>");
}

std::optional<int32> DamageOf (HAsset Slot)
{
	const int32* damage =
		FieldOf<int32>(assets::detail::GetPayload(Slot), SStageWorld::Table().GetType(Slot), "Damage");
	return damage != nullptr ? std::optional<int32>(*damage) : std::nullopt;
}

uint32 CountLines (const test::CLogCapture& Capture, FStringView Text)
{
	return static_cast<uint32>(std::count_if(
		Capture.GetEntries().begin(), Capture.GetEntries().end(),
		[&] (const test::CLogCapture::SEntry& Entry) { return Entry.Line.Contains(Text); }));
}

FString DescribeLines (const test::CLogCapture& Capture)
{
	FString text;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		text += entry.Line;
	}
	return text;
}

FString DescribeProblems (std::span<const SDiagnostic> Problems)
{
	FString text;
	for (const SDiagnostic& problem : Problems)
	{
		text.AppendFormat(
			"\n  [{}] {} {}: {}", FormatDiagnosticCode(problem.Code), problem.Subject, problem.FieldPath,
			problem.Message);
	}
	return text;
}

::testing::AssertionResult IsTestGameBuilt ()
{
	std::error_code ec;
	const std::filesystem::path file = GetModuleFile(GetTestBinariesDir(), ModuleName);
	return std::filesystem::is_regular_file(file, ec)
		? ::testing::AssertionSuccess()
		: (::testing::AssertionFailure() << FString::FromPath(file).CStr()
			<< " is not built: build Core-TestGame (it builds with Core-Test)");
}


// Every live slot's (public refs, private refs, pins, state), by id: what a Play-like session must leave as it found it.
struct SSlotSnapshot
{
	uint64 Id = 0u;
	uint32 Public = 0u;
	uint32 Private = 0u;
	uint32 InFlight = 0u;
	EAssetState State = EAssetState::Registered;

	auto operator<=> (const SSlotSnapshot&) const = default;
};


std::vector<SSlotSnapshot> SnapshotSlots ()
{
	std::vector<SSlotSnapshot> slots;
	const CSlotTable& table = SStageWorld::Table();
	table.ForEachLive([&] (HAsset Slot)
	{
		slots.push_back(SSlotSnapshot {
			table.GetId64(Slot).Value, table.GetCount(Slot, ESlotCount::Public),
			table.GetCount(Slot, ESlotCount::Private), table.GetCount(Slot, ESlotCount::InFlight), table.GetState(Slot)
		});
	});
	std::sort(slots.begin(), slots.end());
	return slots;
}


// Table installed as the process-wide mount table (paths::ToMountPath) for the scope's life, and the one found before put
// back on every way out, an ASSERT's early return included, so a failing test never leaves later tests resolving paths
// against its deleted scratch tree.
class CScopedMountTable
{
public:
	explicit CScopedMountTable (std::shared_ptr<const CMountTable> Table)
		: Previous(paths::GetMountTable())
	{
		paths::SetMountTable(std::move(Table));
	}

	~CScopedMountTable () { paths::SetMountTable(std::move(Previous)); }

	CScopedMountTable (const CScopedMountTable&) = delete;
	CScopedMountTable& operator= (const CScopedMountTable&) = delete;

private:
	std::shared_ptr<const CMountTable> Previous;
};
}


// ---------------- The fixture ----------------


class AssetStageTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		ASSERT_TRUE(IsTestGameBuilt());
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree =
			std::make_unique<test::discovery::CDiscoveryTree>(FString::Format("Стадія 阶段 {}", test->name()).View());
		ASSERT_TRUE(WriteProject(Tree->Root, WantsFonts()));
		World = std::make_unique<SStageWorld>(Tree->Root);
		ASSERT_TRUE(World->bDdc);
	}

	virtual void TearDown () override
	{
		World.reset();
		// M9c: every stage configures the process's external tools; the next case starts from the defaults.
		CExternalTools::Get().ResetForTest();
		// After the stage: its manager frees the payloads it still holds (materials' names included) into this pool
		// (UseMemoryPool).
		MemoryPool.reset();
		Tree.reset();
	}

	[[nodiscard]] virtual bool WantsFonts () const { return false; }

	// FRT_TEST_MEMORY_POOL's arena, claimed as the primary instance, for a case whose stage allocates from it (material
	// payloads are memory::NewUnmanaged's, their names FStrings), owned by the fixture so that it outlives TearDown's
	// World.reset(): the stage shuts down with its pool standing on every way out of the test body, an ASSERT's early return
	// included - a test-body pool would be gone by then, and the manager would free into a dead arena instead of the test
	// failing.
	void UseMemoryPool ()
	{
		MemoryPool.emplace(64ull * 1024ull * 1024ull);
		MemoryPool->MakeThisPrimaryInstance();
	}

	void Start (const SStageWorld::SOptions& Options = {})
	{
		const FString error = World->Start(Options);
		ASSERT_TRUE(error.IsEmpty()) << error.CStr();
	}

	std::unique_ptr<test::discovery::CDiscoveryTree> Tree;
	std::optional<memory::CMemoryPool> MemoryPool;   // declared before World: it outlives the stage
	std::unique_ptr<SStageWorld> World;
};


class AssetStageFontTest : public AssetStageTest
{
protected:
	[[nodiscard]] virtual bool WantsFonts () const override { return true; }
};


// ---------------- Fonts and the initial scan (decision 52) ----------------

// A cold start (no snapshot) reads every font while the initial scan still runs: each ReadRaw waits for its own record,
// never fails for timing, and the bytes are the file's.
TEST_F(AssetStageFontTest, AColdStartWithNoSnapshotReadsEveryEngineFontThroughReadRawByteEqualToItsFile)
{
	test::CLogCapture capture;
	SStageWorld::SOptions options;
	options.bWaitForScan = false;
	Start(options);
	EXPECT_EQ(World->Stage->GetCatalogRegistry()->GetSnapshotReports().size(), 0u);
	for (const SAssetRefConst& font : builtin::UiFonts)
	{
		std::vector<uint8> bytes;
		ASSERT_TRUE(World->Assets().ReadRaw(font, bytes)) << FStringView(font.Path).ToStdString();
		const std::filesystem::path file =
			EngineDirOf(Tree->Root) / "Content" / FStringView(font.Path).Mid(8u).ToPath();
		const std::optional<std::vector<uint8>> expected = platform::ReadFileBytesUncached(file);
		ASSERT_TRUE(expected.has_value());
		EXPECT_EQ(bytes, *expected) << FStringView(font.Path).ToStdString();
	}
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u) << DescribeLines(capture).CStr();
	EXPECT_EQ(World->Manager().GetStats().FailedTotal, 0u);
	// The copies are the caller's: nothing holds a font after the next Pump (a slot is Cached, or freed when the scan's
	// later commits changed its record after it loaded).
	World->Frame();
	for (const SAssetRefConst& font : builtin::UiFonts)
	{
		const HAsset slot = assets::detail::FindLoaded(GetIdOf(font));
		EXPECT_EQ(SStageWorld::Table().GetCount(slot, ESlotCount::Public), 0u) << FStringView(font.Path).ToStdString();
		EXPECT_NE(assets::detail::GetState(slot), EAssetState::Ready) << FStringView(font.Path).ToStdString();
	}
}

// Decision 52: where no project registry runs (no project; [Assets] Registry=0), the stage reads a private read-only
// registry over /Engine alone - the fonts resolve; GetAssetRegistry stays null; nothing of /Project is known.
TEST_F(AssetStageFontTest, AStageWithNoProjectRegistryResolvesTheEngineFontsThroughAPrivateEngineRegistry)
{
	for (const bool bProject : { false, true })
	{
		SCOPED_TRACE(bProject ? "[Assets] Registry=0" : "no project");
		if (bProject)
		{
			World->Config.SetOverride("Assets", "Registry", "0");
		}
		SStageWorld::SOptions options;
		options.bProject = bProject;
		options.bWriter = false;
		Start(options);
		EXPECT_EQ(World->Stage->GetAssetRegistry(), nullptr);
		ASSERT_NE(World->Stage->GetCatalogRegistry(), nullptr);
		EXPECT_FALSE(World->Stage->GetCatalogRegistry()->IsWriter());
		std::vector<uint8> bytes;
		EXPECT_TRUE(World->Assets().ReadRaw(builtin::RobotoMediumFont, bytes));
		EXPECT_FALSE(bytes.empty());
		EXPECT_EQ(
			World->Assets().Resolve(FStringView("/Engine/Fonts/Roboto-Medium.ttf")),
			GetIdOf(builtin::RobotoMediumFont));
		EXPECT_FALSE(World->Assets().Resolve(FStringView("/Project/Data/Hero.frt")).has_value());
		World->Exit(false);
	}
}

#if !defined(FRT_HEADLESS)
// Design §14.6: the UI's font set reads the engine's fonts through ReadRaw, in a loading phase (no gameplay sync load), on a
// cold start whose scan still runs: one font of four sources whose bytes are the files', and no font slot held afterwards.
TEST_F(AssetStageFontTest, TheUiFontSetReadsTheFourFontsThroughTheStageInALoadingPhaseAndHoldsNoAssetReference)
{
	test::CLogCapture capture;
	SStageWorld::SOptions options;
	options.bWaitForScan = false;
	Start(options);
	ASSERT_FALSE(World->Manager().IsInitialScanComplete()) << "the scan was complete: nothing was tested";
	ImFontAtlas* atlas = IM_NEW(ImFontAtlas)();
	ui::CFontSet fonts;
	ImFont* font = nullptr;
	{
		SLoadingPhaseScope phase = World->Manager().BeginLoadingPhase("UI start-up");
		font = fonts.AddTo(*atlas, World->Assets(), builtin::UiFonts, 16.0f);
	}
	ASSERT_NE(font, nullptr);
	EXPECT_EQ(font->Sources.Size, 4);
	size_t fileBytes = 0u;
	for (const SAssetRefConst& ref : builtin::UiFonts)
	{
		std::error_code ec;
		fileBytes += static_cast<size_t>(std::filesystem::file_size(
			EngineDirOf(Tree->Root) / "Content" / FStringView(ref.Path).Mid(8u).ToPath(), ec));
	}
	EXPECT_EQ(fonts.GetMemoryBytes(), fileBytes);
	EXPECT_EQ(FStringView(font->Sources[0]->Name), FStringView("Roboto-Medium.ttf"));
	const SStreamingStats stats = World->Manager().GetStats();
	EXPECT_EQ(stats.SyncLoadsInGameplay, 0u) << "the loading phase's ReadRaws are no gameplay sync loads";
	EXPECT_EQ(stats.LoadNowTotal, 4u);
	EXPECT_EQ(CountLines(capture, "LOAD0"), 0u) << DescribeLines(capture).CStr();
	World->Frame();
	for (const SAssetRefConst& ref : builtin::UiFonts)
	{
		EXPECT_EQ(SStageWorld::Table().GetCount(assets::detail::FindLoaded(GetIdOf(ref)), ESlotCount::Public), 0u)
			<< FStringView(ref.Path).ToStdString();
	}
	IM_DELETE(atlas);
	fonts.Release();
}

// A font that does not read is missing: a missing fallback is left out, a missing primary is ImGui's built-in font (and
// its fallbacks are not merged into that), each failure said once by the load.
TEST_F(AssetStageFontTest, AFontThatDoesNotReadIsLeftOutAndWithoutThePrimaryTheUiHasImGuisBuiltInFont)
{
	Start();
	constexpr SAssetRefConst missing = FRT_ASSET("0f1e2d3c4b5a49788796a5b4c3d2e1f0", "/Engine/Fonts/Missing.ttf");
	test::CLogCapture capture;
	{
		ImFontAtlas* atlas = IM_NEW(ImFontAtlas)();
		ui::CFontSet fonts;
		const SAssetRefConst refs[] = { builtin::RobotoMediumFont, missing, builtin::NotoEmojiFont };
		ImFont* font = fonts.AddTo(*atlas, World->Assets(), refs, 16.0f);
		ASSERT_NE(font, nullptr);
		EXPECT_EQ(font->Sources.Size, 2) << "Roboto and the emoji font; the missing one left out";
		IM_DELETE(atlas);
		fonts.Release();
	}
	{
		ImFontAtlas* atlas = IM_NEW(ImFontAtlas)();
		ui::CFontSet fonts;
		const SAssetRefConst refs[] = { missing, builtin::NotoEmojiFont };
		ImFont* font = fonts.AddTo(*atlas, World->Assets(), refs, 16.0f);
		ASSERT_NE(font, nullptr);
		EXPECT_EQ(font->Sources.Size, 1);
		EXPECT_EQ(fonts.GetMemoryBytes(), 0u) << "ImGui's built-in font: nothing read is kept";
		EXPECT_NE(FStringView(font->Sources[0]->Name), FStringView("Missing.ttf"));
		IM_DELETE(atlas);
		fonts.Release();
	}
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << DescribeLines(capture).CStr();
}
#endif

// An id the catalog does not hold once the scan is complete fails, LOAD001 logged once however often it is asked for:
// the file was added after the scan and no watcher told the registry.
TEST_F(AssetStageTest, ARequestForAnIdAFileAddedAfterTheScanCreatesFailsWithLoad001Once)
{
	Start();
	ASSERT_TRUE(World->Manager().IsInitialScanComplete());
	ASSERT_TRUE(
		WriteProjectFile(Tree->Root, "Data/Late.frt", "$type: Test.Named\nDisplayName: Late\n", FRT_STAGE_LATE_GUID));
	test::CLogCapture capture;
	const HAsset first = World->Assets().LoadNowSlot(LateRef);
	EXPECT_TRUE(assets::detail::HasFailed(first));
	World->Frame();
	const HAsset second = World->Assets().LoadNowSlot(LateRef);
	EXPECT_TRUE(assets::detail::HasFailed(second));
	World->Frame();
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << DescribeLines(capture).CStr();
}

// Decision 52 for LoadNow by text: while the initial scan runs, a mount path waits for its own record and "Alias:Name"
// for the scan (the catalog knows names once it is complete), so neither fails for timing; a name still unknown after the
// scan fails with LOAD001 once, however often it is asked for. Two stages, so each form starts with the scan incomplete.
TEST_F(AssetStageTest, LoadNowByTextWhileTheScanRunsWaitsInsteadOfFailingAndAnUnknownNameLogsLoad001Once)
{
	test::CLogCapture capture;
	SStageWorld::SOptions options;
	options.bWaitForScan = false;
	Start(options);
	ASSERT_FALSE(World->Manager().IsInitialScanComplete()) << "the scan was complete: nothing was tested";
	const HAsset hero = World->Assets().LoadNowSlot(FStringView("/Project/Data/Hero.frt"));
	ASSERT_TRUE(assets::detail::IsReady(hero));
	EXPECT_EQ(DisplayNameOf(hero), "Hero");
	ASSERT_TRUE(World->WaitForScan());
	World->Exit(false);

	Start(options);
	ASSERT_FALSE(World->Manager().IsInitialScanComplete()) << "the scan was complete: nothing was tested";
	const HAsset rifle = World->Assets().LoadNowSlot(FStringView("Weapon:Rifle"));
	ASSERT_TRUE(assets::detail::IsReady(rifle));
	EXPECT_EQ(SStageWorld::Table().GetId64(rifle), GetIdOf(RifleRef));
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u) << DescribeLines(capture).CStr();

	EXPECT_FALSE(World->Assets().LoadNowSlot(FStringView("Weapon:Nothing")).IsValid());
	EXPECT_FALSE(World->Assets().LoadNowSlot(FStringView("Weapon:Nothing")).IsValid());
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "Weapon:Nothing"), 1u)
		<< "names what was asked for: " << DescribeLines(capture).CStr();
}


// The [Assets] keys of decision 38 are read once at StartUp: CpuDataBudgetMB sets the CpuData pool's budget, SyncLoadPolicy
// (in any case) makes a synchronous load outside a loading phase LOAD002's error, and a value of neither form keeps the
// default with a warning.
TEST_F(AssetStageTest, TheAssetsKeysSetTheCpuDataBudgetAndTheSyncLoadPolicy)
{
	World->Config.SetOverride("Assets", "CpuDataBudgetMB", "64");
	World->Config.SetOverride("Assets", "SyncLoadPolicy", "fail");
	World->Config.SetOverride("Assets", "GpuDecompression", "Sometimes");
	test::CLogCapture capture;
	Start();
	EXPECT_EQ(World->Manager().GetStats().CpuDataBudgetBytes, 64ull * 1024u * 1024u);
	EXPECT_EQ(CountLines(capture, "GpuDecompression=Sometimes is neither Auto nor Off"), 1u)
		<< DescribeLines(capture).CStr();
	(void)World->Assets().LoadNowSlot(BlobRef);
	EXPECT_EQ(CountLines(capture, "SyncLoadPolicy=Fail"), 1u) << DescribeLines(capture).CStr();
	{
		SLoadingPhaseScope phase = World->Manager().BeginLoadingPhase("Test");
		(void)World->Assets().LoadNowSlot(HeroRef);
	}
	EXPECT_EQ(CountLines(capture, "LOAD002"), 1u)
		<< "inside a loading phase a synchronous load is no gameplay load: " << DescribeLines(capture).CStr();
}

// M8 decision 35: the GPU pools' [Assets] keys go into SStreamableDesc::Gpu as read (GetDesc, what CRenderer::AttachAssets
// hands the GpuTextures pool), the code defaults without them, and a host with a GPU pool (not Headless) warns once when
// IoStagingMB is below 16, naming the key.
TEST_F(AssetStageTest, TheGpuPoolKeysReachTheStreamableDescAndAnIoStagingBelowSixteenWarnsOnce)
{
	World->Config.SetOverride("Assets", "UploadBudgetMB", "1");
	World->Config.SetOverride("Assets", "DeterministicGpuBudgetMB", "1024");
	World->Config.SetOverride("Assets", "GpuTextureShare", "0.5");
	World->Config.SetOverride("Assets", "IoStagingMB", "8");
	test::CLogCapture capture;
	Start();
	const SGpuResidencyDesc& gpu = World->Manager().GetDesc().Gpu;
	EXPECT_EQ(gpu.UploadBudgetMB, 1u);
	EXPECT_EQ(gpu.DeterministicGpuBudgetMB, 1024u);
	EXPECT_EQ(gpu.GpuTextureShare, 0.5f);
	EXPECT_EQ(gpu.IoStagingMB, 8u);
#if !defined(FRT_HEADLESS)
	EXPECT_EQ(CountLines(capture, "[Assets] IoStagingMB=8 is below 16"), 1u) << DescribeLines(capture).CStr();
#else
	EXPECT_EQ(CountLines(capture, "IoStagingMB=8 is below 16"), 0u)
		<< "a headless host installs no GPU pool: " << DescribeLines(capture).CStr();
#endif
	World->Exit();

	// Without the keys: the code defaults (Core/Config/Engine.ini has no [Assets] section), and no warning.
	World = std::make_unique<SStageWorld>(Tree->Root);
	test::CLogCapture defaults;
	Start();
	const SGpuResidencyDesc& standard = World->Manager().GetDesc().Gpu;
	EXPECT_EQ(standard.UploadBudgetMB, 96u);
	EXPECT_EQ(standard.DeterministicGpuBudgetMB, 2048u);
	EXPECT_EQ(standard.GpuTextureShare, 0.7f);
	EXPECT_EQ(standard.IoStagingMB, 128u);
	EXPECT_EQ(CountLines(defaults, "is below 16"), 0u) << DescribeLines(defaults).CStr();
}

// M9b decision 16's key: [Assets] BlasBuildsPerFrame reaches SStreamableDesc::Gpu (GetDesc, what CRenderer::AttachAssets
// hands the GpuGeometry pool) as read - 16 without the key, a set value as set, and 0 (unlimited, a test and escape value)
// kept as 0 - with no warning. ReadAssetKeys is file-local: what the stage hands the manager is the seam. Seen failing with
// ReadAssetKeys not reading the key (the set values read 16).
TEST_F(AssetStageTest, TheBlasBuildsPerFrameKeyReachesTheStreamableDescWithItsDefaultASetValueAndZero)
{
	for (const auto& [value, expected] : { std::pair<const char*, uint32> { nullptr, 16u }, { "3", 3u }, { "0", 0u } })
	{
		SCOPED_TRACE(value != nullptr ? value : "no key");
		World = std::make_unique<SStageWorld>(Tree->Root);
		if (value != nullptr)
		{
			World->Config.SetOverride("Assets", "BlasBuildsPerFrame", value);
		}
		test::CLogCapture capture;
		Start();
		EXPECT_EQ(World->Manager().GetDesc().Gpu.BlasBuildsPerFrame, expected);
		EXPECT_EQ(CountLines(capture, "BlasBuildsPerFrame"), 0u) << DescribeLines(capture).CStr();
		World->Exit();
	}
}

// IsIdle counts a quiesced registry's scan as done (S1 hand-off): an exit while the initial scan still runs leaves the
// scan incomplete for good, and the front door is idle at once, so the renderer's exit wait does not run into its 10 s.
TEST_F(AssetStageFontTest, AnExitDuringTheInitialScanCountsTheQuiescedRegistryAsIdle)
{
	SStageWorld::SOptions options;
	options.bWaitForScan = false;
	Start(options);
	World->Stage->UnloadGameModuleForExit(World->Module);
	ASSERT_TRUE(World->Stage->GetCatalogRegistry()->IsQuiesced());
	EXPECT_FALSE(World->Stage->GetCatalogRegistry()->IsInitialScanComplete())
		<< "the exit did not cut the scan short: nothing was tested";
	EXPECT_TRUE(World->Assets().IsIdle());
	const double start = NowSeconds();
	EXPECT_TRUE(World->Manager().PumpUntil([&] { return World->Manager().IsIdle(); }, 10.0, EPumpScope::Frame));
	EXPECT_LT(NowSeconds() - start, 1.0);
	World->Stage->ShutDown();
}


// ---------------- The hosts' services (decisions 27, 52; the stable lines) ----------------


namespace
{
// A stable line of Capture: the line as written ("[category] text\n") and the numbers it holds, in order (runs of digits,
// a dot between digits included).
struct SNumberedLine
{
	FString Line;
	std::vector<FString> Numbers;

	[[nodiscard]] uint64 Number (size_t Index) const
	{
		return Index < Numbers.size() ? Numbers[Index].View().TryParse<uint64>().value_or(~0ull) : ~0ull;
	}
};


// The lines of Capture that start with Prefix, with their numbers.
std::vector<SNumberedLine> LinesStartingWith (const test::CLogCapture& Capture, FStringView Prefix)
{
	std::vector<SNumberedLine> lines;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		const FStringView line = entry.Line.View();
		if (!line.StartsWith(Prefix))
		{
			continue;
		}
		SNumberedLine numbered;
		numbered.Line = entry.Line;
		uint32 start = FStringView::NotFound;
		for (uint32 i = 0u; i <= line.Len(); ++i)
		{
			const bool bDigit = i < line.Len() && line[i] >= '0' && line[i] <= '9';
			const bool bInnerDot = i + 1u < line.Len() && line[i] == '.' && start != FStringView::NotFound
				&& line[i + 1u] >= '0' && line[i + 1u] <= '9';
			if (bDigit || bInnerDot)
			{
				start = start == FStringView::NotFound ? i : start;
			}
			else if (start != FStringView::NotFound)
			{
				numbered.Numbers.emplace_back(line.Mid(start, i - start));
				start = FStringView::NotFound;
			}
		}
		lines.push_back(std::move(numbered));
	}
	return lines;
}

// The summary line Verify.py's INITIAL_SCAN_LINE reads, rebuilt from its numbers: equal to the line when its shape is that.
FString InitialScanLineOf (const SNumberedLine& Line)
{
	const std::vector<FString>& n = Line.Numbers;
	return n.size() != 6u
		? FString()
		: FString::Format(
			"[assets] initial scan: {} files, {} records, {} ms; BuildWorld waited {} ms (analyzed {}, "
			"hashed {})\n",
			n[0], n[1], n[2], n[3], n[4], n[5]);
}
}


// Decision 52: the hosts' wait before their first BuildWorld is the manager's PumpUntil, which carries a cold registry's
// scan to completion, saying it waits, then logging the registry's `[assets] initial scan:` line, the one FRT.bat verify
// reads (Verify.py's INITIAL_SCAN_LINE), with the record count the registry reports; once the scan is complete the line
// comes alone; without a project registry nothing is waited for or said.
TEST_F(AssetStageFontTest, TheWaitBeforeBuildWorldCompletesAColdScanAndLogsTheLineVerifyReads)
{
	SStageWorld::SOptions options;
	options.bWaitForScan = false;
	Start(options);
	ASSERT_FALSE(World->Manager().IsInitialScanComplete()) << "the scan was complete: nothing was tested";
	{
		test::CLogCapture capture;
		const double waited = World->Stage->WaitBeforeBuildWorld();
		EXPECT_TRUE(World->Manager().IsInitialScanComplete());
		EXPECT_GT(waited, 0.0);
		EXPECT_EQ(CountLines(capture, "waiting for the initial scan of 2 mount(s)"), 1u)
			<< DescribeLines(capture).CStr();
		std::vector<SNumberedLine> lines = LinesStartingWith(capture, "[assets] initial scan: ");
		std::erase_if(lines, [] (const SNumberedLine& Line) { return Line.Line.Contains("so far"); });   // the progress lines
		ASSERT_EQ(lines.size(), 1u) << DescribeLines(capture).CStr();
		EXPECT_EQ(lines[0].Line, InitialScanLineOf(lines[0]));
		const SInitialScanReport& report = World->Stage->GetCatalogRegistry()->GetInitialScanReport();
		EXPECT_EQ(lines[0].Number(0), report.Files);
		EXPECT_EQ(lines[0].Number(1), report.Records);
		EXPECT_EQ(report.Records, 9u) << "the four fonts and the five project files";
		EXPECT_EQ(lines[0].Number(4), report.Analyzed);
	}
	{
		test::CLogCapture capture;
		(void)World->Stage->WaitBeforeBuildWorld();
		EXPECT_EQ(CountLines(capture, "waiting for"), 0u);
		const std::vector<SNumberedLine> lines = LinesStartingWith(capture, "[assets] initial scan: ");
		ASSERT_EQ(lines.size(), 1u) << DescribeLines(capture).CStr();
		EXPECT_EQ(lines[0].Line, InitialScanLineOf(lines[0]));
	}
	World->Exit(false);
	options.bProject = false;
	options.bWriter = false;
	Start(options);
	test::CLogCapture capture;
	EXPECT_EQ(World->Stage->WaitBeforeBuildWorld(), 0.0);
	EXPECT_EQ(CountLines(capture, "initial scan"), 0u) << DescribeLines(capture).CStr();
}

// The idle line: once the host's first BuildWorld ran (NoteWorldBuilt), the first Pump from the second after it (M8: the
// renderer's first frame, which claims the world's textures, comes after the first) in which the front door is idle logs
// `[assets] idle at frame <f>: loaded <n> (data <d>, raw <r>, material <a>, texture <t>, model <o>, mesh <s>), failed <m>,
// sync loads <k>`, once: n counts every asset published since StartUp once - the fonts read during the cold scan, which
// went to the soft cache since, too - d the data assets and tables, r the raw files, a the materials (none here; the
// material cases count theirs), t the textures (none: no renderer), o and s the models and meshes (M9a, transients'
// slots included; none here); k the loads outside a loading phase. Never before NoteWorldBuilt, never in the first
// Pump after it, never twice.
TEST_F(AssetStageFontTest, TheIdleLineIsLoggedOnceAfterTheWorldIsBuiltAndCountsEveryAssetPublishedSinceStartUpByKind)
{
	SStageWorld::SOptions options;
	options.bWaitForScan = false;
	Start(options);
	ASSERT_FALSE(World->Manager().IsInitialScanComplete()) << "the scan was complete: nothing was tested";
	test::CLogCapture capture;
	{
		SLoadingPhaseScope phase = World->Manager().BeginLoadingPhase("UI start-up");
		for (const SAssetRefConst& font : builtin::UiFonts)
		{
			std::vector<uint8> bytes;
			ASSERT_TRUE(World->Assets().ReadRaw(font, bytes));
		}
	}
	(void)World->Stage->WaitBeforeBuildWorld();
	CLoadSet set("World");
	{
		SLoadingPhaseScope phase = World->Manager().BeginLoadingPhase("BuildWorld");
		set.Preload({ HeroRef, AmmoRef });
	}
	std::vector<uint8> blob;
	ASSERT_TRUE(World->Assets().ReadRaw(BlobRef, blob));   // outside a phase: one gameplay sync load
	ASSERT_TRUE(World->WaitIdle());
	EXPECT_EQ(CountLines(capture, "idle at frame"), 0u) << "not before the world is built";
	World->Stage->NoteWorldBuilt();
	const uint64 armed = World->FrameNumber;
	ASSERT_TRUE(World->FramesUntil([&] { return CountLines(capture, "idle at frame") != 0u; }));
	const uint64 frame = World->FrameNumber;
	EXPECT_EQ(frame, armed + 2u) << "idle all along, so the second Pump after NoteWorldBuilt logs it, not the first";
	for (uint32 i = 0u; i < 4u; ++i)
	{
		World->Frame();
	}
	const std::vector<SNumberedLine> lines = LinesStartingWith(capture, "[assets] idle at frame ");
	ASSERT_EQ(lines.size(), 1u) << DescribeLines(capture).CStr();
	ASSERT_EQ(lines[0].Numbers.size(), 10u) << lines[0].Line.CStr();
	const std::vector<FString>& n = lines[0].Numbers;
	EXPECT_EQ(
		lines[0].Line,
		FString::Format(
			"[assets] idle at frame {}: loaded {} (data {}, raw {}, material {}, texture {}, model {}, mesh {}), "
			"failed {}, sync loads {}\n",
			n[0], n[1], n[2], n[3], n[4], n[5], n[6], n[7], n[8], n[9]));
	EXPECT_EQ(lines[0].Number(0), frame);
	EXPECT_EQ(lines[0].Number(1), 7u) << "Hero, Ammo, Blob and the four fonts";
	EXPECT_EQ(lines[0].Number(2), 2u);
	EXPECT_EQ(lines[0].Number(3), 5u);
	EXPECT_EQ(lines[0].Number(4), 0u) << "no material";
	EXPECT_EQ(lines[0].Number(5), 0u) << "no texture";
	EXPECT_EQ(lines[0].Number(6), 0u) << "no model (M9a: the line counts models and meshes too)";
	EXPECT_EQ(lines[0].Number(7), 0u) << "no mesh";
	EXPECT_EQ(lines[0].Number(8), 0u);
	EXPECT_EQ(lines[0].Number(9), 1u);
}

// The teardown line of the whole run's synchronous loads, `[assets] sync loads: gameplay <k>, phases <n> in <ms> ms (<names>)`,
// which FRT.bat verify requires of every run: once, from ShutDown and never before it (the exit barrier included); k counts
// a load made after the idle line too, which that line cannot; a phase that ran twice counts twice and is named once, in the
// order the phases first ended; one that held no request neither counts nor is named.
TEST_F(AssetStageTest, TheSyncLoadsLineIsLoggedOnceAtShutDownWithTheGameplayLoadsAndThePhasesThatHeldARequest)
{
	Start();
	test::CLogCapture capture;
	CLoadSet set("World");
	{
		SLoadingPhaseScope phase = World->Manager().BeginLoadingPhase("BuildWorld");
		set.Preload({ HeroRef });
		ASSERT_TRUE(phase.End(30.0));
	}
	{
		SLoadingPhaseScope phase = World->Manager().BeginLoadingPhase("EditorCommands");
	}
	for (const SAssetRefConst& ref : { AmmoRef, RifleRef })
	{
		SLoadingPhaseScope phase = World->Manager().BeginLoadingPhase("BeginPlay");
		set.Preload({ ref });
		ASSERT_TRUE(phase.End(30.0));
	}
	World->Stage->NoteWorldBuilt();
	ASSERT_TRUE(World->FramesUntil([&] { return CountLines(capture, "idle at frame") != 0u; }))
		<< DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "failed 0, sync loads 0"), 1u) << DescribeLines(capture).CStr();
	std::vector<uint8> blob;
	ASSERT_TRUE(World->Assets().ReadRaw(BlobRef, blob));   // after the idle line, outside a phase: as a Tick's LoadNow
	set.Clear();
	World->Stage->UnloadGameModuleForExit(World->Module);
	EXPECT_EQ(CountLines(capture, "sync loads: "), 0u) << "the stage may still load: " << DescribeLines(capture).CStr();
	World->Stage->ShutDown();
	World->Stage->ShutDown();
	const std::vector<SNumberedLine> lines = LinesStartingWith(capture, "[assets] sync loads: ");
	ASSERT_EQ(lines.size(), 1u) << DescribeLines(capture).CStr();
	ASSERT_EQ(lines[0].Numbers.size(), 3u) << lines[0].Line.CStr();
	EXPECT_EQ(
		lines[0].Line,
		FString::Format(
			"[assets] sync loads: gameplay 1, phases 3 in {} ms (BuildWorld, BeginPlay)\n", lines[0].Numbers[2]));
	EXPECT_TRUE(lines[0].Numbers[2].Contains(".")) << "milliseconds with a decimal: " << lines[0].Line.CStr();
}

// A run that loaded nothing still says so: a missing line is a stage that did not shut down, never one with nothing to say.
TEST_F(AssetStageTest, AStageThatLoadedNothingLogsTheSyncLoadsLineWithZerosAndNoName)
{
	Start();
	test::CLogCapture capture;
	World->Stage->ShutDown();
	EXPECT_EQ(CountLines(capture, "[assets] sync loads: gameplay 0, phases 0 in 0.0 ms ()\n"), 1u)
		<< DescribeLines(capture).CStr();
}

// ---------------- Resolution (decisions 4, 5) ----------------


namespace
{
struct SResolved
{
	std::optional<SAssetId64> Guid, PathOnly, FormerPath, Primary, Row, Label, Table;

	auto operator<=> (const SResolved&) const = default;
};


SResolved ResolveEveryForm (const CAssetManager& Assets)
{
	SResolved resolved;
	resolved.Guid = Assets.Resolve(HeroRef);
	resolved.PathOnly = Assets.Resolve(FRT_ASSET("/Project/Data/Hero.frt"));
	resolved.FormerPath = Assets.Resolve(FStringView("/Project/Old/Hero.frt"));
	resolved.Primary = Assets.Resolve(FStringView("Weapon:Rifle"));
	resolved.Row = Assets.Resolve(FStringView("DataTable:Ammo#Rifle556"));
	resolved.Label = Assets.Resolve(FStringView("/Project/Data/Ammo.frt#Rifle556"));
	resolved.Table = Assets.Resolve(FStringView("DataTable:Ammo"));
	return resolved;
}
}


// Every form of decision 4 answers in dev; the cooked registry of a loose cook answers each with the same id; a GUID
// constant needs no lookup, and its stale path hint resolves by GUID and logs one line (decision 5).
TEST_F(AssetStageTest, ResolveAnswersTheSameIdsInDevAndInCookedModeForEveryForm)
{
	Start();
	const SResolved dev = ResolveEveryForm(World->Assets());
	ASSERT_EQ(dev.Guid, GetIdOf(HeroRef));
	EXPECT_EQ(dev.PathOnly, dev.Guid);
	EXPECT_EQ(dev.FormerPath, dev.Guid);
	EXPECT_EQ(dev.Primary, GetIdOf(RifleRef));
	EXPECT_EQ(dev.Table, GetIdOf(AmmoRef));
	ASSERT_TRUE(dev.Row.has_value());
	EXPECT_NE(dev.Row, dev.Table);
	EXPECT_EQ(dev.Label, dev.Row);
	EXPECT_FALSE(World->Assets().Resolve(FStringView("Weapon:Nothing")).has_value());
	EXPECT_FALSE(World->Assets().Resolve(FStringView("NoColon")).has_value());
	{
		test::CLogCapture capture;
		constexpr SAssetRefConst stale = FRT_ASSET(FRT_STAGE_HERO_GUID, "/Project/Data/Moved.frt");
		EXPECT_EQ(World->Assets().Resolve(stale), dev.Guid);
		EXPECT_EQ(World->Assets().Resolve(stale), dev.Guid);
		EXPECT_EQ(CountLines(capture, "path hint is stale"), 1u) << DescribeLines(capture).CStr();
		EXPECT_EQ(CountLines(capture, "the asset is Test.Named:Hero"), 1u)
			<< "names the asset: " << DescribeLines(capture).CStr();
	}

	const SCookResult cook = World->Cook();
	ASSERT_TRUE(cook.bSucceeded) << DescribeProblems(cook.Problems).CStr();
	World->Exit(false);
	SStageWorld::SOptions cooked;
	cooked.Mode = EAssetStageMode::Cooked;
	Start(cooked);
	EXPECT_EQ(World->Stage->GetMode(), EAssetStageMode::Cooked);
	EXPECT_EQ(World->Stage->GetBuildService(), nullptr);
	EXPECT_EQ(ResolveEveryForm(World->Assets()), dev);
}


// ---------------- Asset reload of data (decision 37) ----------------

// A rewritten document reloads into the slot that holds it (the old handle sees the new value) with one Reloaded change
// and ContentVersion + 1; a malformed rewrite keeps the old payload and logs LOAD001 once: one that keeps its $type but
// fails to build (a field of the wrong shape, a body that does not parse), which lists no change and leaves ContentVersion
// as it was, and one that breaks the $type; a first load after a failed build takes its last good output.
TEST_F(AssetStageTest, RewritingALoadedDocumentReloadsItInTheSameSlotAndAMalformedRewriteKeepsTheOldPayload)
{
	SStageWorld::SOptions options;
	options.bWatcher = true;
	Start(options);
	CLoadSet held("Test");
	held.Preload({ HeroRef, AmmoRef });
	ASSERT_TRUE(held.WaitUntilComplete(30.0));
	World->Frame();
	const HAsset hero = assets::detail::FindLoaded(GetIdOf(HeroRef));
	ASSERT_TRUE(assets::detail::IsReady(hero));
	EXPECT_EQ(DisplayNameOf(hero), "Hero");
	const uint32 version = assets::detail::GetContentVersion(hero);

	const std::filesystem::path file = ProjectDirOf(Tree->Root) / "Content" / "Data" / "Hero.frt";
	ASSERT_TRUE(WriteText(file, "$type: Test.Named\nDisplayName: Hero Reloaded\n"));
	ASSERT_TRUE(World->Stage->GetCatalogRegistry()->Flush(30.0));
	std::vector<SStreamableChange> reloads;
	ASSERT_TRUE(World->FramesUntil([&]
	{
		for (const SStreamableChange& change : World->Manager().GetChanges())
		{
			if (change.Id == GetIdOf(HeroRef))
			{
				reloads.push_back(change);
			}
		}
		return !reloads.empty();
	}));
	ASSERT_TRUE(World->WaitIdle());
	ASSERT_EQ(reloads.size(), 1u);
	EXPECT_EQ(reloads[0].Change, EAssetChange::Reloaded);
	EXPECT_EQ(reloads[0].Slot, hero) << "the same slot";
	EXPECT_EQ(reloads[0].ContentVersion, version + 1u);
	EXPECT_EQ(assets::detail::GetContentVersion(hero), version + 1u);
	EXPECT_EQ(DisplayNameOf(hero), "Hero Reloaded") << "the handle held since before the reload sees the new value";

	// The $type stays and the body breaks - a field gets a value of the wrong shape, then the body does not parse: the record
	// keeps its type, so the reload starts, and the build fails. The build service keeps the last good output in service
	// (decision 54: Ensure answers Ready, GetFailure says why); for a reload that is a failed one (decision 37), not the old
	// values decoded again and swapped in as a Reloaded change.
	for (const char* const body :
		{ "$type: Test.Named\nDisplayName: [ 1, 2 ]\n", "$type: Test.Named\nDisplayName: {\n" })
	{
		test::CLogCapture capture;
		ASSERT_TRUE(WriteText(file, body));
		ASSERT_TRUE(World->Stage->GetCatalogRegistry()->Flush(30.0));
		std::vector<SStreamableChange> changes;
		const auto collect = [&]
		{
			for (const SStreamableChange& change : World->Manager().GetChanges())
			{
				if (change.Id == GetIdOf(HeroRef))
				{
					changes.push_back(change);
				}
			}
		};
		EXPECT_TRUE(World->FramesUntil([&]
		{
			collect();
			return CountLines(capture, "LOAD001") != 0u || !changes.empty();
		}));
		EXPECT_TRUE(World->FramesUntil([&]
		{
			collect();
			return World->Assets().IsIdle();
		}));
		for (uint32 i = 0u; i < 10u; ++i)
		{
			World->Frame();
			collect();
		}
		FString why;
		EXPECT_TRUE(World->Stage->GetBuildService()->GetFailure(GetIdOf(HeroRef), why))
			<< body << "the scenario: the build failed behind its last good output";
		EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << body << DescribeLines(capture).CStr();
		EXPECT_EQ(CountLines(capture, "its reload failed and the old payload stays"), 1u)
			<< body << DescribeLines(capture).CStr();
		EXPECT_TRUE(changes.empty()) << body << changes.size() << " change(s) listed, the first with ContentVersion "
			<< (changes.empty() ? 0u : changes[0].ContentVersion) << " (" << version
			<< " before the rewrite)";
		EXPECT_TRUE(assets::detail::IsReady(hero));
		EXPECT_EQ(DisplayNameOf(hero), "Hero Reloaded") << "the old payload stays";
		EXPECT_EQ(assets::detail::GetContentVersion(hero), version + 1u);
	}

	// A malformed $type: the record changes type, so the slot cannot take it.
	test::CLogCapture capture;
	ASSERT_TRUE(WriteText(file, "$type: [ Test.Named\nDisplayName: {\n"));
	ASSERT_TRUE(World->Stage->GetCatalogRegistry()->Flush(30.0));
	EXPECT_TRUE(World->FramesUntil([&] { return CountLines(capture, "LOAD001") != 0u; }));
	for (uint32 i = 0u; i < 10u; ++i)
	{
		World->Frame();
	}
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << DescribeLines(capture).CStr();
	EXPECT_TRUE(assets::detail::IsReady(hero));
	EXPECT_EQ(DisplayNameOf(hero), "Hero Reloaded") << "the old payload stays";
	EXPECT_EQ(assets::detail::GetContentVersion(hero), version + 1u);

	// A first load still takes the last good output decision 54 keeps in service: the body breaks again (Test.Named once
	// more, so the held slot's reload starts and fails as above); released, the stale slot is freed, and a new load
	// publishes the last good values with no LOAD001 of its own.
	{
		test::CLogCapture again;
		ASSERT_TRUE(WriteText(file, "$type: Test.Named\nDisplayName: [ 1, 2 ]\n"));
		ASSERT_TRUE(World->Stage->GetCatalogRegistry()->Flush(30.0));
		EXPECT_TRUE(World->FramesUntil([&] { return CountLines(again, "its reload failed") != 0u; }))
			<< DescribeLines(again).CStr();
		held.Clear();
		ASSERT_TRUE(World->FramesUntil([&] { return !SStageWorld::Table().IsLive(hero); }))
			<< "released, the stale slot is freed";
		FString why;
		ASSERT_TRUE(World->Stage->GetBuildService()->GetFailure(GetIdOf(HeroRef), why))
			<< "the build still fails behind its last good output";
		CLoadSet fresh("Fresh");
		fresh.Preload({ HeroRef });
		ASSERT_TRUE(fresh.WaitUntilComplete(30.0));
		const HAsset loaded = assets::detail::FindLoaded(GetIdOf(HeroRef));
		ASSERT_TRUE(assets::detail::IsReady(loaded));
		EXPECT_EQ(DisplayNameOf(loaded), "Hero Reloaded") << "the last good output";
		EXPECT_EQ(CountLines(again, "LOAD001"), 1u) << "only the reload's: " << DescribeLines(again).CStr();
	}
}

// Only a change of a resident asset's source or build key re-requests it (decision 37). A file no importer claims saved
// under a mount (the registry commits its file row alone) leaves every held asset's ContentVersion as it was, with no
// Reloaded change, and the soft-cached asset Cached; after a malformed rewrite of a held document (LOAD001 once, the old
// payload kept), another such save logs no second LOAD001.
TEST_F(AssetStageTest, AnUnrelatedFileSavedUnderAMountReloadsNothingFreesNoCachedAssetAndRepeatsNoLoad001)
{
	SStageWorld::SOptions options;
	options.bWatcher = true;
	Start(options);
	CLoadSet held("Test");
	held.Preload({ HeroRef, AmmoRef });
	ASSERT_TRUE(held.WaitUntilComplete(30.0));
	(void)World->Assets().LoadNowSlot(BlobRef);   // loaded once and released: Cached
	World->Frame();
	const HAsset hero = assets::detail::FindLoaded(GetIdOf(HeroRef));
	const HAsset ammo = assets::detail::FindLoaded(GetIdOf(AmmoRef));
	const HAsset blob = assets::detail::FindLoaded(GetIdOf(BlobRef));
	ASSERT_TRUE(assets::detail::IsReady(hero));
	ASSERT_TRUE(assets::detail::IsReady(ammo));
	ASSERT_EQ(assets::detail::GetState(blob), EAssetState::Cached);
	const uint32 heroVersion = assets::detail::GetContentVersion(hero);
	const uint32 ammoVersion = assets::detail::GetContentVersion(ammo);

	CAssetRegistry& registry = *World->Stage->GetCatalogRegistry();
	std::vector<SStreamableChange> changes;
	const auto describe = [&]
	{
		FString text;
		for (const SStreamableChange& change : changes)
		{
			text.AppendFormat(
				"\n  {:016x} change {} version {}", change.Id.Value, static_cast<int>(change.Change),
				change.ContentVersion);
		}
		return text;
	};
	// Saves Content/Data/ReadMe.txt and runs frames until the registry committed it and the stage is idle again.
	const auto saveReadMe = [&] (FStringView Text)
	{
		const uint64 revision = registry.GetRevision();
		return WriteText(ProjectDirOf(Tree->Root) / "Content" / "Data" / "ReadMe.txt", Text) && registry.Flush(30.0)
			&& World->FramesUntil([&]
		{
			for (const SStreamableChange& change : World->Manager().GetChanges())
			{
				changes.push_back(change);
			}
			return registry.GetRevision() != revision && World->Assets().IsIdle();
		});
	};

	ASSERT_TRUE(saveReadMe("read me"));
	for (uint32 i = 0u; i < 3u; ++i)
	{
		World->Frame();
		const std::span<const SStreamableChange> frame = World->Manager().GetChanges();
		changes.insert(changes.end(), frame.begin(), frame.end());
	}
	ASSERT_TRUE(registry.Live().FindFileExact("/Project/Data/ReadMe.txt").has_value())
		<< "the save reached the registry";
	EXPECT_TRUE(changes.empty()) << describe().CStr();
	EXPECT_EQ(assets::detail::GetContentVersion(hero), heroVersion);
	EXPECT_EQ(assets::detail::GetContentVersion(ammo), ammoVersion);
	EXPECT_EQ(assets::detail::GetState(blob), EAssetState::Cached)
		<< "nothing about it changed: it stays in the soft cache";

	test::CLogCapture capture;
	ASSERT_TRUE(
		WriteText(ProjectDirOf(Tree->Root) / "Content" / "Data" / "Hero.frt", "$type: [ Test.Named\nDisplayName: {\n"));
	ASSERT_TRUE(registry.Flush(30.0));
	ASSERT_TRUE(World->FramesUntil([&] { return CountLines(capture, "LOAD001") != 0u; }));
	ASSERT_TRUE(saveReadMe("read me again"));
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << DescribeLines(capture).CStr();
	EXPECT_EQ(DisplayNameOf(hero), "Hero") << "the old payload stays";
}


// ---------------- Invariant 10: dev and cooked publish alike ----------------


namespace
{
struct SPublished
{
	std::vector<FString> Changes;   // "<frame>:<id>:<change>:<version>", HAsset excluded (cooked slots are record indices)
	FString Values;
};


SPublished LoadAndRecord (SStageWorld& World)
{
	SPublished published;
	World.Stage->SetDeterministic(true, 0u);
	World.FrameNumber = 0u;
	const SAssetRefConst refs[] = { HeroRef, RifleRef, AmmoRef, PistolRef };
	std::vector<CStreamableHandle> handles;
	for (uint32 frame = 0u; frame < 8u; ++frame)
	{
		if (frame < std::size(refs))
		{
			const SAssetId64 id = GetIdOf(refs[frame]);
			handles.push_back(World.Manager().Request(std::span<const SAssetId64>(&id, 1u)));
		}
		World.Frame();
		for (const SStreamableChange& change : World.Manager().GetChanges())
		{
			published.Changes.push_back(FString::Format(
				"{}:{:016x}:{}:{}", World.FrameNumber, change.Id.Value, static_cast<int>(change.Change),
				change.ContentVersion));
		}
	}
	const HAsset hero = handles[0].GetSlot();
	const HAsset rifle = handles[1].GetSlot();
	const HAsset ammo = handles[2].GetSlot();
	const auto* table = static_cast<const CDataTable*>(assets::detail::GetPayload(ammo));
	const void* row = table != nullptr ? table->FindByKey("Rifle556") : nullptr;
	const int32* rowDamage = row != nullptr ? FieldOf<int32>(row, table->GetRowTypeId(), "Damage") : nullptr;
	const FString* caliber = row != nullptr ? FieldOf<FString>(row, table->GetRowTypeId(), "Caliber") : nullptr;
	published.Values = FString::Format(
		"hero={} rifle.damage={} ammo.rows={} rifle556.damage={} rifle556.caliber={}", DisplayNameOf(hero),
		DamageOf(rifle).value_or(-1), table != nullptr ? table->GetCount() : 0u, rowDamage != nullptr ? *rowDamage : -1,
		caliber != nullptr ? *caliber : FString("<none>"));
	handles.clear();
	World.Frame();
	return published;
}
}


TEST_F(AssetStageTest, TheSameDataPublishesTheSameChangesAndPayloadsInDevAndInCookedMode)
{
	Start();
	const SCookResult cook = World->Cook();
	ASSERT_TRUE(cook.bSucceeded) << DescribeProblems(cook.Problems).CStr();
	const SPublished dev = LoadAndRecord(*World);
	World->Exit(false);
	SStageWorld::SOptions cooked;
	cooked.Mode = EAssetStageMode::Cooked;
	Start(cooked);
	const SPublished loose = LoadAndRecord(*World);
	EXPECT_EQ(dev.Values, "hero=Hero rifle.damage=10 ammo.rows=2 rifle556.damage=9 rifle556.caliber=5.56");
	EXPECT_EQ(loose.Values, dev.Values);
	EXPECT_EQ(dev.Changes.size(), 4u);
	EXPECT_EQ(loose.Changes, dev.Changes);
}


// ---------------- V22's unit half: sessions leave every slot as they found it ----------------

// Two Play-like sessions over a set holding an asset nothing else holds: after each End the asset is Cached with no public
// ref, and every slot's counts and state equal the snapshot taken before the sessions. A session that leaks one TAssetPtr
// changes the snapshot - the check must be able to fail, so the test asserts that it does.
TEST_F(AssetStageTest, TwoPlaySessionsLeaveEverySlotAsTheyFoundItAndALeakedPointerFailsTheComparison)
{
	Start();
	// Loaded once and released: Cached, held by nothing.
	(void)World->Assets().LoadNowSlot(BlobRef);
	World->Frame();
	const HAsset blob = assets::detail::FindLoaded(GetIdOf(BlobRef));
	ASSERT_EQ(assets::detail::GetState(blob), EAssetState::Cached);
	const std::vector<SSlotSnapshot> before = SnapshotSlots();

	const auto session = [&] (bool bLeak) -> TAssetPtr<STestRawTarget>
	{
		CLoadSet play("Play");
		play.Preload({ BlobRef });
		EXPECT_TRUE(play.WaitUntilComplete(30.0));
		World->Frame();
		EXPECT_EQ(assets::detail::GetState(blob), EAssetState::Ready);
		TAssetPtr<STestRawTarget> leaked;
		if (bLeak)
		{
			leaked = TAssetPtr<STestRawTarget>::FromSlot(blob);
			EXPECT_TRUE(leaked.IsValid());
		}
		play.Clear();
		World->Frame();
		return leaked;
	};
	for (uint32 i = 0u; i < 2u; ++i)
	{
		(void)session(false);
		EXPECT_EQ(assets::detail::GetState(blob), EAssetState::Cached) << "session " << i;
		EXPECT_EQ(SStageWorld::Table().GetCount(blob, ESlotCount::Public), 0u) << "session " << i;
		EXPECT_EQ(SnapshotSlots(), before) << "session " << i;
	}
	TAssetPtr<STestRawTarget> leaked = session(true);
	EXPECT_NE(SnapshotSlots(), before) << "a leaked pointer must fail the comparison";
	EXPECT_EQ(assets::detail::GetState(blob), EAssetState::Ready);
	leaked.Reset();
	World->Frame();
	EXPECT_EQ(SnapshotSlots(), before);
}


// ---------------- Lifetimes (decision 50) ----------------

// A static of the game module holds a TAssetPtr to a Core asset (frt.Raw): the exit's leak report names it with its first
// requester; the module's unload (DLL_PROCESS_DETACH) releases it - the slot's count drops, its payload is still the
// loaded one (a Core type's, which the barrier leaves alone) - and nothing asserts.
TEST_F(AssetStageTest, AGameStaticHoldingACoreAssetIsNamedByTheExitLeakReportAndReleasedSafelyAtUnload)
{
	Start();
	const HAsset blob = World->Assets().LoadNowSlot(BlobRef);
	ASSERT_TRUE(assets::detail::IsReady(blob));
	const auto hold = reinterpret_cast<HoldRawFunction>(World->Module.FindSymbol(HoldRawName));
	ASSERT_NE(hold, nullptr);
	ASSERT_TRUE(hold(&blob));
	World->Frame();
	ASSERT_EQ(SStageWorld::Table().GetCount(blob, ESlotCount::Public), 1u);
	const void* payload = assets::detail::GetPayload(blob);

	test::CLogCapture capture;
	World->Stage->UnloadGameModuleForExit(World->Module);
	EXPECT_FALSE(World->Module.IsLoaded());
	EXPECT_EQ(CountLines(capture, "leaked 1 public ref(s) of /Project/Raw/Blob.bin"), 1u)
		<< DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "AssetStageTest.cpp"), 1u)
		<< "the first requester: " << DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "exit: released 0 game payloads, 1 leaked"), 1u) << DescribeLines(capture).CStr();
	EXPECT_EQ(SStageWorld::Table().GetCount(blob, ESlotCount::Public), 0u) << "released at DLL_PROCESS_DETACH";
	EXPECT_TRUE(assets::detail::IsReady(blob));
	EXPECT_EQ(assets::detail::GetPayload(blob), payload);
	World->Stage->ShutDown();
}

// M7 decision 6: the exit barrier clears the engine-owned Global set beside the Module set before its leak report, as
// ShutDown does, so what the engine holds for its life is no leak: a slot the
// Global set alone holds reports 0 leaked, and the set is empty afterwards. (Before decision 6 the barrier reported it.)
TEST_F(AssetStageTest, TheExitBarrierClearsTheGlobalSetSoASlotOnlyItHoldsIsNoLeak)
{
	Start();
	HAsset slot;
	{
		// A bounded wait (M7 decision 40): a regression fails here instead of hanging the suite.
		const TAssetPtr<STestRawTarget> blob = TAssetPtr<STestRawTarget>::FromSlot(
			test::LoadNowWithin(World->Assets().GetStreamableManager(), GetIdOf(BlobRef), 10.0));
		ASSERT_TRUE(blob.IsValid());
		slot = blob.GetSlot();
		World->Stage->GetGlobalAssets().Add(blob);
	}
	World->Frame();
	ASSERT_EQ(SStageWorld::Table().GetCount(slot, ESlotCount::Public), 1u) << "the Global set's ref alone";
	ASSERT_FALSE(World->Stage->GetGlobalAssets().IsEmpty());

	test::CLogCapture capture;
	World->Stage->UnloadGameModuleForExit(World->Module);
	EXPECT_EQ(CountLines(capture, "exit: released 0 game payloads, 0 leaked"), 1u) << DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "public ref(s) of /Project/Raw/Blob.bin"), 0u) << DescribeLines(capture).CStr();
	EXPECT_TRUE(World->Stage->GetGlobalAssets().IsEmpty());
	EXPECT_EQ(SStageWorld::Table().GetCount(slot, ESlotCount::Public), 0u);
	World->Stage->ShutDown();
}

// M9a decision 44's geometry line: the exit prints it once, in every configuration, with the installed GpuGeometry pool's
// figures (zeros with none installed, a headless host's case) and the process's Assimp imports; ShutDown after the exit
// does not print it again. M9b decision 34's fields - the LRU's releases, the kept MiB, the deferred BLAS builds - come from
// the same stats. Seen to fail with the line reading no pool's figures, and with lru, kept and deferred printed as zeros.
TEST_F(AssetStageTest, TheExitPrintsTheGeometryLineOnceWithTheInstalledPoolsFiguresAndTheImports)
{
	class CFiguresPool final : public assets::IGeometryPool
	{
	public:
		virtual FStringLiteral GetName () const override { return "GpuGeometry"; }
		virtual uint64 GetBudgetBytes () const override { return ~0ull; }
		virtual uint64 GetResidentBytes () const override { return 0u; }
		virtual void TickCpu (const assets::SResidencyContext&) override {}
		virtual uint64 Trim (uint64, assets::ETrimReason) override { return 0u; }
		virtual bool IsIdle () const override { return true; }
		virtual void Admit (HAsset, assets::SIssueOrder, const assets::SGeometryStreams&) override {}
		virtual void Remove (HAsset) override {}
		virtual void CancelReplacement (HAsset) override {}
		virtual assets::SGeometryPoolSlotState GetSlotState (HAsset) const override { return {}; }
		virtual assets::SGeometryPoolStats GetStats () const override
		{
			assets::SGeometryPoolStats stats;
			stats.Used = 10u;
			stats.UsedCooked = 3u;
			stats.UsedTransient = 7u;
			stats.Published = 17u;
			stats.Released = 2u;
			stats.LruReleases = 1u;
			stats.KeptBytes = 2u * 1024u * 1024u;
			stats.UploadedBytes = 3u * 1024u * 1024u;
			stats.BlasBuilt = 10u;
			stats.BlasBuiltCooked = 3u;
			stats.BlasDeferred = 4u;
			stats.Compacted = 10u;
			stats.Heaps = 1u;
			stats.PlacedBytes = 4u * 1024u * 1024u;
			return stats;
		}
	};

	Start();
	CFiguresPool pool;
	{
		assets::CScopedGeometryPool installed(pool);
		test::CLogCapture capture;
		World->Stage->UnloadGameModuleForExit(World->Module);
		const FString line = FString::Format(
			"geometry: used 10 (cooked 3, transient 7), published 17, replaced 0, released 2 (lru 1), kept 2.0 MiB, "
			"uploaded 3.0 MiB, wait 0.0 ms total, 0.0 ms max, blas built 10 (cooked 3, deferred 4), compacted 10, blas 0.0 MiB, imports {}, heaps 1 "
			"(4.0 MiB placed)",
			assets::GetModelImportsCount());
		EXPECT_EQ(CountLines(capture, line.View()), 1u) << DescribeLines(capture).CStr();
	}
	test::CLogCapture again;
	World->Stage->ShutDown();
	EXPECT_EQ(CountLines(again, "geometry: used"), 0u) << "once per stage: " << DescribeLines(again).CStr();
}

// With no pool installed (a headless host, a run before the renderer installs one) the line still comes, all zeros but the
// process's imports, from ShutDown when no exit printed it.
TEST_F(AssetStageTest, AStageWithNoGeometryPoolPrintsTheGeometryLineAtShutDownWithZerosAndTheImports)
{
	Start();
	ASSERT_EQ(assets::GetInstalledGeometryPool(), nullptr);
	test::CLogCapture capture;
	World->Stage->ShutDown();
	const FString line = FString::Format(
		"geometry: used 0 (cooked 0, transient 0), published 0, replaced 0, released 0 (lru 0), kept 0.0 MiB, "
		"uploaded 0.0 MiB, wait 0.0 ms total, 0.0 ms max, blas built 0 (cooked 0, deferred 0), compacted 0, blas 0.0 MiB, imports {}, heaps 0 "
		"(0.0 MiB placed)",
		assets::GetModelImportsCount());
	EXPECT_EQ(CountLines(capture, line.View()), 1u) << DescribeLines(capture).CStr();
}

// The same slot held by the Global set and by a host's TAssetPtr: the barrier clears the set and reports the host's ref,
// once, naming the asset.
TEST_F(AssetStageTest, ASlotTheGlobalSetAndAHostsPointerBothHoldIsReportedOnceAtTheExitBarrier)
{
	Start();
	TAssetPtr<STestRawTarget> blob = TAssetPtr<STestRawTarget>::FromSlot(
		test::LoadNowWithin(World->Assets().GetStreamableManager(), GetIdOf(BlobRef), 10.0));   // bounded (M7 decision 40)
	ASSERT_TRUE(blob.IsValid());
	World->Stage->GetGlobalAssets().Add(blob);
	World->Frame();
	ASSERT_EQ(SStageWorld::Table().GetCount(blob.GetSlot(), ESlotCount::Public), 2u);

	test::CLogCapture capture;
	World->Stage->UnloadGameModuleForExit(World->Module);
	EXPECT_EQ(CountLines(capture, "leaked 1 public ref(s) of /Project/Raw/Blob.bin"), 1u)
		<< DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "exit: released 0 game payloads, 1 leaked"), 1u) << DescribeLines(capture).CStr();
	EXPECT_TRUE(World->Stage->GetGlobalAssets().IsEmpty());
	EXPECT_EQ(SStageWorld::Table().GetCount(blob.GetSlot(), ESlotCount::Public), 1u) << "the host's ref";
	blob.Reset();
	World->Stage->ShutDown();
}

// After ShutDown every exported slot function is a no-op: a pointer the stage outlived does nothing when it goes.
TEST_F(AssetStageTest, APointerReleasedAfterShutDownIsANoOp)
{
	Start();
	TAssetPtr<STestRawTarget> blob = TAssetPtr<STestRawTarget>::FromSlot(World->Assets().LoadNowSlot(BlobRef));
	ASSERT_TRUE(blob.IsValid());
	ASSERT_NE(assets::detail::GetPayload(blob.GetSlot()), nullptr);
	test::CLogCapture capture;
	World->Exit();
	EXPECT_EQ(CountLines(capture, "leaked 1 public ref(s) of /Project/Raw/Blob.bin"), 1u)
		<< DescribeLines(capture).CStr();
	EXPECT_EQ(assets::detail::GetPayload(blob.GetSlot()), nullptr);
	EXPECT_FALSE(assets::detail::IsReady(blob.GetSlot()));
	blob.Reset();
	EXPECT_FALSE(blob.IsValid());
}

// The Release path in a Development process: a cooked stage over a loose cook shuts down with Cached game data, which its
// ShutDown unloads (Test.Named's destructor runs, the module still mapped), and prints the exit line itself.
TEST_F(AssetStageTest, ACookedStageShutsDownWithCachedDataAndUnloadsEverySlot)
{
	Start();
	const SCookResult cook = World->Cook();
	ASSERT_TRUE(cook.bSucceeded) << DescribeProblems(cook.Problems).CStr();
	World->Exit(false);
	SStageWorld::SOptions cooked;
	cooked.Mode = EAssetStageMode::Cooked;
	Start(cooked);
	ASSERT_EQ(World->Stage->GetCookedRegistry()->GetRecordCount(), SStageWorld::Table().GetHighWater());
	for (const SAssetRefConst& ref : { HeroRef, RifleRef, AmmoRef, BlobRef })
	{
		const HAsset slot = World->Assets().LoadNowSlot(ref);
		ASSERT_TRUE(assets::detail::IsReady(slot));
		EXPECT_EQ(slot.Index, *World->Stage->GetCookedRegistry()->FindRecord(GetIdOf(ref)))
			<< "a cooked slot is its record (§8.2)";
	}
	World->Frame();
	EXPECT_EQ(World->Manager().GetStats().SlotsPerState[static_cast<uint32>(EAssetState::Cached)], 4u);
	const auto counters =
		reinterpret_cast<GetPayloadCountersFunction>(World->Module.FindSymbol(GetPayloadCountersName));
	ASSERT_NE(counters, nullptr);
	const int destroyed = counters()->Destroyed.load();
	test::CLogCapture capture;
	World->Stage->ShutDown();
	EXPECT_EQ(counters()->Destroyed.load(), destroyed + 1) << "Hero's payload, by its type's code";
	EXPECT_EQ(CountLines(capture, "exit: released 3 game payloads, 0 leaked"), 1u) << DescribeLines(capture).CStr();
	World->Stage.reset();
}

// A cooked stage in a process whose module reloads (a Development test; Release runs no barrier): the slots MountCooked
// made for game types that never loaded show their types' Loading placeholders, which the barrier destroys - a default
// instance, an empty table of the module's rows - so its ReleaseImage points them at the Unbound sentinel too, and an
// engine type's slot keeps its placeholder. After the reload such a slot loads like any other.
TEST_F(AssetStageTest, ACookedStageBarrierUnbindsTheNeverLoadedSlotsOfTheImageAndTheyLoadAfterTheReload)
{
	Start();
	const SCookResult cook = World->Cook();
	ASSERT_TRUE(cook.bSucceeded) << DescribeProblems(cook.Problems).CStr();
	World->Exit(false);
	SStageWorld::SOptions cooked;
	cooked.Mode = EAssetStageMode::Cooked;
	Start(cooked);
	const CSlotTable& table = SStageWorld::Table();
	const auto slotOf = [&] (const SAssetRefConst& Ref)
	{
		const std::optional<uint32> record = World->Stage->GetCookedRegistry()->FindRecord(GetIdOf(Ref));
		return record.has_value() ? table.GetHandle(*record) : HAsset {};
	};
	const HAsset pistol = slotOf(PistolRef);
	const HAsset ammo = slotOf(AmmoRef);
	const HAsset blob = slotOf(BlobRef);
	for (const HAsset slot : { pistol, ammo, blob })
	{
		ASSERT_TRUE(table.IsLive(slot));
		ASSERT_EQ(table.GetState(slot), EAssetState::Registered);
		ASSERT_NE(table.GetPayload(slot), nullptr);
		ASSERT_NE(table.GetPayload(slot), CSlotTable::GetUnboundSentinel());
	}
	const void* const blobPlaceholder = table.GetPayload(blob);
	ASSERT_TRUE(World->Reload("base").IsEmpty());
	EXPECT_EQ(table.GetPayload(pistol), CSlotTable::GetUnboundSentinel())
		<< "TestGame.Weapon's default instance went with the image";
	EXPECT_EQ(table.GetPayload(ammo), CSlotTable::GetUnboundSentinel())
		<< "the empty TestGame.AmmoRow table went at the barrier";
	EXPECT_EQ(table.GetPayload(blob), blobPlaceholder) << "frt.Raw's placeholder is the engine's";
	EXPECT_EQ(table.GetState(pistol), EAssetState::Registered) << "nothing held it: only its payload changed";
	const HAsset loaded = World->Assets().LoadNowSlot(PistolRef);
	EXPECT_EQ(loaded, pistol);
	ASSERT_TRUE(assets::detail::IsReady(loaded));
	EXPECT_EQ(DamageOf(loaded), 10);
}


// ---------------- Child processes ----------------


namespace
{
// The children run before GoogleTest and without the engine's memory pool: one of their own, as a host has.
struct SChildPool
{
	SChildPool () { Pool.MakeThisPrimaryInstance(); }
	memory::CMemoryPool Pool { 256ull * 1024u * 1024u };
};


std::atomic<bool> GChildGateSeen = false;

/**
 * "Core-Test --frt-test-child=asset-stage-second-start <root>": V20's second start over the project the parent's stage
 * exited from - the module, then a stage that loads the exit snapshot - printing what its initial scan analyzed and hashed.
 */
int RunSecondStart (std::span<const FString> Arguments)
{
	if (Arguments.empty())
	{
		return 2;
	}
	SChildPool memory;
	SStageWorld world(Arguments[0].ToPath(), 2u);
	SStageWorld::SOptions options;
	options.bWriter = false;
	options.bLoadSnapshots = true;
	if (const FString error = world.Start(options); !error.IsEmpty())
	{
		std::printf("start failed: %s\n", error.CStr());
		return 3;
	}
	const SInitialScanReport& report = world.Stage->GetCatalogRegistry()->GetInitialScanReport();
	const SAssetRegistryCounters& counters = world.Stage->GetCatalogRegistry()->GetCounters();
	std::printf(
		"snapshots=%zu analyzed=%llu hashed=%llu total-analyzed=%llu records=%u\n",
		world.Stage->GetCatalogRegistry()->GetSnapshotReports().size(),
		static_cast<unsigned long long>(report.Analyzed), static_cast<unsigned long long>(report.Hashed),
		static_cast<unsigned long long>(counters.Analyzed), report.Records);
	std::fflush(stdout);
	world.Exit();
	return 0;
}

const bool bSecondStartRegistered = test::RegisterChildMode("asset-stage-second-start", &RunSecondStart);

/**
 * "Core-Test --frt-test-child=asset-stage-blocked-decode <root>": V19's reload with a decode blocked inside the module. The
 * table Ammo's decode constructs its TestGame.AmmoRow rows on a worker; the first construction waits at a gate (the
 * module's code, FrtTestGame_ArmRowGate). With it entered, the module reloads: the barrier's drain waits for the decode,
 * a watchdog releases the gate once the barrier's Gate phase ran (at the latest after 10 s), and the facts are printed:
 * the gate was entered before the reload, the decode returned before the old image unmapped, the table type's heap
 * blocks were all freed by the barrier's end (before the resume), and the re-issued decode ran the new image's row code.
 */
int RunBlockedDecode (std::span<const FString> Arguments)
{
	if (Arguments.empty())
	{
		return 2;
	}
	SChildPool memory;
	SStageWorld world(Arguments[0].ToPath(), 2u);
	if (const FString error = world.Start({}); !error.IsEmpty())
	{
		std::printf("start failed: %s\n", error.CStr());
		return 3;
	}
	SModuleGate gate;
	struct SReleaseOnExit
	{
		SModuleGate& Gate;
		~SReleaseOnExit () { Gate.Release = true; }
	} const releaseOnExit { gate };
	const auto arm = reinterpret_cast<ArmRowGateFunction>(world.Module.FindSymbol(ArmRowGateName));
	if (arm == nullptr)
	{
		return 4;
	}
	arm(&gate, platform::GetCurrentThreadId());
	CLoadSet set("World");
	set.Preload({ AmmoRef });
	if (!world.FramesUntil([&] { return gate.Entered.load(); }, 10.0))
	{
		std::printf("the decode never entered the module\n");
		return 5;
	}
	const bool bEnteredBeforeReload = gate.Entered.load();

	// The watchdog, and what the barrier's phases see.
	std::thread watchdog([&gate]
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (!GChildGateSeen.load() && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		gate.Release = true;
	});
	int returnedBeforeUnmap = -1;
	uint64 tableBlocksAtEnd = ~0ull;
	CPhaseListener phases;
	phases.OnPhase = [&] (platform::EModuleReleasePhase Phase, const platform::SModuleImage&)
	{
		if (Phase == platform::EModuleReleasePhase::Gate)
		{
			GChildGateSeen = true;
		}
		else if (Phase == platform::EModuleReleasePhase::ReleaseModule)
		{
			returnedBeforeUnmap = gate.Returned.load();
		}
		else if (Phase == platform::EModuleReleasePhase::AfterUnload)
		{
			tableBlocksAtEnd =
				CAssetHeap::Get().GetAssetTypeCounters(static_cast<uint16>(EAssetTypeIndex::DataTable)).Blocks;
		}
	};
	const FString reload = world.Reload("base");
	watchdog.join();
	if (!reload.IsEmpty())
	{
		std::printf("reload failed: %s\n", reload.CStr());
		return 6;
	}
	const auto rows = reinterpret_cast<GetRowConstructionsFunction>(world.Module.FindSymbol(GetRowConstructionsName));
	const uint32 rowsAtLoad = rows != nullptr ? rows() : 0u;
	const bool bComplete = set.WaitUntilComplete(10.0);
	world.Frame();
	const HAsset ammo = assets::detail::FindLoaded(GetIdOf(AmmoRef));
	const auto* table = static_cast<const CDataTable*>(assets::detail::GetPayload(ammo));
	std::printf(
		"entered-before-reload=%d returned-before-unmap=%d table-blocks-after-barrier=%llu new-image-rows=%u complete=%d rows=%u\n",
		bEnteredBeforeReload ? 1 : 0, returnedBeforeUnmap, static_cast<unsigned long long>(tableBlocksAtEnd),
		rows != nullptr ? rows() - rowsAtLoad : 0u, bComplete ? 1 : 0,
		assets::detail::IsReady(ammo) && table != nullptr ? table->GetCount() : 0u);
	std::fflush(stdout);
	set.Clear();
	world.Exit();
	return 0;
}

const bool bBlockedDecodeRegistered = test::RegisterChildMode("asset-stage-blocked-decode", &RunBlockedDecode);

/**
 * "Core-Test --frt-test-child=asset-stage-renamed <root>": base -> renamed (TestGame.Weapon registered as TestGame.Blaster
 * with FormerTypeNames("TestGame.Weapon")) with Rifle held: the slot is kept - the same handle, loaded again, its
 * Damage readable through the renamed type.
 */
int RunRenamed (std::span<const FString> Arguments)
{
	if (Arguments.empty())
	{
		return 2;
	}
	SChildPool memory;
	SStageWorld world(Arguments[0].ToPath(), 2u);
	if (const FString error = world.Start({}); !error.IsEmpty())
	{
		std::printf("start failed: %s\n", error.CStr());
		return 3;
	}
	CLoadSet set("World");
	set.Preload({ RifleRef });
	if (!set.WaitUntilComplete(10.0))
	{
		return 4;
	}
	world.Frame();
	const HAsset before = assets::detail::FindLoaded(GetIdOf(RifleRef));
	const uint32 version = assets::detail::GetContentVersion(before);
	if (const FString reload = world.Reload("renamed"); !reload.IsEmpty())
	{
		std::printf("reload failed: %s\n", reload.CStr());
		return 5;
	}
	const bool bIdle = world.WaitIdle(20.0);
	const HAsset after = assets::detail::FindLoaded(GetIdOf(RifleRef));
	const reflect::STypeInfo* type = reflect::CTypeRegistry::Get().Get(SStageWorld::Table().GetType(after));
	std::printf(
		"idle=%d same-slot=%d ready=%d reloaded=%d damage=%d type=%s\n", bIdle ? 1 : 0, after == before ? 1 : 0,
		assets::detail::IsReady(after) ? 1 : 0, assets::detail::GetContentVersion(after) > version ? 1 : 0,
		DamageOf(after).value_or(-1), type != nullptr ? FString(type->Name).CStr() : "?");
	std::fflush(stdout);
	set.Clear();
	world.Exit();
	return 0;
}

const bool bRenamedRegistered = test::RegisterChildMode("asset-stage-renamed", &RunRenamed);

/**
 * "Core-Test --frt-test-child=asset-stage-shutdown-mid-decode <root>": decision 50's ShutDown with no barrier before it
 * (Release's only exit, or a host whose module is still loaded) while Ammo, a table of the module's rows, has a
 * worker-built output nobody finalized: its decode, held at the row gate, is released and finishes on its worker, its
 * completion never pumped. ShutDown's drain moves the pool's epoch and buries that completion; prints whether the table
 * type's heap blocks were all freed by then (its rows destroyed through the table's type, the module still mapped).
 */
int RunShutDownMidDecode (std::span<const FString> Arguments)
{
	if (Arguments.empty())
	{
		return 2;
	}
	SChildPool memory;
	SStageWorld world(Arguments[0].ToPath(), 2u);
	if (const FString error = world.Start({}); !error.IsEmpty())
	{
		std::printf("start failed: %s\n", error.CStr());
		return 3;
	}
	SModuleGate gate;
	struct SReleaseOnExit
	{
		SModuleGate& Gate;
		~SReleaseOnExit () { Gate.Release = true; }
	} const releaseOnExit { gate };
	const auto arm = reinterpret_cast<ArmRowGateFunction>(world.Module.FindSymbol(ArmRowGateName));
	if (arm == nullptr)
	{
		return 4;
	}
	arm(&gate, platform::GetCurrentThreadId());
	CLoadSet set("World");
	set.Preload({ AmmoRef });
	if (!world.FramesUntil([&] { return gate.Entered.load(); }, 10.0))
	{
		std::printf("the decode never entered the module\n");
		return 5;
	}
	// No frame from here on: the decode finishes, its completion waits.
	gate.Release = true;
	const double deadline = NowSeconds() + 10.0;
	while ((gate.Returned.load() != 1 || world.Pool.GetStats().Running != 0u) && NowSeconds() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	const jobs::SWorkerPoolStats stats = world.Pool.GetStats();
	const bool bDecoding =
		assets::detail::GetState(SStageWorld::Table().Find(GetIdOf(AmmoRef))) == EAssetState::Decoding;
	set.Clear();
	world.Exit(false);
	const uint64 blocks =
		CAssetHeap::Get().GetAssetTypeCounters(static_cast<uint16>(EAssetTypeIndex::DataTable)).Blocks;
	std::printf(
		"returned=%d running=%u completions-waiting=%u decoding=%d table-blocks-after-shutdown=%llu\n",
		gate.Returned.load(), stats.Running, stats.CompletionsWaiting, bDecoding ? 1 : 0,
		static_cast<unsigned long long>(blocks));
	std::fflush(stdout);
	return 0;
}

const bool bShutDownMidDecodeRegistered =
	test::RegisterChildMode("asset-stage-shutdown-mid-decode", &RunShutDownMidDecode);

/**
 * "Core-Test --frt-test-child=asset-stage-shutdown-mid-scan <root>": ShutDown right after StartUp, with no
 * UnloadGameModuleForExit before it and the initial scan still in flight (nothing pumped its completion): the stage
 * quiesces the registry before its drain buries that completion, so the registry's own ShutDown has nothing to wait for.
 * A hang is the failure (the parent's timeout).
 */
int RunShutDownMidScan (std::span<const FString> Arguments)
{
	if (Arguments.empty())
	{
		return 2;
	}
	SChildPool memory;
	SStageWorld world(Arguments[0].ToPath(), 2u);
	SStageWorld::SOptions options;
	options.bWaitForScan = false;
	if (const FString error = world.Start(options); !error.IsEmpty())
	{
		std::printf("start failed: %s\n", error.CStr());
		return 3;
	}
	const bool bScanning = !world.Stage->GetCatalogRegistry()->IsInitialScanComplete();
	world.Exit(false);
	std::printf("scanning-at-shutdown=%d shut-down=%d\n", bScanning ? 1 : 0, world.Stage == nullptr ? 1 : 0);
	std::fflush(stdout);
	return 0;
}

const bool bShutDownMidScanRegistered = test::RegisterChildMode("asset-stage-shutdown-mid-scan", &RunShutDownMidScan);

// Runs a child mode over the fixture's project; its standard output, or a failure naming its exit code and errors.
::testing::AssertionResult RunChild (
	FStringView Mode,
	const std::filesystem::path& Root,
	FString& Output,
	std::chrono::seconds Timeout)
{
	const std::vector<FString> arguments = { FString(test::ChildModeSwitch) + FString(Mode), FString::FromPath(Root) };
	test::CTestProcess child;
	FString error;
	if (!child.Start(platform::GetExecutablePath(), arguments, false, {}, &error))
	{
		return ::testing::AssertionFailure() << error.CStr();
	}
	child.CloseInput();
	const int32 code = child.Wait(Timeout);
	Output = child.ReadOutput();
	if (code == -1)
	{
		child.Kill();
		return ::testing::AssertionFailure()
			<< FString(Mode).CStr() << " did not end within " << Timeout.count() << " s (a deadlock)\n"
			<< Output.CStr() << child.ReadErrors().CStr();
	}
	if (code != 0)
	{
		return ::testing::AssertionFailure() << FString(Mode).CStr() << " exited " << code << "\n"
			<< Output.CStr() << child.ReadErrors().CStr();
	}
	return ::testing::AssertionSuccess();
}
}


// ---------------- V20: exit is a module unload too (decision 6) ----------------

// Hero (Test.Named) soft-cached at exit: the barrier destroys its payload with the module's code (the payload counter moves
// by one between Gate and ReleaseTypes, while the image is mapped), the exit line counts it, the registry's Quiesce wrote
// the exit snapshot with the game's type tables, and a second start (a child) analyzes 0 records and hashes 0 files.
TEST_F(AssetStageTest, ExitDestroysSoftCachedGamePayloadsBeforeTheImageUnmapsAndTheNextStartAnalyzesNothing)
{
	Start();
	(void)World->Assets().LoadNowSlot(HeroRef);
	World->Frame();
	ASSERT_EQ(assets::detail::GetState(assets::detail::FindLoaded(GetIdOf(HeroRef))), EAssetState::Cached);
	const auto counters =
		reinterpret_cast<GetPayloadCountersFunction>(World->Module.FindSymbol(GetPayloadCountersName));
	ASSERT_NE(counters, nullptr);
	int destroyedAtGate = -1;
	int destroyedAtReleaseTypes = -1;
	CPhaseListener phases;
	phases.OnPhase = [&] (platform::EModuleReleasePhase Phase, const platform::SModuleImage&)
	{
		if (Phase == platform::EModuleReleasePhase::Gate)
		{
			destroyedAtGate = counters()->Destroyed.load();
		}
		else if (Phase == platform::EModuleReleasePhase::ReleaseTypes)
		{
			destroyedAtReleaseTypes = counters()->Destroyed.load();
		}
	};
	const std::filesystem::path snapshot = World->Stage->GetCatalogRegistry()->GetSnapshotPath();
	test::CLogCapture capture;
	World->Exit();
	EXPECT_EQ(destroyedAtReleaseTypes - destroyedAtGate, 1)
		<< "Hero's payload, by Test.Named's destructor, before the unmap";
	EXPECT_EQ(CountLines(capture, "exit: released 1 game payloads, 0 leaked"), 1u) << DescribeLines(capture).CStr();
	std::error_code ec;
	EXPECT_TRUE(std::filesystem::is_regular_file(snapshot, ec)) << FString::FromPath(snapshot).CStr();

	FString output;
	ASSERT_TRUE(RunChild("asset-stage-second-start", Tree->Root, output, std::chrono::seconds(60)));
	EXPECT_FALSE(output.Contains("snapshots=0 ")) << output.CStr();
	EXPECT_TRUE(output.Contains(" analyzed=0 hashed=0 ")) << output.CStr();
	EXPECT_TRUE(output.Contains(" total-analyzed=0 records=5")) << "every record from the snapshot: " << output.CStr();
}


// ---------------- ShutDown with no exit before it (decision 50) ----------------

// A table of the module's rows decoded on a worker and never finalized when ShutDown runs with no barrier first: the drain
// moves the pool's epoch, and the output is still destroyed through the table's type - no DataTable block outlives the
// stage (a child process: the asset heap's every-block-freed check at its exit would fail too).
TEST_F(AssetStageTest, AShutDownWithNoBarrierDestroysAWorkerBuiltTableThroughItsType)
{
	World.reset();   // the child is the stage's process
	FString output;
	ASSERT_TRUE(RunChild("asset-stage-shutdown-mid-decode", Tree->Root, output, std::chrono::seconds(60)));
	EXPECT_TRUE(output.Contains("returned=1 running=0 ")) << output.CStr();
	EXPECT_TRUE(output.Contains(" decoding=1 "))
		<< "the output was not waiting for its completion: nothing was tested: " << output.CStr();
	EXPECT_TRUE(output.Contains(" table-blocks-after-shutdown=0")) << output.CStr();
}

// ShutDown with the initial scan in flight and no UnloadGameModuleForExit before it ends (a child process: the failure is
// a hang).
TEST_F(AssetStageTest, AShutDownDuringTheInitialScanWithNoExitBeforeItEnds)
{
	World.reset();
	FString output;
	ASSERT_TRUE(RunChild("asset-stage-shutdown-mid-scan", Tree->Root, output, std::chrono::seconds(30)));
	EXPECT_TRUE(output.Contains("scanning-at-shutdown=1 "))
		<< "the scan was complete: nothing was tested: " << output.CStr();
	EXPECT_TRUE(output.Contains(" shut-down=1")) << output.CStr();
}


// ---------------- V19: module reloads with the stage running (decisions 24-26) ----------------

// A decode blocked inside the module during a reload (a child process with a timeout: a deadlock fails, it does not hang).
TEST_F(AssetStageTest, ADecodeBlockedInTheModuleFinishesBeforeTheOldImageUnmapsAndTheReissuedDecodeRunsTheNewCode)
{
	World.reset();   // the child is the stage's process
	FString output;
	ASSERT_TRUE(RunChild("asset-stage-blocked-decode", Tree->Root, output, std::chrono::seconds(60)));
	EXPECT_TRUE(output.Contains("entered-before-reload=1 ")) << output.CStr();
	EXPECT_TRUE(output.Contains(" returned-before-unmap=1 ")) << output.CStr();
	EXPECT_TRUE(output.Contains(" table-blocks-after-barrier=0 "))
		<< "the decode's output freed before the resume: " << output.CStr();
	EXPECT_FALSE(output.Contains(" new-image-rows=0 "))
		<< "the re-issued decode built rows with the new image's code: " << output.CStr();
	EXPECT_TRUE(output.Contains(" complete=1 rows=2")) << output.CStr();
}

// Reads the backend holds when the module reloads report before the barrier releases the image (DrainForBarrier), and
// the loads they belonged to read again after the resume; the fake backend sees no write into a freed block.
TEST_F(AssetStageTest, ReadsTheBackendHoldsReportBeforeTheBarrierEndsAndAreIssuedAgainAfterTheResume)
{
	SStageWorld::SOptions options;
	options.bManualReads = true;
	Start(options);
	test::CFakeIoBackend& fake = *World->Fake;
	const SAssetId64 ids[] = { GetIdOf(HeroRef), GetIdOf(AmmoRef) };
	CStreamableHandle handle = World->Manager().Request(ids);
	ASSERT_TRUE(World->FramesUntil([&] { return fake.GetPendingGroupCount() == 2u; })) << fake.GetPendingGroupCount();
	int pendingAtReleaseImage = -1;
	CPhaseListener phases;
	phases.OnPhase = [&] (platform::EModuleReleasePhase Phase, const platform::SModuleImage&)
	{
		if (Phase == platform::EModuleReleasePhase::ReleaseImage)
		{
			pendingAtReleaseImage = static_cast<int>(fake.GetPendingGroupCount());
		}
	};
	const uint64 issued = fake.GetIssuedGroupCount();
	ASSERT_TRUE(World->Reload("base").IsEmpty());
	EXPECT_EQ(pendingAtReleaseImage, 0) << "every held read reported before the image was released";
	ASSERT_TRUE(World->FramesUntil([&]
	{
		(void)fake.CompleteAll();
		return handle.IsComplete();
	}));
	EXPECT_EQ(fake.GetIssuedGroupCount(), issued + 2u) << "both loads read again after the resume";
	EXPECT_FALSE(handle.HasFailures());
	EXPECT_EQ(DisplayNameOf(handle.GetSlot(0u)), "Hero");
	EXPECT_EQ(fake.ViolationCount(), 0u);
	handle.Release();
	World->Exit();
}


namespace
{
// Hero, Rifle and Ammo held by a world set; Pistol loaded once and released (Cached).
struct SHeldWorld
{
	explicit SHeldWorld (SStageWorld& InWorld)
		: World(InWorld)
	{}

	::testing::AssertionResult Load ()
	{
		Set.Preload({ HeroRef, RifleRef, AmmoRef });
		if (!Set.WaitUntilComplete(30.0))
		{
			return ::testing::AssertionFailure() << "the set did not load";
		}
		(void)World.Assets().LoadNowSlot(PistolRef);
		World.Frame();
		Hero = assets::detail::FindLoaded(GetIdOf(HeroRef));
		Rifle = assets::detail::FindLoaded(GetIdOf(RifleRef));
		Ammo = assets::detail::FindLoaded(GetIdOf(AmmoRef));
		Pistol = assets::detail::FindLoaded(GetIdOf(PistolRef));
		if (!assets::detail::IsReady(Hero) || !assets::detail::IsReady(Rifle) || !assets::detail::IsReady(Ammo)
			|| assets::detail::GetState(Pistol) != EAssetState::Cached)
		{
			return ::testing::AssertionFailure() << "not loaded as expected";
		}
		return ::testing::AssertionSuccess();
	}

	SStageWorld& World;
	CLoadSet Set { "World" };
	HAsset Hero, Rifle, Ammo, Pistol;
};


uint32 CountQuery (const CAssetRegistry& Registry, FStringView Query)
{
	std::vector<SRecordId> records;
	return Registry.Live().RunText(Query, records).value_or(~0u);
}
}


// base -> base: every game slot goes Unbound at the barrier and loads again in place from the DDC - no build, the same
// slots, the same values; the first load's empty-image barrier is counted with the reload's (M5's N6).
TEST_F(AssetStageTest, BaseToBaseReFinalizesFromTheDdcWithNoBuild)
{
	CPhaseListener phases;   // before the module's first load
	Start();
	EXPECT_EQ(phases.Barriers, 1u) << "the first load runs the empty-image barrier";
	EXPECT_EQ(phases.EmptyBarriers, 1u);
	SHeldWorld held(*World);
	ASSERT_TRUE(held.Load());
	const SAssetStageFigures before = World->Stage->GetFigures();
	ASSERT_TRUE(World->Reload("base").IsEmpty());
	ASSERT_TRUE(World->WaitIdle());
	EXPECT_EQ(phases.Barriers, 2u);
	EXPECT_EQ(phases.EmptyBarriers, 1u);
	const SAssetStageFigures after = World->Stage->GetFigures();
	EXPECT_EQ(after.Builds, before.Builds) << "re-finalized from the DDC";
	EXPECT_GT(after.Reads, before.Reads) << "read again from the DDC";
	EXPECT_EQ(after.Resident + 1u, before.Resident) << "the Cached Pistol, which nothing held, was freed (decision 24)";
	// Decision 27's line around a host's reload, from the same figures (M9a decision 44's counters: no Assimp import, no
	// geometry pool installed here, so no upload or BLAS build; every resident slot of before but the freed Pistol revived).
	{
		test::CLogCapture capture;
		World->Stage->LogModuleReload(before, 1u);
		ASSERT_EQ(capture.GetEntries().size(), 1u);
		EXPECT_EQ(
			capture.GetEntries()[0].Line,
			FString::Format(
				"[module] reload: resident {} -> {}, builds 0, reads {}, imports 0, cooked mesh "
				"uploads 0, cooked blas builds 0, transient meshes 0, slots revived {}, frames 1\n",
				before.Resident, after.Resident, after.Reads - before.Reads, after.Resident));
	}
	EXPECT_EQ(assets::detail::FindLoaded(GetIdOf(HeroRef)), held.Hero) << "the same slots";
	EXPECT_EQ(assets::detail::FindLoaded(GetIdOf(RifleRef)), held.Rifle);
	EXPECT_TRUE(assets::detail::IsReady(held.Hero));
	EXPECT_TRUE(assets::detail::IsReady(held.Rifle));
	EXPECT_TRUE(assets::detail::IsReady(held.Ammo));
	EXPECT_EQ(DisplayNameOf(held.Hero), "Hero");
	EXPECT_EQ(DamageOf(held.Rifle), 10);
}

// M9a decision 44's timing: the armed line waits for the rebuilt world's fourth rendered frame (the renderer's Update count)
// and the Pump after it prints it; a run that ends before that Pump - right after the fourth frame, or earlier - still
// prints it at UnloadGameModuleForExit, with the frames rendered so far. Seen failing without the exit's flush: the second
// line never came.
TEST_F(AssetStageTest, TheArmedModuleReloadLinePrintsAfterTheFourthRenderedFrameOrAtTheExit)
{
	Start();
	uint64 updates = 10u;
	const SAssetStageFigures before = World->Stage->GetFigures();
	test::CLogCapture capture;
	const auto reloadLines = [&capture]
	{
		std::vector<FString> lines;
		for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
		{
			if (entry.Line.StartsWith("[module] reload: resident"))
			{
				lines.push_back(entry.Line);
			}
		}
		return lines;
	};
	World->Stage->ArmModuleReloadLine(before, [&updates] { return updates; });
	for (uint32 frame = 1u; frame <= 3u; ++frame)
	{
		++updates;
		World->Frame();
	}
	EXPECT_TRUE(reloadLines().empty()) << "three rendered frames: the line waits for the fourth";
	++updates;
	World->Frame();
	ASSERT_EQ(reloadLines().size(), 1u) << "the Pump after the fourth rendered frame prints it";
	EXPECT_TRUE(reloadLines()[0].EndsWith(", frames 4\n")) << reloadLines()[0].CStr();

	// Armed again; the fourth frame renders and the run exits before any Pump.
	World->Stage->ArmModuleReloadLine(before, [&updates] { return updates; });
	updates += 4u;
	World->Stage->UnloadGameModuleForExit(World->Module);
	ASSERT_EQ(reloadLines().size(), 2u) << "the exit prints the line still armed";
	EXPECT_TRUE(reloadLines()[1].EndsWith(", frames 4\n")) << reloadLines()[1].CStr();
	World->Stage->ShutDown();
	EXPECT_EQ(reloadLines().size(), 2u) << "printed once";
}

// base -> default: Weapon's Damage default goes 10 -> 11, so the held Rifle rebuilds and its payload says 11, and the
// registry's Damage>=11 query finds both weapons.
TEST_F(AssetStageTest, BaseToDefaultChangesThePayloadValueAndTheDamageQuery)
{
	Start();
	SHeldWorld held(*World);
	ASSERT_TRUE(held.Load());
	EXPECT_EQ(CountQuery(*World->Stage->GetAssetRegistry(), "Damage>=11"), 0u);
	ASSERT_TRUE(World->Reload("default").IsEmpty());
	EXPECT_EQ(CountQuery(*World->Stage->GetAssetRegistry(), "Damage>=11"), 2u)
		<< "before any frame: the game's next BuildWorld may ask";
	ASSERT_TRUE(World->WaitIdle());
	EXPECT_EQ(assets::detail::FindLoaded(GetIdOf(RifleRef)), held.Rifle);
	EXPECT_TRUE(assets::detail::IsReady(held.Rifle));
	EXPECT_EQ(DamageOf(held.Rifle), 11);
	EXPECT_EQ(CountQuery(*World->Stage->GetAssetRegistry(), "Damage>=11"), 2u);
}

// base -> renamed keeps the slot through FormerTypeNames (a child: once TestGame.Blaster was registered, registering
// TestGame.Weapon again in the same process would give it a new TypeId).
TEST_F(AssetStageTest, BaseToRenamedKeepsTheSlotThroughFormerTypeNames)
{
	World.reset();
	FString output;
	ASSERT_TRUE(RunChild("asset-stage-renamed", Tree->Root, output, std::chrono::seconds(60)));
	EXPECT_TRUE(output.Contains("idle=1 same-slot=1 ready=1 ")) << output.CStr();
	EXPECT_TRUE(output.Contains(" damage=10 type=TestGame.Blaster")) << output.CStr();
}

// base -> layout: the same schema with every offset moved: the weapons' build keys hold the LayoutHash, so they rebuild,
// and the payload reads 10 at its new offset.
TEST_F(AssetStageTest, BaseToLayoutRebuildsTheWeapons)
{
	Start();
	SHeldWorld held(*World);
	ASSERT_TRUE(held.Load());
	const SAssetStageFigures before = World->Stage->GetFigures();
	ASSERT_TRUE(World->Reload("layout").IsEmpty());
	ASSERT_TRUE(World->WaitIdle());
	const SAssetStageFigures after = World->Stage->GetFigures();
	EXPECT_GE(after.Builds, before.Builds + 1u) << "the held weapon rebuilt";
	EXPECT_TRUE(assets::detail::IsReady(held.Rifle));
	EXPECT_EQ(DamageOf(held.Rifle), 10);
	EXPECT_EQ(DisplayNameOf(held.Hero), "Hero");
}

// base -> gone (decision 24): the held Rifle stays Unbound - the sentinel as its payload - with one LOAD001; the unheld,
// Cached Pistol is freed; Test.Named and the AmmoRow table load again.
TEST_F(AssetStageTest, BaseToGoneLeavesHeldSlotsUnboundWithLoad001AndFreesUnheldOnes)
{
	Start();
	SHeldWorld held(*World);
	ASSERT_TRUE(held.Load());
	test::CLogCapture capture;
	ASSERT_TRUE(World->Reload("gone").IsEmpty());
	ASSERT_TRUE(World->WaitIdle());
	for (uint32 i = 0u; i < 5u; ++i)
	{
		World->Frame();
	}
	EXPECT_EQ(assets::detail::GetState(held.Rifle), EAssetState::Unbound);
	EXPECT_EQ(SStageWorld::Table().GetPayload(held.Rifle), CSlotTable::GetUnboundSentinel());
	ASSERT_EQ(CountLines(capture, "LOAD001"), 1u) << DescribeLines(capture).CStr();
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		if (entry.Line.Contains("LOAD001"))
		{
			EXPECT_TRUE(entry.Line.Contains("Rifle")) << entry.Line.CStr();
		}
	}
	EXPECT_FALSE(SStageWorld::Table().IsLive(held.Pistol)) << "nothing held it: freed";
	EXPECT_TRUE(assets::detail::IsReady(held.Hero));
	EXPECT_TRUE(assets::detail::IsReady(held.Ammo));
}

// A reload whose new build does not load: the release listener resumed already, with no module loaded, so the held Rifle
// stays Unbound and silent; the stage's OnModuleLoaded, which CEngine::ReloadGameModule calls after every Load, then does
// nothing - no LOAD001 blaming a type that is merely not loaded yet, no dirty-documents hook over released types. The
// next build that loads binds it again.
TEST_F(AssetStageTest, AReloadWhoseBuildFailsToLoadLogsNoLoad001AndRunsNoDirtyDocumentsHook)
{
	Start();
	CLoadSet held("Test");
	held.Preload({ RifleRef });
	ASSERT_TRUE(held.WaitUntilComplete(30.0));
	World->Frame();
	const HAsset rifle = assets::detail::FindLoaded(GetIdOf(RifleRef));
	ASSERT_TRUE(assets::detail::IsReady(rifle));
	uint32 hookRuns = 0u;
	World->Stage->SetDirtyDocumentsHook([&] { ++hookRuns; });
	test::CLogCapture capture;
	EXPECT_FALSE(World->Module.Load("FrtTestGameThatIsNeverBuilt", GetTestBinariesDir()));
	World->Stage->OnModuleLoaded(World->Module);
	for (uint32 i = 0u; i < 5u; ++i)
	{
		World->Frame();
	}
	EXPECT_EQ(assets::detail::GetState(rifle), EAssetState::Unbound);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u) << DescribeLines(capture).CStr();
	EXPECT_EQ(hookRuns, 0u);

	ASSERT_TRUE(World->Reload("base").IsEmpty());
	ASSERT_TRUE(World->WaitIdle());
	EXPECT_TRUE(assets::detail::IsReady(rifle)) << "the build that loads binds it again";
	EXPECT_EQ(DamageOf(rifle), 10);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u) << DescribeLines(capture).CStr();
	EXPECT_EQ(hookRuns, 1u);
	World->Stage->SetDirtyDocumentsHook({});
}

// Decision 25: an unsaved edit (a transient build of Hero's tree) survives a module reload - the dirty-documents hook
// builds it again after the load - and nothing of it is written to the DDC.
TEST_F(AssetStageTest, ADirtyDocumentsEditSurvivesTheReloadWithNoDdcWrite)
{
	Start();
	SHeldWorld held(*World);
	ASSERT_TRUE(held.Load());
	reflect::CDataTree edited;
	ASSERT_TRUE(reflect::ParseYaml("$type: Test.Named\nDisplayName: Edited\n", edited));
	CBuildService& service = *World->Stage->GetBuildService();
	const SDdcCounters ddcBefore = World->Ddc.GetCounters();
	uint64 revision = 1u;
	service.RunTransient(GetIdOf(HeroRef), DocumentSnapshot_D::FromTree(edited), revision);
	ASSERT_TRUE(World->FramesUntil([&] { return DisplayNameOf(held.Hero) == "Edited"; }))
		<< DisplayNameOf(held.Hero).CStr();
	uint32 hookRuns = 0u;
	World->Stage->SetDirtyDocumentsHook([&]
	{
		++hookRuns;
		service.RunTransient(GetIdOf(HeroRef), DocumentSnapshot_D::FromTree(edited), ++revision);
	});
	ASSERT_TRUE(World->Reload("base").IsEmpty());
	ASSERT_TRUE(World->WaitIdle());
	EXPECT_EQ(hookRuns, 1u);
	EXPECT_EQ(DisplayNameOf(held.Hero), "Edited") << "the edit survived the reload";
	const SDdcCounters ddcAfter = World->Ddc.GetCounters();
	EXPECT_EQ(ddcAfter.RecordWrites, ddcBefore.RecordWrites);
	EXPECT_EQ(ddcAfter.ValueWrites, ddcBefore.ValueWrites);
	World->Stage->SetDirtyDocumentsHook({});
}


namespace
{
// The editor's document host over the stage's registry (as CEditorDocumentHost): its mounts, the lifecycle's writer of
// /Project, busy while the lifecycle's own op runs.
class CStageDocumentHost final : public IDataDocumentHost
{
public:
	explicit CStageDocumentHost (CAssetRegistry& InRegistry)
		: Registry(InRegistry)
	{}

	virtual const CMountTable* GetMounts () override { return &Registry.GetMounts(); }

	virtual SDocumentWriteAccess GetWriteAccess (FStringView) override
	{
		CAssetRepairs* repairs = Registry.GetRepairs();
		CAssetWriter* writer = repairs != nullptr ? repairs->GetWriterOf(ProjectMountId) : nullptr;
		if (writer == nullptr)
		{
			return { nullptr, "no writer of /Project" };
		}
		if (repairs->IsWorking())
		{
			return { nullptr, {}, true };
		}
		return { writer, {} };
	}

	CAssetRegistry& Registry;
};
}


// Decision 25 through the editor's documents (CAssetStage::UpdateTransientBuilds): an edit of an open document builds its
// working copy and the held payload shows it in its slot; asking again with nothing changed builds nothing; an undo back to
// the file's bytes publishes the file's tree again, a redo the edit; after a module reload whose barrier released the
// weapon's type, the dirty-documents hook (bAll) builds the edit again over the new layout, and then over new defaults,
// while the held payload never shows the saved values in between; nothing reaches the DDC.
TEST_F(AssetStageTest, AnOpenDocumentsEditsLoadAsTransientBuildsAnUndoRestoresTheFileAndTheEditSurvivesAReload)
{
	Start();
	SHeldWorld held(*World);
	ASSERT_TRUE(held.Load());
	ASSERT_EQ(DamageOf(held.Rifle), 10);
	CAssetStage& stage = *World->Stage;
	CStageDocumentHost host(*stage.GetAssetRegistry());
	CDocumentSet documents(&host);
	const SAssetId rifleId { RifleRef.Guid, 0u };
	SDiagnostic problem;
	CDataDocument* document = documents.Open(rifleId, RifleRef.Path, &problem);
	ASSERT_NE(document, nullptr) << problem.Message.CStr();
	ASSERT_FALSE(document->IsReadOnly()) << document->GetReadOnlyReason().CStr();
	const SDdcCounters ddcBefore = World->Ddc.GetCounters();
	const auto builds = [&] { return stage.GetBuildService()->GetCounters().Builds; };
	const uint64 buildsAtOpen = builds();
	stage.UpdateTransientBuilds(documents);
	for (uint32 i = 0u; i < 3u; ++i)
	{
		World->Frame();
	}
	EXPECT_EQ(builds(), buildsAtOpen) << "an opened, clean document builds nothing";

	// Applies what the documents queued (a check-out may wait for the lifecycle), then builds what changed.
	const auto apply = [&]
	{
		const bool bApplied = World->FramesUntil([&]
		{
			(void)documents.ApplyPending();
			return !documents.HasPending();
		});
		stage.UpdateTransientBuilds(documents);
		return bApplied;
	};
	reflect::SReflectedEdit edit;
	edit.Op = reflect::EReflectedEditOp::Set;
	edit.FieldPath = "Damage";
	ASSERT_TRUE(reflect::ParseYaml("42", edit.Value));
	documents.Enqueue(SAssetCommand { rifleId, edit });
	ASSERT_TRUE(apply());
	ASSERT_TRUE(document->IsDirty());
	ASSERT_TRUE(World->FramesUntil([&] { return DamageOf(held.Rifle) == 42; })) << DamageOf(held.Rifle).value_or(-1);
	EXPECT_EQ(assets::detail::FindLoaded(GetIdOf(RifleRef)), held.Rifle) << "in the same slot";
	const uint64 buildsAfterEdit = builds();
	stage.UpdateTransientBuilds(documents);
	ASSERT_TRUE(World->WaitIdle());
	EXPECT_EQ(builds(), buildsAfterEdit) << "nothing changed: nothing builds again";

	documents.RequestUndo(rifleId);
	ASSERT_TRUE(apply());
	EXPECT_FALSE(document->IsDirty());
	ASSERT_TRUE(World->FramesUntil([&] { return DamageOf(held.Rifle) == 10; })) << "the file's tree again";
	documents.RequestRedo(rifleId);
	ASSERT_TRUE(apply());
	ASSERT_TRUE(World->FramesUntil([&] { return DamageOf(held.Rifle) == 42; }));
	const SDdcCounters ddcAfter = World->Ddc.GetCounters();
	EXPECT_EQ(ddcAfter.RecordWrites, ddcBefore.RecordWrites) << "an unsaved edit is never written to the DDC";
	EXPECT_EQ(ddcAfter.ValueWrites, ddcBefore.ValueWrites);

	uint32 hookRuns = 0u;
	stage.SetDirtyDocumentsHook([&]
	{
		++hookRuns;
		stage.UpdateTransientBuilds(documents, true);
	});
	// base -> layout moves only TestGame.Weapon's LayoutHash, which a data asset's payload does not name; layout -> default
	// moves it back and changes the DefaultsHash, which no decoder checks. Each time the edit's build from before the reload
	// still decodes, so the held Rifle shows 42 whenever it is Ready - never its saved Damage (decision 25) - and its saved
	// file is not built over the edit.
	for (const char* const variant : { "layout", "default" })
	{
		const uint64 buildsBeforeReload = builds();
		std::optional<int32> saved;
		ASSERT_TRUE(World->Reload(variant).IsEmpty());
		ASSERT_TRUE(World->FramesUntil([&]
		{
			if (assets::detail::IsReady(held.Rifle) && DamageOf(held.Rifle) != 42)
			{
				saved = DamageOf(held.Rifle);
			}
			return World->Assets().IsIdle() && stage.GetBuildService()->IsIdle() && DamageOf(held.Rifle) == 42;
		})) << variant << ": " << DamageOf(held.Rifle).value_or(-1);
		EXPECT_FALSE(saved.has_value()) << variant << ": the held Rifle read " << saved.value_or(-1);
		EXPECT_GT(builds(), buildsBeforeReload) << variant << ": the edit built again over the new types";
		EXPECT_TRUE(assets::detail::IsReady(held.Rifle)) << variant;
	}
	EXPECT_EQ(hookRuns, 2u);
	EXPECT_EQ(World->Ddc.GetCounters().RecordWrites, ddcBefore.RecordWrites) << "nothing was built over the edit";
	EXPECT_EQ(World->Ddc.GetCounters().ValueWrites, ddcBefore.ValueWrites);
	stage.SetDirtyDocumentsHook({});
	documents.ShutDown();
}

// ---------------- Materials (M7 piece R7b) ----------------


namespace
{
#define FRT_STAGE_BRICK_GUID "c28f6b7d9e0a4b1c8d2e3f405162738a"
#define FRT_STAGE_MOSS_GUID "d39a7c8e0f1b4c2d9e3f40516273849b"
#define FRT_STAGE_STONE_GUID "e4ab8d9f102c4d3eaf405162738495ac"
#define FRT_STAGE_STONE_TEXTURE_GUID "f5bc9ea0213d4e4fb0516273849506bd"

// A 4x4 uncompressed 32-bit TGA (top-left origin), its texels a function of Seed: a texture the Texture builder decodes
// (M8: textures are built and cooked; the importer claims TGA).
FString MakeStageTga (uint8 Seed)
{
	std::vector<uint8> tga = { 0u, 0u, 2u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 4u, 0u, 4u, 0u, 32u, 0x28u };
	for (uint32 i = 0u; i < 16u; ++i)
	{
		tga.push_back(static_cast<uint8>(Seed + i * 7u));         // B
		tga.push_back(static_cast<uint8>(Seed * 3u + i * 11u));   // G
		tga.push_back(static_cast<uint8>(255u - Seed - i));       // R
		tga.push_back(255u);                                      // A
	}
	return FString(FStringView(reinterpret_cast<const char*>(tga.data()), static_cast<uint32>(tga.size())));
}

SAssetId64 MaterialIdOf (FStringView Guid)
{
	return MakeAssetId64(SAssetId { SGuid::Parse(Guid).value_or(SGuid {}), 0u });
}

std::filesystem::path MaterialFileOf (const std::filesystem::path& Root, FStringView Name)
{
	return ProjectDirOf(Root) / "Content" / "Materials" / FString::Format("{}.frt", Name).ToPath();
}

// Brick (roughness 0.25) and Moss (metallic 1), two material documents with their metas.
bool WriteMaterials (const std::filesystem::path& Root)
{
	return WriteProjectFile(
		Root, "Materials/Brick.frt", "$type: frt.Material\n$version: 4\nroughness: 0.25\n", FRT_STAGE_BRICK_GUID)
		&& WriteProjectFile(
			Root, "Materials/Moss.frt", "$type: frt.Material\n$version: 4\nmetallic: 1\n", FRT_STAGE_MOSS_GUID);
}

constexpr SAssetRefConst BrickRef = FRT_ASSET(FRT_STAGE_BRICK_GUID, "/Project/Materials/Brick.frt");
constexpr SAssetRefConst MossRef = FRT_ASSET(FRT_STAGE_MOSS_GUID, "/Project/Materials/Moss.frt");
}


// M9a decision 35: a world's materials are held by its load set and by the handles it keeps, so a host whose world dropped
// both exits with "0 leaked" (verify's evidence).
TEST_F(AssetStageTest, TheExitBarrierReportsNoLeakForMaterialsOnceTheirWorldDropsThem)
{
	UseMemoryPool();
	ASSERT_TRUE(WriteMaterials(Tree->Root));
	Start();
	CLoadSet set("World");
	TAssetPtr<graphics::SMaterial> brick;
	TAssetPtr<graphics::SMaterial> moss;
	{
		SLoadingPhaseScope phase = World->Manager().BeginLoadingPhase("BuildWorld");
		set.Preload({ BrickRef, MossRef });
		ASSERT_TRUE(phase.End(30.0));
	}
	brick = World->Assets().TryGet<graphics::SMaterial>(BrickRef);
	moss = World->Assets().TryGet<graphics::SMaterial>(MossRef);
	ASSERT_TRUE(brick.IsReady() && moss.IsReady());
	EXPECT_EQ(brick->Roughness, 0.25f);
	EXPECT_EQ(moss->Metallic, 1.0f);
	World->Frame();
	const HAsset brickSlot = assets::detail::FindLoaded(MaterialIdOf(FRT_STAGE_BRICK_GUID));
	ASSERT_TRUE(assets::detail::IsReady(brickSlot));
	EXPECT_EQ(brick.GetHandle().Handle, brickSlot);
	set.Clear();
	EXPECT_EQ(SStageWorld::Table().GetCount(brickSlot, ESlotCount::Public), 1u) << "the host's handle alone";

	brick.Reset();
	moss.Reset();
	test::CLogCapture capture;
	World->Stage->UnloadGameModuleForExit(World->Module);
	EXPECT_TRUE(CountLines(capture, "exit: released 0 game payloads, 0 leaked") == 1u) << DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "public ref(s) of /Project/Materials/"), 0u) << DescribeLines(capture).CStr();
	EXPECT_TRUE(World->Stage->GetGlobalAssets().IsEmpty());
	World->Stage->ShutDown();
}

// The same world with a host's TAssetPtr<graphics::SMaterial> to Moss still held at the exit: the barrier reports the host's
// ref - exactly one leak, naming the material.
TEST_F(AssetStageTest, AMaterialAHostsPointerStillHoldsIsTheOneLeakTheExitBarrierReports)
{
	UseMemoryPool();
	ASSERT_TRUE(WriteMaterials(Tree->Root));
	Start();
	CLoadSet set("World");
	{
		SLoadingPhaseScope phase = World->Manager().BeginLoadingPhase("BuildWorld");
		set.Preload({ BrickRef, MossRef });
		ASSERT_TRUE(phase.End(30.0));
	}
	TAssetPtr<graphics::SMaterial> held = World->Assets().TryGet<graphics::SMaterial>(MossRef);
	ASSERT_TRUE(held.IsReady());
	World->Frame();
	set.Clear();

	test::CLogCapture capture;
	World->Stage->UnloadGameModuleForExit(World->Module);
	EXPECT_EQ(CountLines(capture, "leaked 1 public ref(s) of /Project/Materials/Moss.frt"), 1u)
		<< DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "Brick.frt"), 0u)
		<< "the material nothing holds is no leak: " << DescribeLines(capture).CStr();
	EXPECT_TRUE(CountLines(capture, "exit: released 0 game payloads, 1 leaked") == 1u) << DescribeLines(capture).CStr();
	held.Reset();
	World->Stage->ShutDown();
}

// A host with no renderer (Development-Headless) loads materials as any other asset; the idle line counts them beside the
// data: `loaded 3 (data 1, raw 0, material 2, texture 0, model 0, mesh 0), failed 0, sync loads 0` (M9a decision 44's model
// and mesh counts).
TEST_F(AssetStageTest, AStageWithNoRendererLoadsAWorldsMaterialsAndItsIdleLineCountsThem)
{
	UseMemoryPool();
	ASSERT_TRUE(WriteMaterials(Tree->Root));
	Start();
	test::CLogCapture capture;
	(void)World->Stage->WaitBeforeBuildWorld();
	CLoadSet set("World");
	{
		SLoadingPhaseScope phase = World->Manager().BeginLoadingPhase("BuildWorld");
		set.Preload({ HeroRef, BrickRef, MossRef });
		ASSERT_TRUE(phase.End(30.0));
	}
	World->Stage->NoteWorldBuilt();
	ASSERT_TRUE(World->FramesUntil([&] { return CountLines(capture, "idle at frame") != 0u; }))
		<< DescribeLines(capture).CStr();
	const std::vector<SNumberedLine> lines = LinesStartingWith(capture, "[assets] idle at frame ");
	ASSERT_EQ(lines.size(), 1u) << DescribeLines(capture).CStr();
	ASSERT_EQ(lines[0].Numbers.size(), 10u) << lines[0].Line.CStr();
	EXPECT_EQ(
		lines[0].Line,
		FString::Format(
			"[assets] idle at frame {}: loaded 3 (data 1, raw 0, material 2, texture 0, model 0, mesh 0), failed 0, "
			"sync loads 0\n",
			lines[0].Numbers[0]))
		<< lines[0].Line.CStr();
	{
		const TAssetPtr<graphics::SMaterial> brick = World->Assets().TryGet<graphics::SMaterial>(BrickRef);
		const TAssetPtr<graphics::SMaterial> moss = World->Assets().TryGet<graphics::SMaterial>(MossRef);
		ASSERT_TRUE(brick.IsReady() && moss.IsReady());
		EXPECT_EQ(brick->Roughness, 0.25f);
		EXPECT_EQ(moss->Metallic, 1.0f);
	}
	set.Clear();
	World->Exit();
}

// The Release path of decisions 7, 10 and 11 (M7) and M8 decisions 4, 10, 11 and 29 in a Development process: the scratch
// project's material decides a texture; the cook converts the texture (cooked, with its own chunks: no raw record); a
// cooked-mode stage over the loose cook, given the package's mount table (CMountTable::ForPackage: /Project at
// <package>/Content), loads the material by the path a packaged game names it with: its payload names the
// decided texture by its canonical id (M8 decision 11, M9a decision 4) and the base colour flag is set (the id has a
// record). That id, claimed as the GPU scene claims it (a Request at
// Normal), loads the cooked texture through the texture asset type into the installed pool (a GpuTextures pool over the
// fake device): its payload is the cooked header's and the pool holds it. A Headless target cooks no texture (decision 34):
// the package holds no record of it, so the flag is clear and nothing claims it.
TEST_F(AssetStageTest, ACookedStageGivesAMaterialsDecidedTextureAsItsIdAndLoadsThatCookedTextureIntoThePool)
{
	UseMemoryPool();
	const FString texturePath = "/Project/Textures/Камінь 石.tga";
	ASSERT_TRUE(
		WriteProjectFile(Tree->Root, "Textures/Камінь 石.tga", MakeStageTga(7u).View(), FRT_STAGE_STONE_TEXTURE_GUID));
	ASSERT_TRUE(WriteProjectFile(
		Tree->Root, "Materials/Stone.frt",
		FString::Format(
			"$type: frt.Material\n$version: 4\nalbedo:\n  texture: "
			"{{ $asset: {}, path: \"{}\" }}\nroughness: 0.25\n",
			FStringView(FRT_STAGE_STONE_TEXTURE_GUID), texturePath).View(),
		FRT_STAGE_STONE_GUID));
	Start();
	const SCookResult cook = World->Cook();
	ASSERT_TRUE(cook.bSucceeded) << DescribeProblems(cook.Problems).CStr();
	World->Exit(false);

	const std::filesystem::path package = GetCookedDir(ProjectDirOf(Tree->Root), GetCurrentTarget());
	const auto packageMounts = std::make_shared<const CMountTable>(
		CMountTable::ForPackage(package / "Engine" / "Content", package / "Content"));
	SStageWorld::SOptions cooked;
	cooked.Mode = EAssetStageMode::Cooked;
	cooked.CookedMounts = packageMounts;
	Start(cooked);
	const CScopedMountTable mounts(packageMounts);   // as Release's CEngine installs it
	const SAssetId64 texture = MaterialIdOf(FRT_STAGE_STONE_TEXTURE_GUID);
	const CCookedRegistry& registry = *World->Stage->GetCookedRegistry();
#if defined(FRT_HEADLESS)
	const bool bTextureCooked = false;   // decision 34: the Headless target excludes every texture
#else
	const bool bTextureCooked = true;
#endif
	const std::optional<SCatalogEntry> record = registry.Find(texture);
	ASSERT_EQ(record.has_value(), bTextureCooked);
	if (record.has_value())
	{
		EXPECT_EQ(record->AssetType, EAssetTypeIndex::Texture);
	}
	TAssetPtr<graphics::SMaterial> stone;
	{
		SLoadingPhaseScope phase = World->Manager().BeginLoadingPhase("BuildWorld");
		stone = World->Assets().LoadNow<graphics::SMaterial>(FRT_ASSET("/Project/Materials/Stone.frt"));
		ASSERT_TRUE(phase.End(30.0));
	}
	ASSERT_TRUE(stone.IsReady());
	EXPECT_EQ(stone->Roughness, 0.25f) << "loaded from its cooked chunk";
	EXPECT_EQ(stone->BaseColorTexture.Id, texture)
		<< "a decided texture is its canonical id, which the GPU scene claims (M9a decision 32)";
	EXPECT_EQ(stone->Flags.HasFlag(graphics::EMaterialFlags::UseBaseColorTexture), bTextureCooked)
		<< "set exactly when the id has a record";
	stone.Reset();
#if !defined(FRT_HEADLESS)
	{
		// The claim the GPU scene takes for the albedo slot, loaded from the cooked chunks into the installed pool (decision 4:
		// Finalize admits it under its slot; no GPU tick runs here, so it waits in the queue).
		test::CFakeTextureDevice device;
		graphics::CGpuTexturePool pool;
		pool.Initialize(device);
		CStreamableManager::CEngineAccess engine = test::CStreamableTestAccess::Engine(World->Manager());
		engine.RegisterPool(pool);
		pool.Attach(engine.GetIoDispatcher(), World->Manager().GetDesc().Gpu);
		std::optional<CScopedTexturePool> installed(std::in_place, pool);
		CStreamableHandle claim =
			World->Manager().Request(std::span<const SAssetId64>(&texture, 1u), ELoadPriority::Normal);
		ASSERT_TRUE(World->FramesUntil([&] { return claim.IsComplete(); }));
		EXPECT_FALSE(claim.HasFailures());
		const HAsset slot = claim.GetSlot();
		const auto* payload = static_cast<const graphics::STexture*>(SStageWorld::Table().GetPayload(slot));
		ASSERT_NE(payload, nullptr);
		EXPECT_EQ(payload->Width, 4u);
		EXPECT_EQ(payload->Height, 4u);
		EXPECT_EQ(payload->MipCount, 3u);
		EXPECT_EQ(payload->ColorSpace, ETextureColorSpace::Srgb);
		const STexturePoolSlotState state = pool.GetSlotState(slot);
		EXPECT_TRUE(state.bQueued) << "admitted, waiting for its upload turn";
		EXPECT_EQ(state.Bytes, payload->FootprintBytes);
		EXPECT_EQ(pool.GetStats().Claimed, 1u);
		// The renderer's detach (decision 16).
		claim.Release();
		(void)pool.DrainForDetach(10.0);
		ASSERT_TRUE(World->Manager().PumpUntil([&] { return World->Manager().IsIdle(); }, 10.0, EPumpScope::Frame));
		engine.UnregisterPool(pool);
		installed.reset();
		pool.ReleaseAll();
	}
#endif
	World->Exit(false);
}

#if !defined(FRT_HEADLESS)
namespace
{
#define FRT_STAGE_RUST_TEXTURE_GUID "06cdafb1324e4f5aa162738495a607ce"


/**
 * What CRenderer::AttachAssets does with the GPU scene's GpuTextures pool, over the fake device (M8 decisions 5, 16): Attach
 * registers, attaches and installs it; Detach is the renderer's detach after the scene dropped its claims - the drain, the
 * pump until idle (full pumps), unregistered, uninstalled, every resource released.
 */
struct SStagePool
{
	explicit SStagePool (SStageWorld& InWorld)
		: World(InWorld)
	{
		Pool.Initialize(Device);
		CStreamableManager::CEngineAccess engine = test::CStreamableTestAccess::Engine(World.Manager());
		engine.RegisterPool(Pool);
		Pool.Attach(engine.GetIoDispatcher(), World.Manager().GetDesc().Gpu);
		Installed.emplace(Pool);
	}

	~SStagePool () { Detach(); }

	void Detach ()
	{
		if (!Installed.has_value())
		{
			return;
		}
		(void)Pool.DrainForDetach(10.0);
		(void)World.Manager().PumpUntil([&] { return World.Manager().IsIdle(); }, 10.0, EPumpScope::Frame);
		test::CStreamableTestAccess::Engine(World.Manager()).UnregisterPool(Pool);
		Installed.reset();
		Pool.ReleaseAll();
	}

	SStageWorld& World;
	test::CFakeTextureDevice Device;
	graphics::CGpuTexturePool Pool;
	std::optional<CScopedTexturePool> Installed;
};


// Rust.tga (a texture with its meta) in the scratch project, and its id.
SAssetId64 WriteRustTexture (const std::filesystem::path& Root)
{
	return WriteProjectFile(Root, "Textures/Rust.tga", MakeStageTga(31u).View(), FRT_STAGE_RUST_TEXTURE_GUID)
		? MaterialIdOf(FRT_STAGE_RUST_TEXTURE_GUID)
		: SAssetId64 {};
}

// The engine-like exit of decision 16 over a texture the "GPU scene" claimed (Claim): released or held at the exit, then the
// exit barrier and ShutDown (bBarrier), or ShutDown alone; the exit's lines in Capture.
void ClaimAndExit (SStageWorld& World, SAssetId64 Texture, bool bRelease, bool bBarrier, test::CLogCapture& Capture)
{
	SStagePool pool(World);
	CStreamableHandle claim = World.Manager().Request(std::span<const SAssetId64>(&Texture, 1u), ELoadPriority::Normal);
	ASSERT_TRUE(World.FramesUntil([&] { return claim.IsComplete(); }));
	ASSERT_FALSE(claim.HasFailures());
	ASSERT_TRUE(pool.Pool.GetSlotState(claim.GetSlot()).bQueued);
	if (bRelease)
	{
		claim.Release();   // CEngine::UnloadGameModuleForExit: CRenderer::ReleaseAssetClaims first
	}
	Capture.Clear();
	if (bBarrier)
	{
		World.Stage->UnloadGameModuleForExit(World.Module);
	}
	claim.Release();
	pool.Detach();
	World.Stage->ShutDown();
}
}


// Decisions 16 and 31 through the exit barrier: the pool's claims released before it (CEngine::UnloadGameModuleForExit
// releases the GPU scene's first) leave `exit: released 0 game payloads, 0 leaked`, the pool's textures line comes while
// the renderer still has it installed (`claimed 1 (distinct), published 0 (distinct)`: no GPU tick ran), and the renderer's
// detach leaves the stage to shut down. A claim still held at the barrier is the one leak, naming the texture.
TEST_F(AssetStageTest, AnEngineLikeStageWhoseTextureClaimsAreReleasedFirstExitsThroughTheBarrierWithNoLeak)
{
	UseMemoryPool();
	const SAssetId64 rust = WriteRustTexture(Tree->Root);
	ASSERT_TRUE(rust.IsValid());
	Start();
	test::CLogCapture capture;
	ClaimAndExit(*World, rust, true, true, capture);
	EXPECT_EQ(CountLines(capture, "exit: released 0 game payloads, 0 leaked"), 1u) << DescribeLines(capture).CStr();
	EXPECT_EQ(
		CountLines(
			capture,
			"[assets] textures: claimed 1 (distinct), published 0 (distinct), replaced 0, failed 0, issue-order breaks 0, "
			"claim-order breaks 0, uploaded 0.0 MiB, peak staging "),
		1u)
		<< DescribeLines(capture).CStr();

	// The same with the claim still held at the barrier: the one leak, the texture named.
	World.reset();
	World = std::make_unique<SStageWorld>(Tree->Root);
	Start();
	test::CLogCapture held;
	ClaimAndExit(*World, rust, false, true, held);
	EXPECT_EQ(CountLines(held, "exit: released 0 game payloads, 1 leaked"), 1u) << DescribeLines(held).CStr();
	EXPECT_EQ(CountLines(held, "leaked 1 public ref(s) of /Project/Textures/Rust.tga"), 1u)
		<< DescribeLines(held).CStr();
}

// The other exit path: ShutDown with no exit barrier before it (a host that skipped it; Release's monolithic exit prints the
// line there too), after the renderer's detach: the released claim is no leak, and no pool is installed by then, so no
// textures line.
TEST_F(AssetStageTest, AnEngineLikeStageWhoseTextureClaimsAreReleasedFirstShutsDownWithNoLeakWithoutTheBarrier)
{
	UseMemoryPool();
	const SAssetId64 rust = WriteRustTexture(Tree->Root);
	ASSERT_TRUE(rust.IsValid());
	Start();
	test::CLogCapture capture;
	ClaimAndExit(*World, rust, true, false, capture);
	EXPECT_EQ(CountLines(capture, "exit: released 0 game payloads, 0 leaked"), 1u) << DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "[assets] textures:"), 0u)
		<< "the renderer detached first: " << DescribeLines(capture).CStr();
}


namespace
{
/**
 * What CRenderer::AttachAssets does with the GPU scene's pools (M8 decision 16, M9a decision 24), over the fake devices:
 * Attach registers, attaches and installs the GpuTextures pool, then the GpuGeometry pool; Detach is the renderer's detach
 * after the scene dropped its claims and uses - each pool drained in registration order, the pump until idle (full pumps),
 * unregistered, uninstalled, every resource released.
 */
struct SStagePools
{
	explicit SStagePools (SStageWorld& InWorld)
		: World(InWorld)
	{
		CStreamableManager::CEngineAccess engine = test::CStreamableTestAccess::Engine(World.Manager());
		Textures.Initialize(TextureDevice);
		engine.RegisterPool(Textures);
		Textures.Attach(engine.GetIoDispatcher(), World.Manager().GetDesc().Gpu);
		InstalledTextures.emplace(Textures);
		Geometry.Initialize(GeometryDevice);
		engine.RegisterPool(Geometry);
		Geometry.Attach(engine.GetIoDispatcher(), World.Manager().GetDesc().Gpu);
		InstalledGeometry.emplace(Geometry);
	}

	~SStagePools () { Detach(); }

	void Detach ()
	{
		if (!InstalledGeometry.has_value())
		{
			return;
		}
		(void)Textures.DrainForDetach(10.0);
		(void)Geometry.DrainForDetach(10.0);
		(void)World.Manager().PumpUntil([&] { return World.Manager().IsIdle(); }, 10.0, EPumpScope::Frame);
		CStreamableManager::CEngineAccess engine = test::CStreamableTestAccess::Engine(World.Manager());
		engine.UnregisterPool(Textures);
		InstalledTextures.reset();
		Textures.ReleaseAll();
		engine.UnregisterPool(Geometry);
		InstalledGeometry.reset();
		Geometry.ReleaseAll();
	}

	SStageWorld& World;
	test::CFakeTextureDevice TextureDevice;
	graphics::CGpuTexturePool Textures;
	std::optional<CScopedTexturePool> InstalledTextures;
	test::CFakeGeometryDevice GeometryDevice;
	graphics::CGpuGeometryPool Geometry;
	std::optional<CScopedGeometryPool> InstalledGeometry;
};


/**
 * The engine-like exit over models (M9a decisions 24, 25, 34, 44; M8 decision 16): two transient models a world builds
 * (SRenderModel::FromMesh of Demo's unit cube and a sphere) while the pools are installed - their meshes admitted at
 * Finalize - and a GPU use of each (the scene's first draw; no GPU tick runs, so nothing is written); then the world's
 * handles go (bRelease: the world dropped before the exit) or stay, the exit barrier and ShutDown (bBarrier), or ShutDown
 * alone after the renderer's detach; the exit's lines in Capture.
 */
void DrawModelsAndExit (SStageWorld& World, bool bRelease, bool bBarrier, test::CLogCapture& Capture)
{
	SStagePools pools(World);
	std::vector<TAssetPtr<graphics::SRenderModel>> models;
	models.push_back(graphics::SRenderModel::FromMesh(graphics::mesh::GenerateCube(Vector3f(1.0f), 1u)));
	models.push_back(graphics::SRenderModel::FromMesh(graphics::mesh::GenerateSphere(0.3f, 8u, 8u)));
	for (const TAssetPtr<graphics::SRenderModel>& model : models)
	{
		ASSERT_TRUE(model.IsReady());
		ASSERT_TRUE(pools.Geometry.GetSlotState(model->Mesh.Handle).bAdmitted)
			<< "its mesh was admitted at its Finalize";
		pools.Geometry.AddGpuUse(model->Mesh.Handle);
	}
	ASSERT_EQ(pools.Geometry.GetStats().UsedTransient, 2u);
	if (bRelease)
	{
		models.clear();   // the world goes before the exit
	}
	else
	{
		models.pop_back();   // one model still held at the exit
	}
	Capture.Clear();
	if (bBarrier)
	{
		World.Stage->UnloadGameModuleForExit(World.Module);
	}
	models.clear();
	pools.Detach();
	World.Stage->ShutDown();
}
}


// M9a decision 44 and M8 decision 16 through the exit barrier with models: a world's transient models dropped before it
// leave `exit: released 0 game payloads, 0 leaked`, and the geometry line comes while the renderer still has the pool
// installed (`used 2 (cooked 0, transient 2), published 0`: no GPU tick ran). A model still held at the barrier is the one
// leak (a transient has no name: the line names its id).
TEST_F(AssetStageTest, AnEngineLikeStageWithModelsWhoseWorldWentFirstExitsThroughTheBarrierWithNoLeak)
{
	UseMemoryPool();
	Start();
	test::CLogCapture capture;
	DrawModelsAndExit(*World, true, true, capture);
	EXPECT_EQ(CountLines(capture, "exit: released 0 game payloads, 0 leaked"), 1u) << DescribeLines(capture).CStr();
	EXPECT_EQ(
		CountLines(
			capture,
			"geometry: used 2 (cooked 0, transient 2), published 0, replaced 0, released 0 (lru 0), kept 0.0 MiB, uploaded 0.0 MiB"),
		1u)
		<< DescribeLines(capture).CStr();

	World.reset();
	World = std::make_unique<SStageWorld>(Tree->Root);
	Start();
	test::CLogCapture held;
	DrawModelsAndExit(*World, false, true, held);
	EXPECT_EQ(CountLines(held, "exit: released 0 game payloads, 1 leaked"), 1u) << DescribeLines(held).CStr();
	EXPECT_EQ(CountLines(held, "leaked 1 public ref(s) of "), 1u) << DescribeLines(held).CStr();
}

// The other exit path with models: ShutDown with no exit barrier, after the renderer's detach: the dropped models are no leak,
// and the geometry line comes from ShutDown with no pool installed by then (zeros but the imports).
TEST_F(AssetStageTest, AnEngineLikeStageWithModelsWhoseWorldWentFirstShutsDownWithNoLeakWithoutTheBarrier)
{
	UseMemoryPool();
	Start();
	test::CLogCapture capture;
	DrawModelsAndExit(*World, true, false, capture);
	EXPECT_EQ(CountLines(capture, "exit: released 0 game payloads, 0 leaked"), 1u) << DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "geometry: used 0 (cooked 0, transient 0), published 0"), 1u)
		<< "the renderer detached first: " << DescribeLines(capture).CStr();
}
#endif

// M9a decision 37: a stage with no geometry pool installed (a headless host's: no renderer) loads a model CPU-only - FromMesh's
// model is Ready, its mesh's payload holds the streams in CPU memory, frt.Mesh answers no pool - and its exit leaks nothing.
TEST_F(AssetStageTest, AStageWithNoGeometryPoolLoadsAModelCpuOnlyAndItsExitLeaksNothing)
{
	UseMemoryPool();
	Start();
	ASSERT_EQ(GetInstalledGeometryPool(), nullptr);
	test::CLogCapture capture;
	{
		const TAssetPtr<graphics::SRenderModel> model =
			graphics::SRenderModel::FromMesh(graphics::mesh::GenerateCube(Vector3f(1.0f), 1u));
		ASSERT_TRUE(model.IsReady());
		const TAssetPtr<graphics::SMesh> mesh = model->Mesh.Resolve();
		ASSERT_TRUE(mesh.IsReady());
		EXPECT_EQ(mesh->Vertices.size(), 24u) << "the cube's streams in CPU memory";
		EXPECT_EQ(mesh->Indices.size(), 36u);
		EXPECT_EQ(mesh->RtVertices.size(), 24u * SRtVertexBytes);
		EXPECT_EQ(GetMeshAssetType().GetPool(), nullptr) << "no pool: the mesh's slot is CpuData's alone";
		EXPECT_EQ(model->Materials.size(), 1u);
	}
	World->Exit();
	EXPECT_EQ(CountLines(capture, "exit: released 0 game payloads, 0 leaked"), 1u) << DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "LOAD00"), 0u) << DescribeLines(capture).CStr();
}

// M8 decisions 4 and 34: a stage with no GPU pool installed (a headless host's: no renderer) fails a texture request, and
// says why once - LOAD001 "frt.Texture has no GPU pool in this host" from the texture type's Finalize; a second request of
// the failed texture adds no line. In Development-Headless the build is refused first (the Texture builder needs an RHI the
// target lacks), so the request fails without a build and without that line.
TEST_F(AssetStageTest, AStageWithNoTexturePoolFailsATextureRequestOnceSayingNoGpuPoolIsInstalled)
{
	UseMemoryPool();
	ASSERT_TRUE(WriteProjectFile(
		Tree->Root, "Textures/Rust.tga", MakeStageTga(31u).View(), "06cdafb1324e4f5aa162738495a607ce"));
	const SAssetId64 rust = MaterialIdOf("06cdafb1324e4f5aa162738495a607ce");
	Start();
	ASSERT_EQ(GetInstalledTexturePool(), nullptr);
	test::CLogCapture capture;
	CStreamableHandle first = World->Manager().Request(std::span<const SAssetId64>(&rust, 1u), ELoadPriority::Normal);
	ASSERT_TRUE(World->FramesUntil([&] { return first.IsComplete(); }));
	EXPECT_TRUE(first.HasFailures());
	CStreamableHandle second = World->Manager().Request(std::span<const SAssetId64>(&rust, 1u), ELoadPriority::Normal);
	ASSERT_TRUE(World->FramesUntil([&] { return second.IsComplete(); }));
	EXPECT_TRUE(second.HasFailures());
#if !defined(FRT_HEADLESS)
	EXPECT_EQ(CountLines(capture, "frt.Texture has no GPU pool in this host"), 1u) << DescribeLines(capture).CStr();
#else
	EXPECT_EQ(CountLines(capture, "frt.Texture has no GPU pool in this host"), 0u) << DescribeLines(capture).CStr();
#endif
	first.Release();
	second.Release();
	World->Exit();
}

// Decisions 23 and 26 through the editor's documents: an unsaved edit of an open material document builds its working copy
// transiently (CAssetStage::UpdateTransientBuilds) and reloads the material - a payload swap into the same slot,
// ContentVersion + 1 (M9a decision 33), the new value through the handle the world holds - while the file is unchanged;
// an undo back to the file's bytes publishes the file's tree again.
TEST_F(AssetStageTest, AnUnsavedEditOfAMaterialDocumentReloadsTheLiveMaterialThroughATransientBuildAndAnUndoRestoresIt)
{
	UseMemoryPool();
	ASSERT_TRUE(WriteMaterials(Tree->Root));
	Start();
	TAssetPtr<graphics::SMaterial> brick;
	{
		SLoadingPhaseScope phase = World->Manager().BeginLoadingPhase("BuildWorld");
		brick = World->Assets().LoadNow<graphics::SMaterial>(BrickRef);
		ASSERT_TRUE(phase.End(30.0));
	}
	ASSERT_TRUE(brick.IsReady());
	ASSERT_EQ(brick->Roughness, 0.25f);
	const HAsset brickSlot = brick.GetHandle().Handle;
	const uint32 loadedVersion = assets::detail::GetContentVersion(brickSlot);
	const std::optional<std::vector<uint8>> fileBefore =
		platform::ReadFileBytesUncached(MaterialFileOf(Tree->Root, "Brick"));
	ASSERT_TRUE(fileBefore.has_value());

	CAssetStage& stage = *World->Stage;
	CStageDocumentHost host(*stage.GetAssetRegistry());
	CDocumentSet documents(&host);
	const SAssetId brickId { SGuid::Parse(FRT_STAGE_BRICK_GUID).value_or(SGuid {}), 0u };
	SDiagnostic problem;
	CDataDocument* document = documents.Open(brickId, "/Project/Materials/Brick.frt", &problem);
	ASSERT_NE(document, nullptr) << problem.Message.CStr();
	ASSERT_FALSE(document->IsReadOnly()) << document->GetReadOnlyReason().CStr();
	const auto apply = [&]
	{
		const bool bApplied = World->FramesUntil([&]
		{
			(void)documents.ApplyPending();
			return !documents.HasPending();
		});
		stage.UpdateTransientBuilds(documents);
		return bApplied;
	};
	reflect::SReflectedEdit edit;
	edit.Op = reflect::EReflectedEditOp::Set;
	edit.FieldPath = "roughness";
	ASSERT_TRUE(reflect::ParseYaml("0.75", edit.Value));
	documents.Enqueue(SAssetCommand { brickId, edit });
	ASSERT_TRUE(apply());
	ASSERT_TRUE(document->IsDirty());
	ASSERT_TRUE(World->FramesUntil([&] { return brick->Roughness == 0.75f; })) << brick->Roughness;
	EXPECT_GT(assets::detail::GetContentVersion(brickSlot), loadedVersion)
		<< "a reload swaps the payload: ContentVersion + 1";
	EXPECT_EQ(brick.GetHandle().Handle, brickSlot) << "into the same slot";
	EXPECT_TRUE(platform::ReadFileBytesUncached(MaterialFileOf(Tree->Root, "Brick")) == fileBefore)
		<< "an unsaved edit writes no file";

	const uint32 editedVersion = assets::detail::GetContentVersion(brickSlot);
	documents.RequestUndo(brickId);
	ASSERT_TRUE(apply());
	EXPECT_FALSE(document->IsDirty());
	ASSERT_TRUE(World->FramesUntil([&] { return brick->Roughness == 0.25f; }))
		<< "the file's tree again: " << brick->Roughness;
	EXPECT_GT(assets::detail::GetContentVersion(brickSlot), editedVersion);
	brick.Reset();
	documents.ShutDown();
	World->Exit();
}

// Decisions 24 and 25 across a schema change: after a module reload that changes the schema of edited documents' type
// (base -> field: TestGame.Weapon gains Weight, so its SchemaHashCook moves), the build service never serves their unsaved
// transient builds made for the old schema, which would not decode - neither to the held Rifle, resumed before the
// dirty-documents hook runs, nor to the Pistol, which nothing held, loaded right after the hook as the editor's BuildWorld
// loads its scene. Each loads its edit built again for the new schema: no LOAD001, no Failed change. (The held Rifle may
// show its saved Damage until that build lands: its old one cannot decode, and the hook runs after the resume restarted it.)
TEST_F(AssetStageTest, AReloadThatChangesAnEditedDocumentsSchemaNeverServesItsOldTransientBuild)
{
	Start();
	SHeldWorld held(*World);
	ASSERT_TRUE(held.Load());
	CAssetStage& stage = *World->Stage;
	CBuildService& service = *stage.GetBuildService();
	CStageDocumentHost host(*stage.GetAssetRegistry());
	CDocumentSet documents(&host);
	const SAssetId rifleId { RifleRef.Guid, 0u };
	const SAssetId pistolId { PistolRef.Guid, 0u };
	SDiagnostic problem;
	ASSERT_NE(documents.Open(rifleId, RifleRef.Path, &problem), nullptr) << problem.Message.CStr();
	ASSERT_NE(documents.Open(pistolId, PistolRef.Path, &problem), nullptr) << problem.Message.CStr();
	for (const auto& [id, damage] :
		{ std::pair<SAssetId, FStringView> { rifleId, "42" }, std::pair<SAssetId, FStringView> { pistolId, "43" } })
	{
		reflect::SReflectedEdit edit;
		edit.Op = reflect::EReflectedEditOp::Set;
		edit.FieldPath = "Damage";
		ASSERT_TRUE(reflect::ParseYaml(damage, edit.Value));
		documents.Enqueue(SAssetCommand { id, edit });
	}
	ASSERT_TRUE(World->FramesUntil([&]
	{
		(void)documents.ApplyPending();
		return !documents.HasPending();
	}));
	stage.UpdateTransientBuilds(documents);
	ASSERT_TRUE(World->FramesUntil([&]
	{
		return service.IsIdle() && World->Assets().IsIdle() && DamageOf(held.Rifle) == 42;
	})) << DamageOf(held.Rifle).value_or(-1);

	uint32 hookRuns = 0u;
	stage.SetDirtyDocumentsHook([&]
	{
		++hookRuns;
		stage.UpdateTransientBuilds(documents, true);
	});
	test::CLogCapture capture;
	ASSERT_TRUE(World->Reload("field").IsEmpty());
	EXPECT_EQ(hookRuns, 1u);
	CLoadSet scene("Scene");
	scene.Preload({ PistolRef });
	ASSERT_TRUE(scene.WaitUntilComplete(30.0));
	const HAsset pistol = assets::detail::FindLoaded(GetIdOf(PistolRef));
	EXPECT_TRUE(assets::detail::IsReady(pistol)) << DescribeLines(capture).CStr();
	EXPECT_EQ(DamageOf(pistol), 43) << "the edit, built again for the new schema, as soon as the load completes";
	FString failed;
	ASSERT_TRUE(World->FramesUntil([&]
	{
		for (const SStreamableChange& change : World->Manager().GetChanges())
		{
			if (change.Change == EAssetChange::Failed)
			{
				failed.AppendFormat("{:016x} ", change.Id.Value);
			}
		}
		return service.IsIdle() && World->Assets().IsIdle() && DamageOf(held.Rifle) == 42;
	})) << DamageOf(held.Rifle).value_or(-1);
	EXPECT_TRUE(failed.IsEmpty()) << "Failed changes: " << failed.CStr();
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u) << DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "cooked for another schema"), 0u);
	EXPECT_TRUE(assets::detail::IsReady(held.Rifle));
	EXPECT_EQ(DamageOf(pistol), 43);
	stage.SetDirtyDocumentsHook({});
	documents.ShutDown();
}
// ---------------- A game asset type (module ABI 10, M9a decisions 7 and 8; piece R9b) ----------------

// Decisions 7 and 8 end to end, through the real game DLL and a dev stage: Core-TestGame registers the game asset type
// TestGame.Tally (its document type TestGame.TallyData, its builder Test.Tally) through ABI 10's registrar. A document of it
// builds through the game builder and loads through the module's own IAssetType: the slot is of that type's index and its
// payload, made by the module's code, names the module's type object. The module reloaded (the barrier releases the type
// and unbinds the held slot; the new image registers it again, the same index rebound by name), the held slot loads again
// in place through the new image's object (ContentVersion + 1, the same Count); a fresh request gets that slot; and the
// exit leaks nothing. Seen to fail with the module's Finalize ignoring the decoded Count (both Count checks).
TEST_F(AssetStageTest, AGameAssetTypeLoadsThroughItsModuleAndAgainInItsSlotThroughTheReloadedModule)
{
	UseMemoryPool();
	constexpr FStringLiteral TallyGuid = "7a11e5c0b4d24e6f9a8b7c6d5e4f3a21";
	ASSERT_TRUE(WriteProjectFile(
		Tree->Root, "Лічильники/Сім.frt", FString::Format("$type: {}\nCount: 7\n", test_game::TallyDataTypeName).View(),
		TallyGuid));
	Start();
	const std::optional<EAssetTypeIndex> index = CAssetTypeRegistry::Get().Find(test_game::TallyAssetTypeName);
	ASSERT_TRUE(index.has_value()) << "the module registered TestGame.Tally";
	const CSlotTable& table = SStageWorld::Table();
	const SAssetId64 id = MaterialIdOf(TallyGuid);
	const auto tallyOf = [&] (HAsset Slot) { return static_cast<const test_game::STally*>(table.GetPayload(Slot)); };

	CStreamableHandle held = World->Manager().Request(std::span<const SAssetId64>(&id, 1u), ELoadPriority::Normal);
	ASSERT_TRUE(World->FramesUntil([&] { return held.IsComplete(); }));
	ASSERT_FALSE(held.HasFailures());
	const HAsset slot = held.GetSlot();
	ASSERT_EQ(table.GetState(slot), EAssetState::Ready);
	EXPECT_EQ(table.GetAssetType(slot), *index) << "the game type's slot";
	ASSERT_NE(tallyOf(slot), nullptr);
	EXPECT_EQ(tallyOf(slot)->Count, 7) << "built by Test.Tally, decoded by the module";
	EXPECT_TRUE(World->Module.GetImage().Contains(tallyOf(slot)->LoadedBy))
		<< "finalized by the module's own type object";
	const uint32 version = table.GetContentVersion(slot);

	ASSERT_TRUE(World->Reload("base").IsEmpty());
	EXPECT_EQ(CAssetTypeRegistry::Get().Find(test_game::TallyAssetTypeName), index) << "rebound under the same index";
	ASSERT_TRUE(World->FramesUntil([&]
	{
		return table.GetState(slot) == EAssetState::Ready && table.GetContentVersion(slot) > version;
	})) << "the held slot loads again after the reload";
	EXPECT_EQ(held.GetSlot(), slot) << "in its slot";
	EXPECT_EQ(table.GetContentVersion(slot), version + 1u);
	ASSERT_NE(tallyOf(slot), nullptr);
	EXPECT_EQ(tallyOf(slot)->Count, 7);
	EXPECT_TRUE(World->Module.GetImage().Contains(tallyOf(slot)->LoadedBy))
		<< "finalized by the reloaded image's type object";

	CStreamableHandle again = World->Manager().Request(std::span<const SAssetId64>(&id, 1u), ELoadPriority::Normal);
	ASSERT_TRUE(World->FramesUntil([&] { return again.IsComplete(); }));
	EXPECT_FALSE(again.HasFailures());
	EXPECT_EQ(again.GetSlot(), slot) << "a fresh request gets the same slot";
	held.Release();
	again.Release();
	test::CLogCapture capture;
	World->Exit();
	EXPECT_EQ(CountLines(capture, "exit: released"), 1u) << DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, " 0 leaked"), 1u) << DescribeLines(capture).CStr();
}


// ---------------- M9c (piece R): the stage's external tools (decisions 14, 17, 18, 30, 38, 40) ----------------


namespace
{
// The fake tool as the seam's tool for a case's body: withdrawn (the tools reset) before the fake goes, however the body ends,
// so the world's teardown - a module barrier, a shutdown, which reach the tools - never meets a dangling seam.
struct SToolSeam
{
	explicit SToolSeam (FStringLiteral Name)
		: Tool(Name)
	{
		CExternalTools::Get().SetToolForTest(&Tool);
	}

	~SToolSeam () { CExternalTools::Get().ResetForTest(); }
	SToolSeam (const SToolSeam&) = delete;
	SToolSeam& operator= (const SToolSeam&) = delete;

	test::CFakeExternalTool Tool;
};


// The `[assets] tools: located ...` teardown lines a capture holds.
std::vector<FString> ToolCounterLines (const test::CLogCapture& Capture)
{
	std::vector<FString> lines;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		if (entry.Text.StartsWith("tools: located "))
		{
			lines.push_back(entry.Text);
		}
	}
	return lines;
}
}


// StartUp configures the process's tools from the config - -Tools:BlenderExe= (a command line's override, here the config's),
// ToolIdleExitSec, ToolTimeoutSec - and the stage's DDC root, with one Blender process whatever was configured before (3
// here, as AssetTool may); ShutDown stops a tool's running process and logs the counters line once, its values the tools'
// counters then. Seen failing with the stage's Configure removed (BlenderProcesses 3, the exe empty), and with ShutDown's
// CExternalTools::Shutdown removed (the fake's Shutdown count 0: the AbortRunning its drain makes first ends the fake's
// process too, so only the count tells them apart).
TEST_F(AssetStageTest, TheStageConfiguresTheToolsFromTheConfigAndItsDdcAndShutsThemDownAtExit)
{
	SToolSettings before;
	before.BlenderProcesses = 3u;
	CExternalTools::Get().Configure(before);
	const FString missing = FString::FromPath(Tree->Root / FStringView("Немає Blender 无/blender.exe").ToPath());
	World->Config.SetOverride("Tools", "BlenderExe", missing.View());
	World->Config.SetOverride("Tools", "ToolIdleExitSec", "7");
	World->Config.SetOverride("Tools", "ToolTimeoutSec", "9");
	Start();
	const SToolSettings& tools = World->Stage->GetToolSettings();
	EXPECT_EQ(tools.BlenderExe, missing);
	EXPECT_EQ(tools.BlenderProcesses, 1u);
	EXPECT_EQ(tools.IdleExitSec, 7u);
	EXPECT_EQ(tools.TimeoutSec, 9u);
	EXPECT_EQ(tools.DdcRoot, World->Ddc.GetRoot());
	const SToolStatus blender = CExternalTools::Get().GetStatus("Blender");
	EXPECT_EQ(blender.ProcessLimit, 1u) << "the stage's settings, not the ones configured before";
	EXPECT_FALSE(blender.bAvailable);

	SToolSeam seam("FakeTool");
	test::CFakeExternalTool& fake = seam.Tool;
	fake.SetColdCache(true);
	CExternalTools::Get().SetToolForTest(&fake);
	ASSERT_TRUE(CExternalTools::Get().EnsureIdentity("FakeTool").has_value());
	ASSERT_TRUE(fake.IsProcessRunning()) << "the premise: a process of the tool runs";
	test::CLogCapture capture;
	ASSERT_EQ(fake.GetShutdowns(), 0u);
	World->Exit();
	EXPECT_FALSE(fake.IsProcessRunning()) << "stopped at the stage's shutdown";
	EXPECT_EQ(fake.GetShutdowns(), 1u) << "the stage's ShutDown stopped the tools (CExternalTools::Shutdown)";
	const SExternalToolCounters counters = CExternalTools::Get().GetCounters();
	const std::vector<FString> lines = ToolCounterLines(capture);
	ASSERT_EQ(lines.size(), 1u) << DescribeLines(capture).CStr();
	EXPECT_EQ(
		lines[0],
		FString::Format(
			"tools: located {} started {} exports {} retries {} kills {}", counters.Locates, counters.Starts,
			counters.Exports, counters.Retries, counters.Kills));
}

// A host whose mounts hold no file of a tool importer never asks a tool's status: its stage logs no tool line and its counters
// line says located 0, started 0.
TEST_F(AssetStageTest, AStageWithNoToolImportersFileLocatesNoTool)
{
	SToolSeam seam("Blender");
	test::CFakeExternalTool& fake = seam.Tool;
	test::CLogCapture capture;
	Start();
	ASSERT_TRUE(World->WaitIdle());
	World->Exit();
	EXPECT_EQ(fake.GetLocates(), 0u) << "no file asked for it";
	EXPECT_EQ(CountLines(capture, "tools: Blender"), 0u);
	const std::vector<FString> lines = ToolCounterLines(capture);
	ASSERT_EQ(lines.size(), 1u);
	EXPECT_TRUE(lines[0].StartsWith("tools: located 0 started 0 ")) << lines[0].CStr();
}

// Decision 38's watch: a Reconfigure that flips a tool's availability makes the next asset tick analyze again every record of
// the importers that run it - once, exactly that file - and decision 40's line names the tool once, when its importer's first
// record committed. Seen failing with the watch removed from Pump (nothing analyzed again).
TEST_F(AssetStageTest, AReconfigureThatFlipsAToolsAvailabilityAnalyzesItsImportersRecordsOnce)
{
	using namespace test::tool_records;
	CScopedToolRecords records;
	ASSERT_TRUE(records.IsRegistered());
	const FStringView boatPath = "/Project/Флот/Човен.rtool";
	const FStringView boatText = "label hull\n";
	ASSERT_TRUE(WriteText(ProjectDirOf(Tree->Root) / "Content" / FStringView("Флот/Човен.rtool").ToPath(), boatText));
	const std::span<const uint8> bytes = boatText.AsBytes();
	ToolLabels().Set(boatPath, std::vector<uint8>(bytes.begin(), bytes.end()), { FString("hull") });
	test::CLogCapture capture;
	Start();
	CAssetRegistry& registry = *World->Stage->GetAssetRegistry();
	ASSERT_TRUE(World->FramesUntil([&] { return registry.IsIdle(); }));
	ASSERT_EQ(FindStoredFile(registry.Live(), boatPath)->ImportStatus, EImportStatus::Analyzed);
	EXPECT_EQ(CountLines(capture, "tools: FakeTool "), 1u) << DescribeLines(capture).CStr();

	const uint32 analyzes = ToolRecordsState().Analyzes.load();
	records.Tool.SetMissing();
	CExternalTools::Get().Reconfigure(World->Stage->GetToolSettings());
	ASSERT_TRUE(World->FramesUntil([&] { return ToolRecordsState().Analyzes.load() > analyzes && registry.IsIdle(); }));
	for (uint32 i = 0u; i < 8u; ++i)
	{
		World->Frame();
	}
	EXPECT_EQ(ToolRecordsState().Analyzes.load(), analyzes + 1u) << "once, the boat alone";
	EXPECT_EQ(FindStoredFile(registry.Live(), boatPath)->ImportStatus, EImportStatus::ImporterUnavailable);
	EXPECT_EQ(
		CountLines(capture, "tools: FakeTool is unavailable now: 1 file(s) of Test.ToolRecords analyzed again"), 1u)
		<< DescribeLines(capture).CStr();

	records.Tool.SetFound();
	CExternalTools::Get().Reconfigure(World->Stage->GetToolSettings());
	ASSERT_TRUE(
		World->FramesUntil([&] { return ToolRecordsState().Analyzes.load() > analyzes + 1u && registry.IsIdle(); }));
	for (uint32 i = 0u; i < 8u; ++i)
	{
		World->Frame();
	}
	EXPECT_EQ(ToolRecordsState().Analyzes.load(), analyzes + 2u);
	EXPECT_EQ(FindStoredFile(registry.Live(), boatPath)->ImportStatus, EImportStatus::Analyzed);
	EXPECT_EQ(CountLines(capture, "tools: FakeTool "), 1u + 2u) << "the first line, then one per flip";
	World->Exit();
}


namespace
{
// A command that has something to plan: Hero moved.
[[nodiscard]] SAssetCommand MakeMoveOfHero ()
{
	SAssetCommand command;
	command.Kind = AssetCommandKind_E::Move;
	AssetCommandItem_D& item = command.Items.emplace_back();
	item.Asset = SAssetId { HeroRef.Guid };
	item.To = "/Project/Data/Moved.frt";
	return command;
}
}


TEST_F(AssetStageTest, TheEditorsCommandsArePlannedByThePumpFromTheirStartToTheirStop)
{
	SStageWorld::SOptions options;
	options.bWatcher = true;
	Start(options);
	CAssetStage& stage = *World->Stage;
	EXPECT_EQ(stage.GetAssetCommands(), nullptr) << "only a host that asks has them";
	EXPECT_EQ(stage.GetVcsStatusTable(), nullptr);
	EXPECT_EQ(stage.GetCodeUses(), nullptr);
	const uint32 subscriptions = World->Watcher->GetStats().Subscriptions;

	ASSERT_TRUE(stage.StartAssetCommands({}));
	AssetCommands_T* const commands = stage.GetAssetCommands();
	ASSERT_NE(commands, nullptr);
	EXPECT_NE(stage.GetVcsStatusTable(), nullptr);
	EXPECT_NE(stage.GetCodeUses(), nullptr);
	EXPECT_EQ(World->Watcher->GetStats().Subscriptions, subscriptions + 1u) << "the project's Source/";
	EXPECT_FALSE(stage.StartAssetCommands({})) << "they are there";
	EXPECT_EQ(stage.GetAssetCommands(), commands);

	const uint64 ticket = commands->RequestPlan(MakeMoveOfHero());
	EXPECT_TRUE(World->FramesUntil([&] { return commands->GetPlan(ticket) != nullptr; }));

	stage.StopAssetCommands();
	EXPECT_EQ(stage.GetAssetCommands(), nullptr);
	EXPECT_EQ(stage.GetVcsStatusTable(), nullptr);
	EXPECT_EQ(stage.GetCodeUses(), nullptr);
	EXPECT_EQ(World->Watcher->GetStats().Subscriptions, subscriptions);
	stage.StopAssetCommands();
	World->Frame();
	EXPECT_TRUE(stage.StartAssetCommands({})) << "another editor over the same stage";
	World->Exit();
}

// What the project's source code names, from the stage's start to the frame after a file of it changed on disk.
TEST_F(AssetStageTest, TheStagesTableOfTheSourceCodeFollowsItsFiles)
{
	const std::filesystem::path sources = ProjectDirOf(Tree->Root) / "Source";
	ASSERT_TRUE(platform::WriteFileText(
		sources / "Hero.cpp", "auto Hero = FRT_ASSET(\"" FRT_STAGE_HERO_GUID "\", \"/Project/Data/Hero.frt\");\n"));
	SStageWorld::SOptions options;
	options.bWatcher = true;
	Start(options);
	ASSERT_TRUE(World->Stage->StartAssetCommands({}));
	const CodeUses_T* const code = World->Stage->GetCodeUses();
	ASSERT_NE(code, nullptr);
	const SAssetId hero { HeroRef.Guid, 0u };
	EXPECT_TRUE(World->FramesUntil([&] { return code->FindUsesOf(hero).size() == 1u; }));

	ASSERT_TRUE(platform::WriteFileText(sources / "Enemy.h", "auto Enemy = FRT_ASSET(\"/Project/Data/Hero.frt\");\n"));
	EXPECT_TRUE(World->FramesUntil([&]
	{
		World->Watcher->Pump();   // the engine's part of a frame
		return code->FindUsesOf(hero).size() == 2u;
	}));
	World->Exit();
}

// "Edit engine content" is for the next start, by way of the user's settings, and a scripted run has none of it.
TEST_F(AssetStageTest, AskedToEditTheEnginesContentTheNextStartDoesAndAScriptedRunNever)
{
	const std::filesystem::path settings = ProjectDirOf(Tree->Root) / "Local" / "UserSettings.ini";
	ASSERT_TRUE(platform::WriteFileText(settings, "[Audio]\nMasterVolume=0.5\n"));
	const auto start = [&] (bool bScripted)
	{
		World->Exit();
		World->Config.ResetUserLayer();
		ASSERT_TRUE(World->Config.LoadLayer(config::EConfigLayer::User, settings));
		if (bScripted)
		{
			CAutomation::ApplyScriptedRunRules(World->Config, ProjectDirOf(Tree->Root), EngineDirOf(Tree->Root));
		}
		Start();
	};
	start(false);
	EXPECT_FALSE(World->Stage->IsEngineOwnerMode()) << "a project beside the engine";
	const std::filesystem::path lock = EngineDirOf(Tree->Root) / "Local" / "Assets" / "Owner.lock";
	EXPECT_FALSE(std::filesystem::exists(lock));
	ASSERT_TRUE(CAssetStage::RequestEngineOwnerMode(World->Config));
	EXPECT_FALSE(World->Stage->IsEngineOwnerMode()) << "not in this run";

	start(false);
	EXPECT_TRUE(World->Stage->IsEngineOwnerMode());
	EXPECT_TRUE(std::filesystem::exists(lock)) << "it is this process that may write there";
	EXPECT_EQ(World->Config.Get("Audio", "MasterVolume", 0.0f), 0.5f) << "the user's other settings stay";

	start(true);
	EXPECT_FALSE(World->Stage->IsEngineOwnerMode()) << "whatever the user's settings say";
	World->Exit();
}

// Whoever sits in front of a read-only editor is told what keeps it from writing, for the project and for the engine's content.
TEST_F(AssetStageTest, AReadOnlyEditorSaysWhy)
{
	const std::filesystem::path project = ProjectDirOf(Tree->Root);
	const auto start = [&] (std::initializer_list<std::array<const char*, 3>> Settings, bool bWriter = true)
	{
		World->Exit();
		for (const auto& [section, key, value] : Settings)
		{
			World->Config.SetOverride(section, key, value);
		}
		SStageWorld::SOptions options;
		options.bWriter = bWriter;
		Start(options);
	};
	const auto why = [&] (MountId Mount)
	{
		return World->Stage->GetCatalogRegistry()->GetRepairs()->GetNoWriterReason(Mount);
	};
	constexpr const char* kForeign = "/Engine is read-only: it belongs to the engine, not to this project";
	Start();
	EXPECT_EQ(why(EngineMountId), kForeign);

	ASSERT_TRUE(platform::WriteFileText(
		project / "Config" / "Assets.yml", "FormatVersion: 1\nSafety:\n  GuestProcesses: true\n"));
	World->Exit();
	{
		FString owner;
		const std::optional<platform::CExclusiveFileLock> lock = TryTakeOwnerLock(project, &owner);
		ASSERT_TRUE(lock) << owner.CStr();
		Start();
		EXPECT_EQ(
			why(ProjectMountId),
			FString::Format(
				"/Project is read-only: {}. Restart this one when it is closed",
				DescribeOpenElsewhere(GetThisProcessAsOwner().Describe(), "the project")));
		EXPECT_TRUE(why(ProjectMountId).View().Contains(" has the project open (Core-Test, process ")) << "who it is";
		EXPECT_EQ(why(EngineMountId), kForeign);
		World->Exit();
	}
	start({}, false);
	EXPECT_EQ(why(ProjectMountId), "/Project is read-only: this program only reads");
	start({ { "Assets", "ReadOnly", "1" } });
	EXPECT_EQ(why(ProjectMountId), "/Project is read-only: this editor was started to read only");
	start({ { "Automation", "ExitFrame", "100" } });
	EXPECT_EQ(why(ProjectMountId), "/Project is read-only: a scripted run changes nothing");
	World->Exit();
}

// What an earlier run left is finished before there is a window, and the host hears when that begins and when it is over, whether
// it could be finished or not; a start without it hears nothing. (Fails when the end is not told: the editor went on saying that it
// finished something, through the rest of its start.)
TEST_F(AssetStageTest, TheHostHearsWhenAnInterruptedOperationIsFinishedAndWhenThatIsOver)
{
	const std::filesystem::path project = ProjectDirOf(Tree->Root);
	const std::filesystem::path journal = GetOpJournalPath(project);
	std::vector<FString> heard;
	SStageWorld::SOptions options;
	options.OnFinishingAssetOp = [&] (const SAssetOp* Op)
	{
		const bool bThere = std::filesystem::exists(project / u8"Content/Нова");
		heard.push_back(FString::Format("{}{}", Op != nullptr ? Op->Verb.View() : "over", bThere ? ", done" : ""));
	};
	Start(options);
	World->Exit();
	EXPECT_EQ(heard, std::vector<FString> {});

	SOpJournalEntry entry;
	entry.Op = test::meta::MakeOp({ test::meta::PathStep(EAssetOpStep::MakeFolder, "/Project/Нова") });
	entry.Op.Verb = "new-folder";
	ASSERT_TRUE(platform::MakeFolder(journal.parent_path()));
	ASSERT_TRUE(platform::WriteFileBytes(journal, EncodeOpJournalBegin(entry)));
	Start(options);
	World->Exit();
	EXPECT_EQ(heard, (std::vector<FString> { "new-folder", "over, done" }));
}

// With the engine's content open to it, only who else has that open keeps an editor from it.
TEST_F(AssetStageTest, AnEditorOfTheEnginesContentSaysWhoElseHasItOpen)
{
	World->Config.SetOverride("Assets", "EngineWritable", "1");
	FString owner;
	const std::optional<platform::CExclusiveFileLock> lock = TryTakeOwnerLock(EngineDirOf(Tree->Root), &owner);
	ASSERT_TRUE(lock) << owner.CStr();
	Start();
	EXPECT_EQ(
		World->Stage->GetCatalogRegistry()->GetRepairs()->GetNoWriterReason(EngineMountId),
		FString::Format(
			"/Engine is read-only: {}. Restart this one when it is closed",
			DescribeOpenElsewhere(GetThisProcessAsOwner().Describe(), "it")));
	EXPECT_NE(World->Stage->GetCatalogRegistry()->GetRepairs()->GetWriterOf(ProjectMountId), nullptr);
	World->Exit();
}

TEST_F(AssetStageTest, AskedInVainToEditTheEnginesContentNothingOfItStays)
{
	Start();
	const std::filesystem::path local = ProjectDirOf(Tree->Root) / "Local";
	ASSERT_TRUE(platform::WriteFileText(local / "Blocked", "a file where a folder should be"));
	World->Config.SetUserLayerPath(local / "Blocked" / "UserSettings.ini");
	EXPECT_FALSE(CAssetStage::RequestEngineOwnerMode(World->Config));
	EXPECT_FALSE(World->Config.Has("Assets", "EngineWritable")) << "it can be asked for again";

	// Nor does it hide what the project says.
	ASSERT_TRUE(platform::WriteFileText(local / "Game.ini", "[Assets]\nEngineWritable=false\n"));
	ASSERT_TRUE(World->Config.LoadLayer(config::EConfigLayer::Project, local / "Game.ini"));
	EXPECT_FALSE(CAssetStage::RequestEngineOwnerMode(World->Config));
	EXPECT_EQ(World->Config.Get("Assets", "EngineWritable", "none"), "false");

	World->Config.SetUserLayerPath(local / "UserSettings.ini");
	EXPECT_TRUE(CAssetStage::RequestEngineOwnerMode(World->Config));
	EXPECT_TRUE(World->Config.Get("Assets", "EngineWritable", false));
	World->Exit();
}

TEST_F(AssetStageTest, AStageWithNoProjectsRegistryHasNoCommands)
{
	SStageWorld::SOptions options;
	options.bProject = false;
	options.bLoadGame = false;
	Start(options);
	EXPECT_FALSE(World->Stage->StartAssetCommands({}));
	EXPECT_EQ(World->Stage->GetAssetCommands(), nullptr);
	World->Stage->StopAssetCommands();
	World->Exit(false);
}

// The host has not stopped them: the exit does, first of all, while a plan is on its way and the registry stands.
TEST_F(AssetStageTest, AnExitWithAPlanUnderWayEndsTheCommandsAndNoneAreMadeAfterIt)
{
	Start();
	CAssetStage& stage = *World->Stage;
	ASSERT_TRUE(stage.StartAssetCommands({}));
	for (uint32 i = 0u; i < 8u; ++i)
	{
		(void)stage.GetAssetCommands()->RequestPlan(MakeMoveOfHero());
	}
	World->Frame();
	stage.UnloadGameModuleForExit(World->Module);
	EXPECT_EQ(stage.GetAssetCommands(), nullptr);
	EXPECT_EQ(stage.GetVcsStatusTable(), nullptr);
	EXPECT_EQ(stage.GetCodeUses(), nullptr);
	EXPECT_FALSE(stage.StartAssetCommands({})) << "the registry takes no more work";
	World->Exit(false);
}

TEST_F(AssetStageTest, AShutDownWithoutAnExitEndsTheCommandsToo)
{
	Start();
	ASSERT_TRUE(World->Stage->StartAssetCommands({}));
	(void)World->Stage->GetAssetCommands()->RequestPlan(MakeMoveOfHero());
	World->Frame();
	World->Stage->ShutDown();
	EXPECT_EQ(World->Stage->GetAssetCommands(), nullptr);
	World->Exit(false);
}

// Decision 38's baseline: the tool goes after the stage's records were analyzed with it but before the stage's first frame
// (a start failure in a blocking load, a Reconfigure). The watch compares with what the records were analyzed with - the
// resolver saw the tool available at their commit - not with the status when the tool's line is logged, so the first frame
// analyzes the record again and it becomes ImporterUnavailable. A reader's stage, so no meta write rescans the folder (a
// scan catches the record by its stamp's tool term, CToolTerms). Seen failing with the old baseline (the status at the tool
// line, as before R-fix): the line said unavailable and the watch saw no change - no "is unavailable now" line, no walk. (The
// record still became ImporterUnavailable there, through a later commit of it that the resolver's comparison at the commit
// caught: the walk is what this case pins.)
TEST_F(AssetStageTest, AToolThatWentBeforeTheFirstFrameIsSeenAgainstWhatTheRecordsWereAnalyzedWith)
{
	using namespace test::tool_records;
	CScopedToolRecords records;
	ASSERT_TRUE(records.IsRegistered());
	const FStringView boatPath = "/Project/Флот/Човен.rtool";
	const FStringView boatText = "label hull\n";
	ASSERT_TRUE(WriteText(ProjectDirOf(Tree->Root) / "Content" / FStringView("Флот/Човен.rtool").ToPath(), boatText));
	const std::span<const uint8> bytes = boatText.AsBytes();
	ToolLabels().Set(boatPath, std::vector<uint8>(bytes.begin(), bytes.end()), { FString("hull") });
	test::CLogCapture capture;
	SStageWorld::SOptions options;
	options.bWriter = false;
	Start(options);
	CAssetRegistry& registry = *World->Stage->GetAssetRegistry();
	ASSERT_EQ(FindStoredFile(registry.Live(), boatPath)->ImportStatus, EImportStatus::Analyzed)
		<< "committed in the scan's wait";

	records.Tool.SetMissing();
	CExternalTools::Get().Reconfigure(World->Stage->GetToolSettings());
	ASSERT_TRUE(World->FramesUntil([&]
	{
		return FindStoredFile(registry.Live(), boatPath)->ImportStatus == EImportStatus::ImporterUnavailable;
	})) << DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "tools: FakeTool unavailable (IMP010)"), 1u) << DescribeLines(capture).CStr();
	EXPECT_EQ(
		CountLines(capture, "tools: FakeTool is unavailable now: 1 file(s) of Test.ToolRecords analyzed again"), 1u)
		<< DescribeLines(capture).CStr();
	World->Exit();
}

// Decision 18's hard cancel at the barriers: an export in flight on a worker (held at the fake tool's latch, which only an
// abort ends: log decision 22, no delay) ends Cancelled at once when the module barrier drains the pool, and again when
// ShutDown drains it - neither waits for the export. Seen failing with AbortRunning removed from CGameModule's drain and from
// ShutDown's (each waited for the held export, until the latch's 60 s bound let it through).
TEST_F(AssetStageTest, TheModuleBarrierAndTheShutDownEndAnExportInFlightBeforeTheyDrain)
{
	SToolSeam seam("FakeTool");
	test::CFakeExternalTool& fake = seam.Tool;
	fake.HoldExports();
	Start();
	std::atomic<int> result { -1 };
	// A failed assertion returns while the job may still wait at the latch on the stage's pool, which outlives the body: it
	// is let go and waited for before the result it writes and the seam's fake it runs on go.
	struct SLetTheJobEnd
	{
		test::CFakeExternalTool& Fake;
		const std::atomic<int>& Result;
		~SLetTheJobEnd ()
		{
			Fake.OpenExports();
			(void)test::WaitUntil([this] { return Result.load() != -1; }, std::chrono::seconds(10));
		}
	} const letTheJobEnd { fake, result };
	const auto runOne = [&]
	{
		result.store(-1);
		(void)World->Pool.Submit(jobs::EWorkPriority::Normal, jobs::NoCancelGroup, [&result]
		{
			SToolRequest request;
			request.Tool = "FakeTool";
			request.Source = "/an export in flight";
			SToolResult out;
			result.store(static_cast<int>(CExternalTools::Get().Run(request, out)));
		});
	};
	const auto waitForRuns = [&] (uint32 Runs)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while ((fake.GetRuns() < Runs || fake.GetHeld() != 1u) && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return fake.GetRuns() >= Runs && fake.GetHeld() == 1u;   // the export waits at the latch
	};

	runOne();
	ASSERT_TRUE(waitForRuns(1u));
	auto start = std::chrono::steady_clock::now();
	World->Module.Unload();
	EXPECT_LT(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), 10.0)
		<< "the barrier waited for the export";
	EXPECT_EQ(result.load(), static_cast<int>(EBuildResult::Cancelled));

	runOne();
	ASSERT_TRUE(waitForRuns(2u));
	start = std::chrono::steady_clock::now();
	World->Exit(false);
	EXPECT_LT(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), 10.0)
		<< "the shutdown waited for the export";
	EXPECT_EQ(result.load(), static_cast<int>(EBuildResult::Cancelled));
}

#endif
