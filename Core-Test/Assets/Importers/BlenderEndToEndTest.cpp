// Model.Blender end to end with the Blender this PC has (M9c decisions 18, 21-30, 54; the §16.2 M9c row's items V3-V5): found as
// the engine finds it ([Tools] BlenderExe, Program Files, Steam; decision 15), run headless through the real bridge, over the
// files Tools/Blender/Tests/make_fixtures.py writes (made once per Core-Test run, in a private folder with a private
// BLENDER_USER_RESOURCES and TEMP: decision 19) copied into a scratch project (below FRT_USER_DATA_DIR when it is set, as the
// bridge's real cases are) with the real registry, its label index, a build service and the pending-label resolver. Each case
// skips with "Blender not found (I29): <reason>" when Blender is truly not found, and on PC-ROG that skip fails the gate (log
// decision 34). Expectations are counts and A/B relations, never Blender's bytes or version [97]. Invariants:
// - pending labels: a first import commits LabelsPending; the resolver's request exports; the commit writes the label index;
//   the hook re-analyzes; the record gets its labels; the model then builds;
// - the determinism check (V3): after lib.blend's export, determinism.blend's Translate is checked (its first build in a
//   process that has exported, so no warm-up, its second in a fresh one) and either passes - no BUILD002, no verdict - or
//   fails with BUILD002 and its verdict line in the DDC's ToolVerdicts.txt (the case prints which);
// - a linked library's edit (V4): lib.blend replaced by its B re-exports main.blend (Translated +1), and the intermediate
//   differs from A's in exactly the moved vertex;
// - a viewport-only save stops at the intermediate: main.blend replaced by its B exports again, and the Mesh, Model and
//   Material steps build nothing (Builds 0);
// - a restart loses no request (V5): three models queued behind one Blender process, the first export killed in flight
//   (DebugDelayMs; the bridge's KillProcesses returning 1): all three build - starts 2, retries 1, kills 1, three exports;
// - a missing file created later exports again; an input outside every mount is IMP012; a cache file's edit exports again;
// - composed and packed images are Image: values whose textures build, and a pass-through image is its file's own texture
//   record: the material's slot names its mount path, and its repaint rebuilds that texture alone, with no export;
// - a file the export both copies and composes (alone, or with a separate alpha image, or as a UDIM image's tile) is no
//   pass-through: both images are Image: values, and its repaint exports again and changes them - also when the composed
//   image names the file by another name (a hard link here; an 8.3 alias in the field); a file that merely holds a written
//   image's bytes, which the exporter's record does not name, is no pass-through of it;
// - a file a geometry-nodes Import node reads is an input: its edit exports again with the new geometry (the export script
//   empties Blender's import cache between requests); an Import node whose Path is computed is a warning; a file replaced
//   after Blender opened the .blend (whose modifiers it then evaluated) and before the script statted it exports the new
//   file's geometry, as a fresh export does; a Blender before 4.5, which has no Import nodes, writes no gnimport.blend, and
//   those cases skip while the others run;
// - image file names: one the exporter would make of a datablock name that climbs ("../x") is a file of the export's own
//   folder, and the PNG it writes of a WebP never shares a file with an image whose name differs in case only: each
//   material's base colour holds its own image's pixels;
// - a WebP base colour (packed, or a file) is the PNG the export wrote of it (the compressed-images fallback), an embedded
//   image its slot names, with a warning naming the image datablock; the WebP file is an input, not a pass-through;
// - a hard cancel: Quiesce during an export (its window shortened) kills it, and the Translate commits nothing.
// Seen failing (Development, real Blender), each under a mutation: the Translate writing no label table (the first import
// stayed LabelsPending, 0 sub-entries); every check mismatching with no verdict line appended (BUILD002, the verdict not
// listed); RunTool recording no linked .blend and no missing input (the library's edit and the created image exported nothing
// again: Translated 0); main.blend's C, a vertex of its own mesh moved, in place of the viewport-only B (Builds 4); the
// bridge failing a request at its first crash (the killed export's model Failed, Retries 0, Exports 2); a pass-through image
// embedded whatever answers its source (the base colour's slot named no texture record); Quiesce with its own window (it
// waited 19.5 s, killed nothing, and the Translate committed); frt_export.py as of 290572ee (one Image: value a model, and the
// repaint exported nothing: Translated 0), and with M's request (k) applied (alpha.blend's composed image stayed stale); the
// script as of 290572ee for the Import node (no warning, Translated 0) and without the cache emptied (exported again, 0 of 4
// vertices moved); the script as of 290572ee for the WebP case (both base colour slots empty, no warning), and with neither the
// texture's shared record nor the name fallback (the WebP file stayed a pass-through: Translated 0, its PNG stale); the
// script as of 7941c5a3 for the UDIM tile, whose record kept the "<UDIM>" path (one Image: value, and the repaint exported
// nothing: Translated 0); the script as of 7941c5a3 for the image names (the generated image written outside the export's
// folder, and the wood's and the WebP's PNGs in one file); the script as of 6c0fc296 for the decoy (the WebP's PNG a
// pass-through of the decoy file, and the WebP's repaint exported nothing); the script as of eeb77e74 for the hard link (the
// copy stayed a pass-through: one Image: value); the script as of 65ec7d76 for the OBJ replaced while the .blend opened
// (the export held the old geometry under the new file's stat, so a rebuild exported nothing).
// Dev builds only.
#include <gtest/gtest.h>

#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <thread>
#include <type_traits>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Builders/ModelBuildTestSupport.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/BuildState.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Pipeline/Builders/TranslatedImage.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/Importers/BlenderTranslate.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Pipeline/PendingLabels.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Tools/BlenderTool.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Tools/ToolBridge.h"
#include "Assets/Tools/ToolLabelIndex.h"
#include "EnginePaths.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::assets;


namespace
{
// FRT_USER_DATA_DIR when set (a private directory), else the OS's temporary directory: where the bridge's real cases write.
std::filesystem::path ScratchBase ()
{
	if (std::filesystem::path dir = platform::GetEnvironmentPath("FRT_USER_DATA_DIR"); !dir.empty())
	{
		return dir;
	}
	std::error_code ec;
	return std::filesystem::temp_directory_path(ec);
}


// make_fixtures.py's files, made once per run by the first case that needs them, removed with the process.
struct SBlendFixtures
{
	std::filesystem::path Dir;
	FString Error;

	~SBlendFixtures ()
	{
		std::error_code ec;
		if (!Dir.empty())
		{
			std::filesystem::remove_all(Dir, ec);
		}
	}
};


const SBlendFixtures& GetBlendFixtures (const std::filesystem::path& Exe)
{
	static SBlendFixtures fixtures;
	static std::once_flag once;
	std::call_once(once, [&Exe] ()
	{
		fixtures.Dir = ScratchBase() / FString::Format("BET фікстури {}", platform::GetCurrentProcessId()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(fixtures.Dir, ec);
		std::filesystem::create_directories(fixtures.Dir / "fix", ec);
		std::filesystem::create_directories(fixtures.Dir / "temp", ec);
		platform::SToolProcessDesc desc;
		desc.Executable = Exe;
		desc.Arguments = {
			"--background", "--factory-startup", "--python",
			FString::FromPath(paths::GetEngineDir() / "Tools" / "Blender" / "Tests" / "make_fixtures.py"), "--",
			FString::FromPath(fixtures.Dir / "fix"),
			"lib,lib-b,main,main-b,main-c,outside,missing,cache,determinism,shared,alpha,gnimport,webp,udim,names,decoy,alias"
		};
		desc.UnsetEnvironment = MakeBlenderBridgeDesc().UnsetEnvironment;   // the bridge's rules (decision 19)
		desc.SetEnvironment = {
			{ "BLENDER_USER_RESOURCES", FString::FromPath(fixtures.Dir / "user") },
			{ "PYTHONHASHSEED", "0" }
		};
		desc.TempDir = fixtures.Dir / "temp";
		desc.WorkingDir = fixtures.Dir;
		desc.TimeoutMs = 300000u;
		const platform::SToolProcessResult made = platform::RunToolProcess(desc);
		fixtures.Error = !made.bStarted ? FString("make_fixtures.py: Blender did not start")
			: made.ExitCode == 3 ? FString("make_fixtures.py: the %TEMP% refusal (a save refused four times)")
			: made.ExitCode != 0 ? FString::Format("make_fixtures.py exited with {}: {}", made.ExitCode, made.Stderr)
			: FString();
	});
	return fixtures;
}

// The positions of an intermediate's vertices (Intermediate value bytes), 12 bytes each.
std::vector<std::array<uint8, 12>> PositionsOf (std::span<const uint8> Intermediate)
{
	SModelIntermediate read;
	FString error;
	std::vector<std::array<uint8, 12>> positions;
	if (!ReadModelIntermediate(Intermediate, read, error))
	{
		ADD_FAILURE() << error.CStr();
		return positions;
	}
	std::vector<graphics::SVertex> vertices;
	read.ReadVertices(vertices);
	for (const graphics::SVertex& vertex : vertices)
	{
		std::array<uint8, 12> bytes {};
		std::memcpy(bytes.data(), &vertex.Position, bytes.size());
		positions.push_back(bytes);
	}
	return positions;
}


/**
 * Blender through the code list's own tool, behind the seam so that a case can delay a request (DebugDelayMs, which only
 * Core-Test and the dev smoke set: decision 18's tests) and kill its process: a CBlenderTool of its own, located as the engine
 * locates Blender, whose first DelayedRequests requests wait DelayMs in Blender before they export.
 */
class CDelayingBlender final : public IExternalTool
{
public:
	CDelayingBlender (const std::filesystem::path& DdcRoot, uint32 InDelayedRequests, uint32 InDelayMs)
		: DelayedRequests(InDelayedRequests)
		, DelayMs(InDelayMs)
	{
		SBlenderLocateConfig config;
		config.DdcRoot = DdcRoot;
		config.Processes = 1u;
		Inner.SetLocateConfig(std::move(config), false);
	}

	[[nodiscard]] virtual const SExternalToolInfo& GetInfo () const override { return Inner.GetInfo(); }
	virtual bool Locate (SToolIdentity& Out, FString& OutReason) override { return Inner.Locate(Out, OutReason); }

	virtual bool EnsureIdentity (SToolIdentity& Out, FString& OutReason) override
	{
		return Inner.EnsureIdentity(Out, OutReason);
	}

	virtual EBuildResult Run (const SToolRequest& Request, SToolResult& Out) override
	{
		SToolRequest request = Request;
		if (uint32 left = DelayedRequests.load(); left > 0u && DelayedRequests.compare_exchange_strong(left, left - 1u))
		{
			request.DebugDelayMs = DelayMs;
		}
		return Inner.Run(request, Out);
	}

	virtual void Abort () override { Inner.Abort(); }
	virtual void Shutdown () override { Inner.Shutdown(); }

	CBlenderTool Inner;

private:
	std::atomic<uint32> DelayedRequests;
	const uint32 DelayMs;
};


class BlenderEndToEndTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Root = ScratchBase()
			/ FString::Format("BET Блендер {} {}", platform::GetCurrentProcessId(), test->line()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Root, ec);
		for (const std::filesystem::path& dir :
			{ EngineDir() / "Content", EngineDir() / "Config", ProjectDir() / "Content", ProjectDir() / "Config" })
		{
			std::filesystem::create_directories(dir, ec);
		}
		ASSERT_TRUE(platform::WriteFileBytes(
			EngineDir() / "Config" / "Assets.yml", FStringView("FormatVersion: 1\n").AsBytes()));
		ASSERT_TRUE(platform::WriteFileBytes(
			ProjectDir() / "Config" / "Assets.yml", FStringView("FormatVersion: 1\n").AsBytes()));
		CExternalTools& tools = CExternalTools::Get();
		tools.SetLocatorRootsForTest(std::nullopt);
		SToolSettings settings;
		settings.DdcRoot = DdcRoot();
		tools.Reconfigure(settings);
		const SToolStatus status = tools.GetStatus("Blender");
		if (!status.bAvailable)
		{
			GTEST_SKIP() << "Blender not found (I29): " << DescribeToolUnavailable(status).CStr();
		}
		Exe = status.Exe.ToPath();
		const SBlendFixtures& fixtures = GetBlendFixtures(Exe);
		ASSERT_TRUE(fixtures.Error.IsEmpty()) << fixtures.Error.CStr();
		Fixtures = fixtures.Dir / "fix";
		FString error;
		ASSERT_TRUE(Ddc.Open(DdcRoot(), &error)) << error.CStr();
		Pool = std::make_unique<jobs::CWorkerPool>(
			jobs::SWorkerPoolDesc { .ThreadCount = 8u, .Name = "FRT Blender end to end" });
	}

	virtual void TearDown () override
	{
		Resolver.reset();
		Services.clear();
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
		Pool.reset();
		Ddc.Close();
		CExternalTools::Get().ResetForTest();   // every Blender this case's bridges started ends here
		Delaying.reset();
		std::error_code ec;
		std::filesystem::remove_all(Root, ec);
	}

	[[nodiscard]] std::filesystem::path EngineDir () const { return Root / "Engine"; }
	[[nodiscard]] std::filesystem::path ProjectDir () const { return Root / FStringView("Проєкт").ToPath(); }
	[[nodiscard]] std::filesystem::path DdcRoot () const { return Root / "ddc"; }

	[[nodiscard]] std::filesystem::path ContentPath (FStringView Relative) const
	{
		return ProjectDir() / "Content" / Relative.ToPath();
	}

	[[nodiscard]] static FString MountPathOf (FStringView Relative) { return FString::Format("/Project/{}", Relative); }

	// A fixture file (below make_fixtures.py's out folder) copied to the same relative path in Content.
	void Copy (FStringView Relative) const
	{
		std::error_code ec;
		std::filesystem::create_directories(ContentPath(Relative).parent_path(), ec);
		std::filesystem::copy_file(
			Fixtures / Relative.ToPath(), ContentPath(Relative), std::filesystem::copy_options::overwrite_existing, ec);
		ASSERT_FALSE(ec) << FString(Relative).CStr() << ": " << FString::FromUtf8Lossy(ec.message()).CStr();
	}

	// Content's Relative replaced by the fixture's Variant as a save does: written beside it, then renamed over it.
	void Replace (FStringView Relative, FStringView Variant) const
	{
		const std::filesystem::path target = ContentPath(Relative);
		std::filesystem::path temporary = target;
		temporary += "@";
		std::error_code ec;
		std::filesystem::copy_file(
			Fixtures / Variant.ToPath(), temporary, std::filesystem::copy_options::overwrite_existing, ec);
		ASSERT_FALSE(ec) << FString(Variant).CStr();
		FString error;
		ASSERT_TRUE(test::RenameWithRetry(temporary, target, &error)) << error.CStr();
	}

	void StartRegistry ()
	{
		SMountRoots roots;
		roots.EngineDir = EngineDir();
		roots.EngineContentDir = EngineContent.empty() ? EngineDir() / "Content" : EngineContent;
		roots.EngineConfigDir = EngineDir() / "Config";
		roots.ProjectDir = ProjectDir();
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(CMountTable::Resolve(roots, nullptr));
		desc.Pool = Pool.get();
		desc.Ddc = &Ddc;
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		ASSERT_TRUE(Settle());
	}

	bool Settle ()
	{
		return test::WaitUntil([this]
		{
			Pool->PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60));
	}

	void Rescan (std::initializer_list<FStringView> MountPaths)
	{
		std::vector<FString> paths;
		for (const FStringView path : MountPaths)
		{
			paths.emplace_back(path);
		}
		ASSERT_TRUE(Registry->ScanPathsSynchronous(paths, 60.0));
		ASSERT_TRUE(Settle());
	}

	// A build service and its pending-label resolver; null, with the failure added, when none could be made (a BuildState or
	// journal file that cannot be opened): the caller asserts before it uses one.
	[[nodiscard]] CBuildService* StartService ()
	{
		SBuildServiceDesc desc;
		desc.Ddc = &Ddc;
		desc.Registry = Registry.get();
		desc.Pool = Pool.get();
		Chunks.push_back(std::make_unique<CDdcChunkSource>(Ddc.GetRoot()));
		desc.ChunkSource = Chunks.back().get();
		desc.Heap = &Heap;
		desc.StateRoot = ProjectDir();
		desc.bWriter = true;
		FString error;
		std::unique_ptr<CBuildService> service = CreateBuildService(desc, &error);
		if (service == nullptr)
		{
			ADD_FAILURE() << "no build service: " << error.CStr();
			return nullptr;
		}
		Services.push_back(std::move(service));
		Resolver.emplace(*Registry, *Services.back());
		return Services.back().get();
	}

	void EndServices ()
	{
		Resolver.reset();
		Services.clear();
	}

	::testing::AssertionResult Resolve ()
	{
		if (!Resolver->ResolveNow(180.0))
		{
			return ::testing::AssertionFailure() << "pending labels did not resolve";
		}
		return Settle()
			? ::testing::AssertionSuccess()
			: ::testing::AssertionFailure() << "the registry did not settle";
	}

	[[nodiscard]] SAssetId64 IdOf (FStringView MountPath) const
	{
		const CRegistryView& view = Registry->Live();
		SAssetData data;
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		EXPECT_TRUE(record.has_value()) << FString(MountPath).CStr() << " has no record";
		return record && view.GetRecord(*record, data) ? data.Id64 : SAssetId64 {};
	}

	static EEnsureResult Build (
		CBuildService& Service,
		SAssetId64 Id,
		FString* OutFailure = nullptr,
		EBuildCheck Check = EBuildCheck::None)
	{
		const EEnsureResult result = Service.EnsureNow(Id, EBuildPriority::Escalated, Check, 180.0);
		if (OutFailure != nullptr)
		{
			FString why;
			(void)Service.GetFailure(Id, why);
			*OutFailure = result == EEnsureResult::Ready ? FString() : why;
		}
		return result;
	}

	[[nodiscard]] ERecordFlags FlagsOf (FStringView MountPath) const
	{
		const std::optional<SStoredFile> stored = FindStoredFile(Registry->Live(), MountPath);
		return stored ? stored->Flags : ERecordFlags::None;
	}

	[[nodiscard]] uint32 SubEntryCount (FStringView MountPath) const
	{
		const CRegistryView& view = Registry->Live();
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		uint32 count = 0u;
		if (record)
		{
			view.ForEachSubEntry(*record, [&count] (SRecordId) { ++count; });
		}
		return count;
	}

	// The latest BuildState entry of the Translate step of the model at ModelPath (read as a read-only run reads the log).
	[[nodiscard]] std::optional<SBuildStateEntry> TranslateEntryOf (FStringView ModelPath) const
	{
		const CRegistryView& view = Registry->Live();
		SAssetData data;
		const std::optional<SRecordId> record = view.FindByPath(ModelPath);
		if (!record || !view.GetRecord(*record, data))
		{
			return std::nullopt;
		}
		const FString guid = data.Id.Guid.ToString();
		std::optional<SBuildStateEntry> found;
		(void)CBuildStateLog::ReadEntries(GetBuildStatePath(ProjectDir()), [&] (const SBuildStateEntry& Entry)
		{
			if (Entry.Step.Asset == guid && Entry.Step.Builder == FStringView(BlenderTranslateBuilderName))
			{
				found = Entry;
			}
		}, nullptr, EBuildStateRead::WithoutKeyBlob);
		return found;
	}

	[[nodiscard]] std::vector<uint8> ValueOf (const SBuildStateEntry& Entry, FStringView Name) const
	{
		for (size_t i = 0u; i < Entry.ValueNames.size() && i < Entry.Locations.size(); ++i)
		{
			if (Entry.ValueNames[i] == Name)
			{
				return test::models::ReadDdcValue(Ddc.GetRoot(), Entry.Locations[i]).value_or(std::vector<uint8>());
			}
		}
		return {};
	}

	// Each `Image:<label>` value of a Translate entry (an image the export wrote) and its bytes, by name.
	[[nodiscard]] std::map<FString, std::vector<uint8>> ImageValuesOf (const SBuildStateEntry& Entry) const
	{
		std::map<FString, std::vector<uint8>> images;
		for (const FString& name : Entry.ValueNames)
		{
			if (name.View().StartsWith("Image:"))
			{
				images[name] = ValueOf(Entry, name.View());
			}
		}
		return images;
	}

	std::filesystem::path Root;
	std::filesystem::path Exe;
	std::filesystem::path Fixtures;
	CDerivedDataCache Ddc;
	CAssetHeap Heap;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CAssetRegistry> Registry;
	std::vector<std::unique_ptr<CDdcChunkSource>> Chunks;
	std::vector<std::unique_ptr<CBuildService>> Services;
	std::optional<CPendingLabels> Resolver;
	std::unique_ptr<CDelayingBlender> Delaying;   // ended after the seam is withdrawn (TearDown)
	std::filesystem::path EngineContent;          // the /Engine mount's root when set (the corpus run's folder, read in place)
};


// The first diagnostic code a failure's text names ("IMP012", "BUILD001"), never the text itself (it names paths).
FString CodeOf (FStringView Text)
{
	const char* const data = Text.GetData();
	const uint32 length = Text.Len();
	const auto upper = [] (char C) { return C >= 'A' && C <= 'Z'; };
	const auto digit = [] (char C) { return C >= '0' && C <= '9'; };
	for (uint32 i = 0u; i < length;)
	{
		uint32 letters = 0u;
		while (i + letters < length && upper(data[i + letters]))
		{
			++letters;
		}
		if (letters >= 3u && letters <= 5u && i + letters + 3u <= length && digit(data[i + letters])
			&& digit(data[i + letters + 1u]) && digit(data[i + letters + 2u])
			&& (i + letters + 3u == length || !digit(data[i + letters + 3u])))
		{
			return FString(Text.Mid(i, letters + 3u));
		}
		i += letters != 0u ? letters : 1u;
	}
	return FString("(no code)");
}

constexpr FStringView MainPath = "/Project/main.blend";
constexpr FStringView LibPath = "/Project/lib.blend";
}


// Pending labels (decision 30) with the real export: a first import is LabelsPending with no sub-entry, the resolver's request
// exports it, the commit writes the label index, the hook's re-analysis is a hit with the export's labels, and the model builds.
TEST_F(BlenderEndToEndTest, AFirstImportWaitsForItsExportThenGetsItsLabelsAndBuilds)
{
	Copy("lib.blend");
	Copy("main.blend");
	for (const FStringView texture :
		{ "textures/main_color.png", "textures/main_metal.png", "textures/main_rough.png" })
	{
		Copy(texture);
	}
	StartRegistry();
	ASSERT_TRUE(HasAnyFlags(FlagsOf(MainPath), ERecordFlags::LabelsPending));
	ASSERT_EQ(SubEntryCount(MainPath), 0u);
	CBuildService* const serviceStarted = StartService();
	ASSERT_NE(serviceStarted, nullptr);
	CBuildService& service = *serviceStarted;
	ASSERT_TRUE(Resolve());
	EXPECT_FALSE(HasAnyFlags(FlagsOf(MainPath), ERecordFlags::LabelsPending));
	EXPECT_GT(SubEntryCount(MainPath), 4u) << "mesh:#flat, the default material and the export's own";
	FString failure;
	EXPECT_EQ(Build(service, IdOf(MainPath), &failure), EEnsureResult::Ready) << failure.CStr();
	EXPECT_EQ(CExternalTools::Get().GetCounters().Exports, 2u) << "main.blend's and lib.blend's exports, once each";
	std::printf("[ real ] pending labels: %u sub-entries after the export\n", SubEntryCount(MainPath));
}

// V3: after another export (lib.blend's), determinism.blend's Translate is checked twice with the DDC bypassed: its first build
// in the process that exported, no warm-up; its second in a fresh one. The check either passes, or is BUILD002 with its verdict
// line; the case says which, and holds either one consistent.
TEST_F(BlenderEndToEndTest, TheDeterminismCheckOfABlendEitherPassesOrIsBuild002WithItsVerdict)
{
	Copy("lib.blend");
	Copy("determinism.blend");
	for (const FStringView file : {
		"textures/determinism_color.png", "textures/determinism_metal.png", "textures/determinism_rough.png",
		"textures/determinism_attr_uva.png", "textures/determinism_attr_uvb.png"
	})
	{
		Copy(file);
	}
	const std::filesystem::path caches = Fixtures / "caches";
	for (const auto& entry : std::filesystem::directory_iterator(caches))
	{
		if (entry.path().stem() == "determinism")
		{
			Copy(FString::Format("caches/{}", FString::FromPath(entry.path().filename())).View());
		}
	}
	StartRegistry();
	CBuildService* const serviceStarted = StartService();
	ASSERT_NE(serviceStarted, nullptr);
	CBuildService& service = *serviceStarted;
	{
		// lib.blend first: the check's first build follows another export of its process.
		FString failure;
		ASSERT_EQ(service.EnsureTranslate(IdOf(LibPath), EBuildPriority::Escalated), EEnsureResult::Building);
		ASSERT_TRUE(service.PumpUntil([&]
		{
			return service.EnsureTranslate(IdOf(LibPath), EBuildPriority::Escalated) != EEnsureResult::Building;
		}, 180.0));
	}
	ASSERT_TRUE(Resolve());
	const uint64 exportsBefore = CExternalTools::Get().GetCounters().Exports;
	const uint64 startsBefore = CExternalTools::Get().GetCounters().Starts;
	const SAssetId64 model = IdOf("/Project/determinism.blend");
	FString failure;
	const EEnsureResult checked = Build(service, model, &failure, EBuildCheck::Determinism);
	const SExternalToolCounters counters = CExternalTools::Get().GetCounters();
	const std::vector<FString> verdicts = Ddc.ReadToolVerdicts();
	const SToolStatus status = CExternalTools::Get().GetStatus("Blender");
	ASSERT_TRUE(status.Identity.has_value());
	const FString verdict = FString::Format("Blender {}", status.Identity->Version);
	const bool bListed = std::find(verdicts.begin(), verdicts.end(), verdict) != verdicts.end();
	EXPECT_EQ(counters.Exports - exportsBefore, 2u) << "the check's two builds, no warm-up (its process had exported)";
	EXPECT_GE(counters.Starts - startsBefore, 1u) << "the second build's fresh process";
	if (checked == EEnsureResult::Ready)
	{
		EXPECT_EQ(service.GetCounters().DeterminismMismatches, 0u);
		EXPECT_FALSE(bListed) << "a passed check writes no verdict";
		std::printf("[ real ] determinism: passed (%s)\n", status.Identity->Version.CStr());
	}
	else
	{
		EXPECT_EQ(checked, EEnsureResult::Failed);
		EXPECT_TRUE(failure.Contains("BUILD002")) << failure.CStr();
		EXPECT_GE(service.GetCounters().DeterminismMismatches, 1u);
		EXPECT_TRUE(bListed) << "BUILD002 appends the identity's verdict line: " << verdict.CStr();
		std::printf(
			"[ real ] determinism: BUILD002, verdict '%s' %s\n", verdict.CStr(), bListed ? "listed" : "NOT listed");
	}
}

// V4: lib.blend replaced by its B (one vertex moved) re-exports main.blend, which links it (Translated +1), and main's
// intermediate differs from A's in exactly the moved vertex: every vertex at one position before is at one other after.
TEST_F(BlenderEndToEndTest, ALinkedLibrarysEditExportsTheModelAgainWithExactlyTheMovedVertex)
{
	Copy("lib.blend");
	Copy("main.blend");
	for (const FStringView texture :
		{ "textures/main_color.png", "textures/main_metal.png", "textures/main_rough.png" })
	{
		Copy(texture);
	}
	StartRegistry();
	std::vector<uint8> a;
	{
		CBuildService* const serviceStarted = StartService();
		ASSERT_NE(serviceStarted, nullptr);
		CBuildService& service = *serviceStarted;
		ASSERT_TRUE(Resolve());
		FString failure;
		ASSERT_EQ(Build(service, IdOf(MainPath), &failure), EEnsureResult::Ready) << failure.CStr();
		EndServices();
		const std::optional<SBuildStateEntry> entry = TranslateEntryOf(MainPath);
		ASSERT_TRUE(entry.has_value());
		a = ValueOf(*entry, ModelIntermediateValue);
	}
	Replace("lib.blend", "B/lib.blend");
	Rescan({ LibPath });
	std::vector<uint8> b;
	{
		CBuildService* const serviceStarted = StartService();
		ASSERT_NE(serviceStarted, nullptr);
		CBuildService& service = *serviceStarted;
		FString failure;
		ASSERT_EQ(Build(service, IdOf(MainPath), &failure), EEnsureResult::Ready) << failure.CStr();
		EXPECT_EQ(service.GetCounters().Translated, 1u)
			<< "main.blend exported again (its library is a Build:File input)";
		EndServices();
		const std::optional<SBuildStateEntry> entry = TranslateEntryOf(MainPath);
		ASSERT_TRUE(entry.has_value());
		b = ValueOf(*entry, ModelIntermediateValue);
	}
	const std::vector<std::array<uint8, 12>> before = PositionsOf(a);
	const std::vector<std::array<uint8, 12>> after = PositionsOf(b);
	ASSERT_EQ(before.size(), after.size());
	ASSERT_FALSE(before.empty());
	std::optional<std::array<uint8, 12>> from;
	std::optional<std::array<uint8, 12>> to;
	uint32 moved = 0u;
	for (size_t i = 0u; i < before.size(); ++i)
	{
		if (before[i] == after[i])
		{
			continue;
		}
		++moved;
		EXPECT_TRUE(!from || *from == before[i]) << "a second position moved, vertex " << i;
		EXPECT_TRUE(!to || *to == after[i]) << "a second position moved, vertex " << i;
		from = before[i];
		to = after[i];
	}
	EXPECT_GT(moved, 0u) << "the moved vertex";
	std::printf(
		"[ real ] the library's moved vertex: %u of %zu exported vertices moved, all from one position to one\n", moved,
		before.size());
}

// The Blender early cutoff (decision 25): main.blend replaced by its B, which moves only its 3D view, exports again, and its
// values are the same, so the Mesh, Model and Material steps build nothing.
TEST_F(BlenderEndToEndTest, AViewportOnlySaveExportsAgainAndBuildsNothingDownstream)
{
	Copy("lib.blend");
	Copy("main.blend");
	for (const FStringView texture :
		{ "textures/main_color.png", "textures/main_metal.png", "textures/main_rough.png" })
	{
		Copy(texture);
	}
	StartRegistry();
	std::vector<SAssetId64> steps;
	{
		CBuildService* const serviceStarted = StartService();
		ASSERT_NE(serviceStarted, nullptr);
		CBuildService& service = *serviceStarted;
		ASSERT_TRUE(Resolve());
		const CRegistryView& view = Registry->Live();
		const std::optional<SRecordId> record = view.FindByPath(MainPath);
		ASSERT_TRUE(record.has_value());
		steps.push_back(IdOf(MainPath));
		view.ForEachSubEntry(*record, [&] (SRecordId Sub)
		{
			SAssetData data;
			if (view.GetRecord(Sub, data) && !HasAnyFlags(data.Flags, ERecordFlags::NoBuild)
				&& (data.Name.View().StartsWith("material:") || data.Name.View() == FStringView(FlatMeshLabel)))
			{
				steps.push_back(data.Id64);
			}
		});
		for (const SAssetId64 id : steps)
		{
			FString failure;
			ASSERT_EQ(Build(service, id, &failure), EEnsureResult::Ready) << failure.CStr();
		}
		EndServices();
	}
	Replace("main.blend", "B/main.blend");
	Rescan({ MainPath });
	CBuildService* const serviceStarted = StartService();
	ASSERT_NE(serviceStarted, nullptr);
	CBuildService& service = *serviceStarted;
	for (const SAssetId64 id : steps)
	{
		FString failure;
		ASSERT_EQ(Build(service, id, &failure), EEnsureResult::Ready) << failure.CStr();
	}
	EXPECT_EQ(service.GetCounters().Translated, 1u) << "the viewport-only save exported again";
	EXPECT_EQ(service.GetCounters().Builds, 0u) << "its values unchanged, nothing downstream built";
}

// V5 (decision 18): three models queued behind one Blender process, the first export killed in flight (its request delayed in
// Blender, then the bridge's KillProcesses): every model builds, and the bridge counts two starts, one retry, one kill and three
// exports.
TEST_F(BlenderEndToEndTest, ABlenderKilledDuringAnExportLosesNoRequest)
{
	Copy("lib.blend");
	Copy("main.blend");
	Copy("cache.blend");
	for (const FStringView texture :
		{ "textures/main_color.png", "textures/main_metal.png", "textures/main_rough.png" })
	{
		Copy(texture);
	}
	for (const auto& entry : std::filesystem::directory_iterator(Fixtures / "caches"))
	{
		if (entry.path().stem() == "cache")
		{
			Copy(FString::Format("caches/{}", FString::FromPath(entry.path().filename())).View());
		}
	}
	Delaying = std::make_unique<CDelayingBlender>(DdcRoot(), 1u, 3000u);
	CExternalTools::Get().SetToolForTest(Delaying.get());
	ASSERT_TRUE(CExternalTools::Get().GetStatus("Blender").bAvailable);
	std::atomic<uint32> killed { 0u };
	std::atomic<bool> bFirst { true };
	std::thread killer;
	std::mutex killerMutex;
	// On every exit, an assertion's early one included: the services ended first - their Quiesce aborts the export in flight
	// and drains the workers that send requests, so no thread holds a copy of the hooks (the bridge calls a shared_ptr it took
	// before the reset) once they are withdrawn - then the hooks withdrawn (they name these locals), then the killer joined.
	using SFixture = std::remove_reference_t<decltype(*this)>;   // this case's class: its local classes reach the fixture's protected members
	struct SEndKiller
	{
		SFixture& Test;
		std::thread& Killer;
		std::mutex& Mutex;
		~SEndKiller ()
		{
			Test.EndServices();
			ResetToolBridgeTestHooks();
			const std::lock_guard lock(Mutex);
			if (Killer.joinable())
			{
				Killer.join();
			}
		}
	} const endKiller { *this, killer, killerMutex };
	SToolBridgeTestHooks hooks;
	hooks.OnBeforeSend = [&] (uint32 /*ProcessId*/)
	{
		if (bFirst.exchange(false))
		{
			const std::lock_guard lock(killerMutex);
			killer = std::thread([&]
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1000));   // the request is in Blender, which waits 3 s before it exports
				killed.store(Delaying->Inner.GetBridge().KillProcesses());
			});
		}
	};
	SetToolBridgeTestHooks(std::move(hooks));
	StartRegistry();
	CBuildService* const serviceStarted = StartService();
	ASSERT_NE(serviceStarted, nullptr);
	CBuildService& service = *serviceStarted;
	// The three first imports' exports queued at once behind the one process (the resolver's ResolveNow asks for each), then
	// the models built from them.
	ASSERT_TRUE(Resolve());
	const SAssetId64 models[] = { IdOf(LibPath), IdOf(MainPath), IdOf("/Project/cache.blend") };
	for (const SAssetId64 id : models)
	{
		FString failure;
		EXPECT_EQ(Build(service, id, &failure), EEnsureResult::Ready) << failure.CStr();
	}
	{
		const std::lock_guard lock(killerMutex);
		if (killer.joinable())
		{
			killer.join();
		}
	}
	ResetToolBridgeTestHooks();
	EXPECT_EQ(killed.load(), 1u) << "the first export's process";
	const SExternalToolCounters counters = Delaying->Inner.GetBridge().GetCounters();
	EXPECT_EQ(counters.Starts, 2u);
	EXPECT_EQ(counters.Retries, 1u);
	EXPECT_EQ(counters.Kills, 1u);
	EXPECT_EQ(counters.Exports, 3u) << "three exports served";
	EXPECT_EQ(service.GetCounters().CrashedRefusals, 0u) << "none crashed";
}

// A missing file created later exports again (a recorded absent input, decision 22); an input outside every mount is IMP012
// (decision 32); a cache file's edit exports again (decision 21's typed inputs).
TEST_F(BlenderEndToEndTest, AMissingFileCreatedOrACacheEditedExportsAgainAndAnOutsideInputIsImp012)
{
	Copy("missing.blend");
	Copy("outside.blend");
	Copy("cache.blend");
	FString cacheName;
	for (const auto& entry : std::filesystem::directory_iterator(Fixtures / "caches"))
	{
		if (entry.path().stem() == "cache")
		{
			cacheName = FString::Format("caches/{}", FString::FromPath(entry.path().filename()));
			Copy(cacheName.View());
		}
	}
	ASSERT_FALSE(cacheName.IsEmpty());
	StartRegistry();
	{
		CBuildService* const serviceStarted = StartService();
		ASSERT_NE(serviceStarted, nullptr);
		CBuildService& service = *serviceStarted;
		ASSERT_TRUE(Resolve());   // the first imports' labels (outside.blend's export fails: IMP012)
		FString failure;
		ASSERT_EQ(Build(service, IdOf("/Project/missing.blend"), &failure), EEnsureResult::Ready) << failure.CStr();
		ASSERT_EQ(Build(service, IdOf("/Project/cache.blend"), &failure), EEnsureResult::Ready) << failure.CStr();
		EXPECT_EQ(Build(service, IdOf("/Project/outside.blend"), &failure), EEnsureResult::Failed);
		EXPECT_TRUE(failure.Contains("IMP012")) << failure.CStr();
		EXPECT_TRUE(failure.Contains("outside_outside.png")) << failure.CStr();
		EndServices();
	}
	// The missing image written; the cache rewritten with 64 bytes more after its end (an Alembic archive's reader goes by the
	// offsets its header holds, so the cube reads as before: the content changed, the mesh did not).
	ASSERT_TRUE(platform::WriteFileBytes(
		ContentPath("textures/missing_missing.png"),
		platform::ReadFileBytes(Fixtures / "textures" / "main_color.png").value_or(std::vector<uint8>())));
	{
		std::vector<uint8> bytes =
			platform::ReadFileBytes(ContentPath(cacheName.View())).value_or(std::vector<uint8>());
		ASSERT_FALSE(bytes.empty());
		bytes.insert(bytes.end(), 64u, static_cast<uint8>(0u));
		std::filesystem::path temporary = ContentPath(cacheName.View());
		temporary += "@";
		ASSERT_TRUE(platform::WriteFileBytes(temporary, bytes));
		FString error;
		ASSERT_TRUE(test::RenameWithRetry(temporary, ContentPath(cacheName.View()), &error)) << error.CStr();
	}
	Rescan({ "/Project/textures/missing_missing.png", MountPathOf(cacheName.View()).View() });
	CBuildService* const serviceStarted = StartService();
	ASSERT_NE(serviceStarted, nullptr);
	CBuildService& service = *serviceStarted;
	FString failure;
	ASSERT_EQ(Build(service, IdOf("/Project/missing.blend"), &failure), EEnsureResult::Ready) << failure.CStr();
	EXPECT_EQ(service.GetCounters().Translated, 1u) << "the created image's model exported again";
	ASSERT_EQ(Build(service, IdOf("/Project/cache.blend"), &failure), EEnsureResult::Ready) << failure.CStr();
	EXPECT_EQ(service.GetCounters().Translated, 2u) << "the edited cache's model exported again";
}

// Composed and packed images (decision 46): main.blend's packed emission and its metallic-roughness composed from two files are
// images the export wrote, so Image: values whose textures build; its base colour passes through, so the material's slot names
// that file's own texture record, and its repaint rebuilds that texture alone, with no export.
TEST_F(BlenderEndToEndTest, ComposedAndPackedImagesBuildAndAPassThroughRepaintRebuildsItsTextureAlone)
{
	Copy("lib.blend");
	Copy("main.blend");
	for (const FStringView texture :
		{ "textures/main_color.png", "textures/main_metal.png", "textures/main_rough.png" })
	{
		Copy(texture);
	}
	StartRegistry();
	CBuildService* const serviceStarted = StartService();
	ASSERT_NE(serviceStarted, nullptr);
	CBuildService& service = *serviceStarted;
	ASSERT_TRUE(Resolve());
	FString failure;
	ASSERT_EQ(Build(service, IdOf(MainPath), &failure), EEnsureResult::Ready) << failure.CStr();
	// Every embedded image of the export builds as a texture.
	std::vector<SAssetId64> embedded;
	{
		const CRegistryView& view = Registry->Live();
		const std::optional<SRecordId> record = view.FindByPath(MainPath);
		ASSERT_TRUE(record.has_value());
		view.ForEachSubEntry(*record, [&] (SRecordId Sub)
		{
			SAssetData data;
			if (view.GetRecord(Sub, data) && data.Name.View().StartsWith("image:")
				&& HasAnyFlags(data.Flags, ERecordFlags::Embedded))
			{
				embedded.push_back(data.Id64);
			}
		});
	}
	EXPECT_GE(embedded.size(), 2u) << "the packed emission and the composed metallic-roughness";
	for (const SAssetId64 id : embedded)
	{
		EXPECT_EQ(Build(service, id, &failure), EEnsureResult::Ready) << failure.CStr();
	}
	const SAssetId64 color = IdOf("/Project/textures/main_color.png");
	ASSERT_EQ(Build(service, color, &failure), EEnsureResult::Ready) << failure.CStr();
	EndServices();
	const std::optional<SBuildStateEntry> entry = TranslateEntryOf(MainPath);
	ASSERT_TRUE(entry.has_value());
	EXPECT_EQ(
		std::count_if(
			entry->ValueNames.begin(), entry->ValueNames.end(),
			[] (const FString& Name) { return Name.View().StartsWith("Image:"); }),
		static_cast<std::ptrdiff_t>(embedded.size()))
		<< "one value per embedded image";
	SModelIntermediate intermediate;
	FString error;
	const std::vector<uint8> bytes = ValueOf(*entry, ModelIntermediateValue);
	ASSERT_TRUE(ReadModelIntermediate(bytes, intermediate, error)) << error.CStr();
	bool bNamesColor = false;
	for (const SModelMaterial& material : intermediate.Materials)
	{
		bNamesColor = bNamesColor
			|| (material.SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)]
					== FString("/Project/textures/main_color.png")
				&& material.SlotLabels[static_cast<uint32>(EModelMaterialSlot::BaseColor)].IsEmpty());
	}
	EXPECT_TRUE(bNamesColor) << "the base colour's slot names the file's own texture record";

	// The pass-through image repainted (another of the fixtures' PNGs): its texture rebuilds, nothing exports.
	const uint64 exports = CExternalTools::Get().GetCounters().Exports;
	ASSERT_TRUE(platform::WriteFileBytes(
		ContentPath("textures/main_color.png"),
		platform::ReadFileBytes(Fixtures / "textures" / "main_metal.png").value_or(std::vector<uint8>())));
	Rescan({ "/Project/textures/main_color.png" });
	CBuildService* const againStarted = StartService();
	ASSERT_NE(againStarted, nullptr);
	CBuildService& again = *againStarted;
	ASSERT_EQ(Build(again, color, &failure), EEnsureResult::Ready) << failure.CStr();
	ASSERT_EQ(Build(again, IdOf(MainPath), &failure), EEnsureResult::Ready) << failure.CStr();
	EXPECT_EQ(again.GetCounters().Builds, 1u) << "the texture alone";
	EXPECT_EQ(again.GetCounters().Translated, 0u) << "no export";
	EXPECT_EQ(CExternalTools::Get().GetCounters().Exports, exports);
}

// A file the export both copies and composes into another of its images is no pass-through (M's request (k), the cross-piece
// review's recheck-1): shared.blend uses one PNG as a base colour (copied) and alone as a roughness (composed, named after the
// same stem); alpha.blend uses one PNG as a base colour (copied) and with a separate alpha image as another base colour
// (composed, named after both image datablocks). So the copy is an image the export wrote too (two Image: values a model), the
// PNG is an input, and its repaint exports both models again with every image of theirs changed - the composed ones included.
TEST_F(BlenderEndToEndTest, AFileCopiedAndComposedIsAnInputAndItsRepaintChangesTheComposedImage)
{
	for (const FStringView file : {
		"shared.blend", "textures/shared_shared.png", "alpha.blend", "textures/alpha_albedo.png",
		"textures/alpha_opacity.png"
	})
	{
		Copy(file);
	}
	StartRegistry();
	const FStringView models[] = { "/Project/shared.blend", "/Project/alpha.blend" };
	std::map<FString, std::vector<uint8>> before[2];
	{
		CBuildService* const serviceStarted = StartService();
		ASSERT_NE(serviceStarted, nullptr);
		CBuildService& service = *serviceStarted;
		ASSERT_TRUE(Resolve());
		for (const FStringView model : models)
		{
			FString failure;
			ASSERT_EQ(Build(service, IdOf(model), &failure), EEnsureResult::Ready) << failure.CStr();
		}
		EndServices();
	}
	for (size_t i = 0u; i < 2u; ++i)
	{
		const std::optional<SBuildStateEntry> entry = TranslateEntryOf(models[i]);
		ASSERT_TRUE(entry.has_value());
		before[i] = ImageValuesOf(*entry);
		EXPECT_EQ(before[i].size(), 2u) << FString(models[i]).CStr()
			<< ": the copy and the composed image, both images the export wrote";
	}

	// Both PNGs repainted (other fixture PNGs of the same size): each model exports again.
	ASSERT_TRUE(platform::WriteFileBytes(
		ContentPath("textures/shared_shared.png"),
		platform::ReadFileBytes(Fixtures / "textures" / "main_metal.png").value_or(std::vector<uint8>())));
	ASSERT_TRUE(platform::WriteFileBytes(
		ContentPath("textures/alpha_albedo.png"),
		platform::ReadFileBytes(Fixtures / "textures" / "main_rough.png").value_or(std::vector<uint8>())));
	Rescan({ "/Project/textures/shared_shared.png", "/Project/textures/alpha_albedo.png" });
	{
		CBuildService* const serviceStarted = StartService();
		ASSERT_NE(serviceStarted, nullptr);
		CBuildService& service = *serviceStarted;
		for (const FStringView model : models)
		{
			FString failure;
			ASSERT_EQ(Build(service, IdOf(model), &failure), EEnsureResult::Ready) << failure.CStr();
		}
		EXPECT_EQ(service.GetCounters().Translated, 2u) << "the repainted PNG is an input of both models' exports";
		EndServices();
	}
	for (size_t i = 0u; i < 2u; ++i)
	{
		const std::optional<SBuildStateEntry> entry = TranslateEntryOf(models[i]);
		ASSERT_TRUE(entry.has_value());
		const std::map<FString, std::vector<uint8>> after = ImageValuesOf(*entry);
		EXPECT_EQ(after.size(), before[i].size());
		uint32 changed = 0u;
		for (const auto& [name, bytes] : before[i])
		{
			const auto found = after.find(name);
			const bool bChanged = found != after.end() && !found->second.empty() && found->second != bytes;
			EXPECT_TRUE(bChanged) << FString(models[i]).CStr() << ": " << name.CStr() << " did not follow the repaint";
			changed += bChanged ? 1u : 0u;
		}
		std::printf(
			"[ real ] %s: %u of %zu images the export wrote changed with the repaint\n", FString(models[i]).CStr(),
			changed, before[i].size());
	}
}

// A UDIM tile's file that the export both copies and composes (the XF2 review's UDIM finding): udim.blend's UDIM image is one
// material's roughness, so the export composes its tile 1001, and the tile's file, loaded as a plain image, is another's base
// colour, copied. The exporter's record names the tile's own file, not the image's "<UDIM>" path, so the file is no
// pass-through: both images are Image: values, and its repaint exports again and changes them.
TEST_F(BlenderEndToEndTest, AUdimTilesFileCopiedAndComposedIsAnInputAndItsRepaintExportsAgain)
{
	constexpr FStringView model = "/Project/udim.blend";
	Copy("udim.blend");
	Copy("textures/udim_tile.1001.png");
	StartRegistry();
	std::map<FString, std::vector<uint8>> before;
	{
		CBuildService* const serviceStarted = StartService();
		ASSERT_NE(serviceStarted, nullptr);
		CBuildService& service = *serviceStarted;
		ASSERT_TRUE(Resolve());
		FString failure;
		ASSERT_EQ(Build(service, IdOf(model), &failure), EEnsureResult::Ready) << failure.CStr();
		EndServices();
		const std::optional<SBuildStateEntry> entry = TranslateEntryOf(model);
		ASSERT_TRUE(entry.has_value());
		for (const FString& diagnostic : entry->Diagnostics)
		{
			std::printf("[ real ] udim.blend: %s\n", diagnostic.CStr());
		}
		before = ImageValuesOf(*entry);
		EXPECT_EQ(before.size(), 2u) << "the copied tile file and the composed tile, both images the export wrote";
	}

	// The tile's file repainted (another of the fixtures' 8x8 PNGs): the model exports again, and both images change.
	ASSERT_TRUE(platform::WriteFileBytes(
		ContentPath("textures/udim_tile.1001.png"),
		platform::ReadFileBytes(Fixtures / "textures" / "main_metal.png").value_or(std::vector<uint8>())));
	Rescan({ "/Project/textures/udim_tile.1001.png" });
	CBuildService* const serviceStarted = StartService();
	ASSERT_NE(serviceStarted, nullptr);
	CBuildService& service = *serviceStarted;
	FString failure;
	ASSERT_EQ(Build(service, IdOf(model), &failure), EEnsureResult::Ready) << failure.CStr();
	EXPECT_EQ(service.GetCounters().Translated, 1u) << "the tile's file is an input of the export";
	EndServices();
	const std::optional<SBuildStateEntry> entry = TranslateEntryOf(model);
	ASSERT_TRUE(entry.has_value());
	const std::map<FString, std::vector<uint8>> after = ImageValuesOf(*entry);
	uint32 changed = 0u;
	for (const auto& [name, bytes] : before)
	{
		const auto found = after.find(name);
		const bool bChanged = found != after.end() && !found->second.empty() && found->second != bytes;
		EXPECT_TRUE(bChanged) << name.CStr() << " did not follow the repaint";
		changed += bChanged ? 1u : 0u;
	}
	std::printf(
		"[ real ] udim.blend: %u of %zu images the export wrote changed with the tile's repaint\n", changed,
		before.size());
}


namespace
{
// The bytes of the PNG or JPEG of an `Image:<label>` value (TranslatedImage.h), empty when it is none.
std::vector<uint8> TranslatedImageBytes (std::span<const uint8> Value)
{
	const std::optional<STranslatedImage> image = ReadTranslatedImage(Value);
	return image ? std::vector<uint8>(image->Image.begin(), image->Image.end()) : std::vector<uint8>();
}
}


// Image file names the exporter would get wrong on Windows (the XF2 review's Codex findings 1 and 2): names.blend's generated
// image "../names_escape", which the exporter names a file after, '/' and all; and textures/names_wood.png, one material's
// base colour, beside textures/names_WOOD.webp, another's, whose PNG the exporter names "names_WOOD.png" - a name other than
// the first PNG's for Python, one file for Windows. The export script names those files itself: nothing is written outside
// the export's folder, the escape's material names an image the export wrote, and each wood material holds its own pixels -
// the PNG's its file's (a pass-through, or a copy of its bytes), the WebP's an embedded PNG of other bytes; every embedded
// image's texture builds.
TEST_F(BlenderEndToEndTest, AnImageNameThatClimbsOrDiffersOnlyInCaseIsAFileOfItsOwnInTheExportsFolder)
{
	constexpr FStringView model = "/Project/names.blend";
	Copy("names.blend");
	Copy("textures/names_wood.png");
	Copy("textures/names_WOOD.webp");
	StartRegistry();
	{
		CBuildService* const serviceStarted = StartService();
		ASSERT_NE(serviceStarted, nullptr);
		CBuildService& service = *serviceStarted;
		ASSERT_TRUE(Resolve());
		FString failure;
		ASSERT_EQ(Build(service, IdOf(model), &failure), EEnsureResult::Ready) << failure.CStr();
		std::vector<std::pair<FString, SAssetId64>> embedded;
		{
			const CRegistryView& view = Registry->Live();
			const std::optional<SRecordId> record = view.FindByPath(model);
			ASSERT_TRUE(record.has_value());
			view.ForEachSubEntry(*record, [&] (SRecordId Sub)
			{
				SAssetData data;
				if (view.GetRecord(Sub, data) && data.Name.View().StartsWith("image:")
					&& HasAnyFlags(data.Flags, ERecordFlags::Embedded))
				{
					embedded.emplace_back(data.Name, data.Id64);
				}
			});
		}
		EXPECT_GE(embedded.size(), 2u) << "the escape's image and the WebP's PNG";
		for (const auto& [label, id] : embedded)
		{
			EXPECT_EQ(Build(service, id, &failure), EEnsureResult::Ready)
				<< label.CStr() << "'s texture: " << failure.CStr();
		}
		EndServices();
	}
	const std::optional<SBuildStateEntry> entry = TranslateEntryOf(model);
	ASSERT_TRUE(entry.has_value());
	for (const FString& diagnostic : entry->Diagnostics)
	{
		std::printf("[ real ] names.blend: %s\n", diagnostic.CStr());
		EXPECT_FALSE(diagnostic.Contains("is not in the export")) << diagnostic.CStr();
	}

	// Nothing outside the export's folder: no file the escape's name would make anywhere below the bridge's folders.
	uint32 strays = 0u;
	std::error_code ec;
	for (auto it = std::filesystem::recursive_directory_iterator(DdcRoot() / "Tmp", ec);
		!ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
	{
		if (it->path().filename() == "names_escape.png")
		{
			const FString stray = FString::FromPath(it->path());
			std::printf("[ real ] written outside its export's folder: %s\n", stray.CStr());
			++strays;
		}
	}
	EXPECT_EQ(strays, 0u);

	SModelIntermediate intermediate;
	FString error;
	ASSERT_TRUE(ReadModelIntermediate(ValueOf(*entry, ModelIntermediateValue), intermediate, error)) << error.CStr();
	const uint32 slot = static_cast<uint32>(EModelMaterialSlot::BaseColor);
	const auto materialOf = [&] (FStringView Label) -> const SModelMaterial*
	{
		const auto found = std::find_if(
			intermediate.Materials.begin(), intermediate.Materials.end(),
			[&] (const SModelMaterial& Material) { return Material.Label == Label; });
		return found != intermediate.Materials.end() ? &*found : nullptr;
	};
	// The pixels of a material's base colour: its texture file's bytes, or the embedded image's.
	const auto pixelsOf = [&] (const SModelMaterial& Material) -> std::vector<uint8>
	{
		const FString& path = Material.SlotMountPaths[slot];
		const FString& label = Material.SlotLabels[slot];
		if (path == FString(model) && label.View().StartsWith("image:"))
		{
			return TranslatedImageBytes(ValueOf(*entry, FString::Format("Image:{}", label.View().Mid(6u)).View()));
		}
		if (path.View().StartsWith("/Project/") && label.IsEmpty())
		{
			return platform::ReadFileBytes(ContentPath(path.View().Mid(9u))).value_or(std::vector<uint8>());
		}
		return {};
	};
	const SModelMaterial* const escape = materialOf("material:EscapeMaterial");
	const SModelMaterial* const wood = materialOf("material:WoodMaterial");
	const SModelMaterial* const webp = materialOf("material:WoodWebpMaterial");
	ASSERT_TRUE(escape != nullptr && wood != nullptr && webp != nullptr);
	EXPECT_EQ(escape->SlotMountPaths[slot], FString(model))
		<< "the escape's image is one the export wrote: '" << escape->SlotLabels[slot].CStr() << "'";
	EXPECT_FALSE(pixelsOf(*escape).empty()) << "no translated image for '" << escape->SlotLabels[slot].CStr() << "'";
	const std::vector<uint8> woodFile =
		platform::ReadFileBytes(ContentPath("textures/names_wood.png")).value_or(std::vector<uint8>());
	ASSERT_FALSE(woodFile.empty());
	EXPECT_TRUE(pixelsOf(*wood) == woodFile)
		<< "the wood's base colour is its PNG: " << wood->SlotMountPaths[slot].CStr() << "#"
		<< wood->SlotLabels[slot].CStr();
	EXPECT_EQ(webp->SlotMountPaths[slot], FString(model)) << "the WebP's base colour is the PNG the export wrote of it";
	const std::vector<uint8> webpPixels = pixelsOf(*webp);
	EXPECT_FALSE(webpPixels.empty()) << "no translated image for '" << webp->SlotLabels[slot].CStr() << "'";
	EXPECT_TRUE(webpPixels != woodFile) << "the WebP's PNG holds the wood PNG's bytes";
	std::printf(
		"[ real ] names.blend: the escape's image '%s', the wood's %s#%s, the WebP's '%s'\n",
		escape->SlotLabels[slot].CStr(), wood->SlotMountPaths[slot].CStr(), wood->SlotLabels[slot].CStr(),
		webp->SlotLabels[slot].CStr());
}

// A file that only holds the bytes of an image the export wrote is no pass-through of it (the XF2 review's Codex finding 3):
// decoy.blend's base colour is textures/decoy_rock.webp, of which the export writes a PNG, "decoy_rock.png", and it holds an
// unused image of textures/decoy_rock.png, which does not exist yet. That file is then written with the PNG's very bytes (the
// Translate's value), so a file of the PNG's stem holds them. The exporter's record names what the PNG was written from - the
// WebP - so the PNG stays an image the export wrote: the material keeps naming it, and the WebP stays an input whose
// repaint exports again and changes it.
TEST_F(BlenderEndToEndTest, AFileThatOnlyHoldsAWrittenImagesBytesIsNoPassThroughOfIt)
{
	constexpr FStringView model = "/Project/decoy.blend";
	Copy("decoy.blend");
	Copy("textures/decoy_rock.webp");
	StartRegistry();
	const uint32 slot = static_cast<uint32>(EModelMaterialSlot::BaseColor);
	// The material's base colour: its slot's mount path and label, and its image's bytes when the export wrote it.
	const auto baseColour = [&] (FString& OutPath, FString& OutLabel) -> std::vector<uint8>
	{
		const std::optional<SBuildStateEntry> entry = TranslateEntryOf(model);
		SModelIntermediate intermediate;
		FString error;
		if (!entry || !ReadModelIntermediate(ValueOf(*entry, ModelIntermediateValue), intermediate, error))
		{
			ADD_FAILURE() << "no intermediate: " << error.CStr();
			return {};
		}
		const auto material = std::find_if(
			intermediate.Materials.begin(), intermediate.Materials.end(),
			[] (const SModelMaterial& Material) { return Material.Label == FString("material:DecoyMaterial"); });
		if (material == intermediate.Materials.end())
		{
			ADD_FAILURE() << "no material:DecoyMaterial";
			return {};
		}
		OutPath = material->SlotMountPaths[slot];
		OutLabel = material->SlotLabels[slot];
		return OutLabel.View().StartsWith("image:")
			? TranslatedImageBytes(ValueOf(*entry, FString::Format("Image:{}", OutLabel.View().Mid(6u)).View()))
			: std::vector<uint8>();
	};
	const auto buildModel = [&] () -> uint64
	{
		CBuildService* const service = StartService();
		if (service == nullptr)
		{
			return ~uint64 { 0u };
		}
		FString failure;
		EXPECT_EQ(Build(*service, IdOf(model), &failure), EEnsureResult::Ready) << failure.CStr();
		const uint64 translated = service->GetCounters().Translated;
		EndServices();
		return translated;
	};
	{
		CBuildService* const serviceStarted = StartService();
		ASSERT_NE(serviceStarted, nullptr);
		ASSERT_TRUE(Resolve());
		FString failure;
		ASSERT_EQ(Build(*serviceStarted, IdOf(model), &failure), EEnsureResult::Ready) << failure.CStr();
		EndServices();
	}
	FString path;
	FString label;
	const std::vector<uint8> png = baseColour(path, label);
	ASSERT_EQ(path, FString(model)) << "the base colour is the PNG the export wrote of the WebP";
	ASSERT_FALSE(png.empty()) << label.CStr();

	// The unused image's file written with the PNG's bytes: a recorded absent input, so the model exports again.
	ASSERT_TRUE(platform::WriteFileBytes(ContentPath("textures/decoy_rock.png"), png));
	Rescan({ "/Project/textures/decoy_rock.png" });
	EXPECT_EQ(buildModel(), 1u) << "the unused image's file was an absent input";
	const std::vector<uint8> again = baseColour(path, label);
	EXPECT_EQ(path, FString(model))
		<< "the PNG is still an image the export wrote, not a pass-through of the file that holds its bytes: "
		<< path.CStr() << "#" << label.CStr();

	// The WebP repainted: an input of the export, so the model exports again and its PNG changes.
	Replace("textures/decoy_rock.webp", "B/textures/decoy_rock.webp");
	Rescan({ "/Project/textures/decoy_rock.webp" });
	EXPECT_EQ(buildModel(), 1u) << "the WebP is an input of the export";
	const std::vector<uint8> repainted = baseColour(path, label);
	EXPECT_EQ(path, FString(model));
	EXPECT_TRUE(!repainted.empty() && repainted != png) << "the PNG of the repainted WebP";
	std::printf(
		"[ real ] decoy.blend: the base colour %s#%s %s the WebP's repaint\n", path.CStr(), label.CStr(),
		!repainted.empty() && repainted != png ? "followed" : "did NOT follow");
}

// One file under two names (the XF2 review's Codex finding 5): alias.blend's textures/alias_tex.png is one material's base
// colour (copied) and its hard link textures/alias_link.png another's roughness (composed). The export script compares files
// by identity, not by spelling, so the file feeds the composed image under either name and its copy is no pass-through:
// both images are Image: values, and a repaint through either name exports again and changes both. (In the field the two
// names are a long name and its 8.3 alias, which the engine maps to one mount path, so a pass-through then left the composed
// image stale; P: has no 8.3 names, and a hard link shows the same comparison.)
TEST_F(BlenderEndToEndTest, AFileAComposedImageNamesByAnotherSpellingIsNoPassThrough)
{
	constexpr FStringView model = "/Project/alias.blend";
	Copy("alias.blend");
	Copy("textures/alias_tex.png");
	std::error_code ec;
	std::filesystem::create_hard_link(
		ContentPath("textures/alias_tex.png"), ContentPath("textures/alias_link.png"), ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	StartRegistry();
	std::map<FString, std::vector<uint8>> before;
	{
		CBuildService* const serviceStarted = StartService();
		ASSERT_NE(serviceStarted, nullptr);
		CBuildService& service = *serviceStarted;
		ASSERT_TRUE(Resolve());
		FString failure;
		ASSERT_EQ(Build(service, IdOf(model), &failure), EEnsureResult::Ready) << failure.CStr();
		EndServices();
		const std::optional<SBuildStateEntry> entry = TranslateEntryOf(model);
		ASSERT_TRUE(entry.has_value());
		before = ImageValuesOf(*entry);
		EXPECT_EQ(before.size(), 2u) << "the copy and the composed image, both images the export wrote";
	}

	// The file repainted in place (both names see it): the model exports again, and both images change.
	ASSERT_TRUE(platform::WriteFileBytes(
		ContentPath("textures/alias_tex.png"),
		platform::ReadFileBytes(Fixtures / "textures" / "main_metal.png").value_or(std::vector<uint8>())));
	Rescan({ "/Project/textures/alias_tex.png", "/Project/textures/alias_link.png" });
	CBuildService* const serviceStarted = StartService();
	ASSERT_NE(serviceStarted, nullptr);
	CBuildService& service = *serviceStarted;
	FString failure;
	ASSERT_EQ(Build(service, IdOf(model), &failure), EEnsureResult::Ready) << failure.CStr();
	EXPECT_EQ(service.GetCounters().Translated, 1u);
	EndServices();
	const std::optional<SBuildStateEntry> entry = TranslateEntryOf(model);
	ASSERT_TRUE(entry.has_value());
	const std::map<FString, std::vector<uint8>> after = ImageValuesOf(*entry);
	uint32 changed = 0u;
	for (const auto& [name, bytes] : before)
	{
		const auto found = after.find(name);
		changed += found != after.end() && !found->second.empty() && found->second != bytes ? 1u : 0u;
	}
	EXPECT_EQ(changed, before.size());
	std::printf(
		"[ real ] alias.blend: %u of %zu images the export wrote changed with the repaint\n", changed, before.size());
}

// A file a geometry-nodes Import node reads (the cross-piece review's recheck-2): gnimport.blend's Import OBJ node reads
// meshes/gnimport_rock.obj (an unlinked Path), so the file is an input of the export: replaced by its B (one vertex raised),
// the model exports again and its intermediate moves that vertex. Its second Import node's Path is computed (linked from a
// String node): the Translate warns that it is not tracked (decision 21's form), naming the group and the node.
TEST_F(BlenderEndToEndTest, AGeometryNodesImportedFileIsAnInputAndAComputedPathIsAWarning)
{
	if (!std::filesystem::exists(Fixtures / "gnimport.blend"))
	{
		GTEST_SKIP()
			<< "make_fixtures.py wrote no gnimport.blend: this Blender has no Import OBJ node (it came in 4.5)";
	}
	constexpr FStringView model = "/Project/gnimport.blend";
	Copy("gnimport.blend");
	Copy("meshes/gnimport_rock.obj");
	StartRegistry();
	std::vector<uint8> a;
	{
		CBuildService* const serviceStarted = StartService();
		ASSERT_NE(serviceStarted, nullptr);
		CBuildService& service = *serviceStarted;
		ASSERT_TRUE(Resolve());
		FString failure;
		ASSERT_EQ(Build(service, IdOf(model), &failure), EEnsureResult::Ready) << failure.CStr();
		EndServices();
		const std::optional<SBuildStateEntry> entry = TranslateEntryOf(model);
		ASSERT_TRUE(entry.has_value());
		a = ValueOf(*entry, ModelIntermediateValue);
		const auto warned = std::find_if(
			entry->Diagnostics.begin(), entry->Diagnostics.end(), [] (const FString& Diagnostic)
		{
			return Diagnostic.Contains(
				"not tracked as an input: geometry-nodes import node ImportRock/Computed Import");
		});
		EXPECT_NE(warned, entry->Diagnostics.end()) << "the computed Path's warning";
		const auto other = std::find_if(
			entry->Diagnostics.begin(), entry->Diagnostics.end(),
			[] (const FString& Diagnostic) { return Diagnostic.Contains("Import Rock"); });
		EXPECT_EQ(other, entry->Diagnostics.end()) << "no warning for the node whose Path is a file: " << other->CStr();
	}
	Replace("meshes/gnimport_rock.obj", "B/meshes/gnimport_rock.obj");
	Rescan({ "/Project/meshes/gnimport_rock.obj" });
	CBuildService* const serviceStarted = StartService();
	ASSERT_NE(serviceStarted, nullptr);
	CBuildService& service = *serviceStarted;
	FString failure;
	ASSERT_EQ(Build(service, IdOf(model), &failure), EEnsureResult::Ready) << failure.CStr();
	EXPECT_EQ(service.GetCounters().Translated, 1u) << "the imported OBJ is an input of the export";
	EndServices();
	const std::optional<SBuildStateEntry> entry = TranslateEntryOf(model);
	ASSERT_TRUE(entry.has_value());
	const std::vector<std::array<uint8, 12>> before = PositionsOf(a);
	const std::vector<std::array<uint8, 12>> after = PositionsOf(ValueOf(*entry, ModelIntermediateValue));
	ASSERT_EQ(before.size(), after.size());
	ASSERT_FALSE(before.empty());
	uint32 moved = 0u;
	for (size_t i = 0u; i < before.size(); ++i)
	{
		moved += before[i] != after[i] ? 1u : 0u;
	}
	EXPECT_GT(moved, 0u) << "the OBJ's raised vertex is in the export";
	std::printf("[ real ] the imported OBJ's edit: %u of %zu exported vertices moved\n", moved, before.size());
}

// A file an Import node reads, replaced after Blender opened the .blend and before the script statted it (the XF2 review's
// Codex finding 4). Blender evaluates a file's modifiers when it opens it, so its Import nodes read their files then: the
// first export of gnimport.blend waits 2 s in Blender after the open (DebugDelayMs), and meanwhile its OBJ is replaced by B.
// The script reads every Import node's file again after its stat, so the export holds B's geometry - what a fresh export of
// a copy of the .blend holds - under B's stat, and a rebuild exports nothing more.
TEST_F(BlenderEndToEndTest, AnImportedFileReplacedWhileItsBlendOpensExportsTheNewFile)
{
	if (!std::filesystem::exists(Fixtures / "gnimport.blend"))
	{
		GTEST_SKIP()
			<< "make_fixtures.py wrote no gnimport.blend: this Blender has no Import OBJ node (it came in 4.5)";
	}
	constexpr FStringView model = "/Project/gnimport.blend";
	Copy("gnimport.blend");
	Copy("meshes/gnimport_rock.obj");
	Delaying = std::make_unique<CDelayingBlender>(DdcRoot(), 1u, 2000u);
	CExternalTools::Get().SetToolForTest(Delaying.get());
	std::atomic<bool> bSent { false };
	// On every exit: the services ended (no worker left inside a send, holding a copy of the hooks), then the hooks withdrawn
	// (they name bSent).
	using SFixture = std::remove_reference_t<decltype(*this)>;   // as above
	struct SResetHooks
	{
		SFixture& Test;
		~SResetHooks ()
		{
			Test.EndServices();
			ResetToolBridgeTestHooks();
		}
	} const resetHooks { *this };
	SToolBridgeTestHooks hooks;
	hooks.OnBeforeSend = [&bSent] (uint32 /*ProcessId*/) { bSent.store(true); };
	SetToolBridgeTestHooks(std::move(hooks));
	StartRegistry();
	std::vector<std::array<uint8, 12>> raced;
	{
		CBuildService* const serviceStarted = StartService();
		ASSERT_NE(serviceStarted, nullptr);
		CBuildService& service = *serviceStarted;
		const SAssetId64 id = IdOf(model);
		ASSERT_EQ(service.EnsureTranslate(id, EBuildPriority::Escalated), EEnsureResult::Building);
		ASSERT_TRUE(service.PumpUntil([&bSent] { return bSent.load(); }, 60.0)) << "the export is in Blender";
		std::this_thread::sleep_for(std::chrono::milliseconds(600));   // opened (a few ms): Blender waits 2 s before it goes on
		Replace("meshes/gnimport_rock.obj", "B/meshes/gnimport_rock.obj");
		ResetToolBridgeTestHooks();
		ASSERT_TRUE(Resolve());
		FString failure;
		ASSERT_EQ(Build(service, id, &failure), EEnsureResult::Ready) << failure.CStr();
		EXPECT_EQ(service.GetCounters().Translated, 1u) << "one export";
		EndServices();
		const std::optional<SBuildStateEntry> entry = TranslateEntryOf(model);
		ASSERT_TRUE(entry.has_value());
		raced = PositionsOf(ValueOf(*entry, ModelIntermediateValue));
	}

	// The reference: a copy of the .blend, exported now (its OBJ is B), with no delay - the one delayed request is spent - by
	// the same Blender process, which emptied its memory cache after the last request (the seam stays, so TearDown's
	// ResetForTest ends that process before it removes the case's folder).
	constexpr FStringView copy = "/Project/gnimport копія.blend";
	std::error_code ec;
	std::filesystem::copy_file(ContentPath("gnimport.blend"), ContentPath("gnimport копія.blend"), ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	Rescan({ copy, "/Project/meshes/gnimport_rock.obj" });
	CBuildService* const serviceStarted = StartService();
	ASSERT_NE(serviceStarted, nullptr);
	CBuildService& service = *serviceStarted;
	ASSERT_TRUE(Resolve());
	FString failure;
	ASSERT_EQ(Build(service, IdOf(copy), &failure), EEnsureResult::Ready) << failure.CStr();
	ASSERT_EQ(Build(service, IdOf(model), &failure), EEnsureResult::Ready) << failure.CStr();
	EXPECT_EQ(service.GetCounters().Translated, 1u)
		<< "the copy's export alone: the raced export's recorded OBJ is the file there is";
	EndServices();
	const std::optional<SBuildStateEntry> reference = TranslateEntryOf(copy);
	ASSERT_TRUE(reference.has_value());
	const std::vector<std::array<uint8, 12>> fresh = PositionsOf(ValueOf(*reference, ModelIntermediateValue));
	ASSERT_FALSE(fresh.empty());
	EXPECT_TRUE(raced == fresh) << "the raced export holds the replaced OBJ's geometry";
	const std::optional<SBuildStateEntry> after = TranslateEntryOf(model);
	ASSERT_TRUE(after.has_value());
	EXPECT_TRUE(PositionsOf(ValueOf(*after, ModelIntermediateValue)) == fresh)
		<< "the model's geometry is the OBJ's there is";
	std::printf(
		"[ real ] the OBJ replaced while gnimport.blend opened: its export %s the replaced file's geometry\n",
		raced == fresh ? "holds" : "does NOT hold");
}

// WebP base colours (the cross-piece review's determinism-1): the export also writes a PNG of a WebP image as its texture's
// source (export_compressed_images_fallback), so each of webp.blend's two materials - a packed WebP's and a WebP file's - names
// an embedded image in its base colour slot, a PNG the export wrote (an Image: value of the Translate), and the Translate warns
// for each WebP, naming its image datablock ("convert it to PNG or JPEG"). The WebP file feeds that PNG, so it is no
// pass-through: replaced by its B, the model exports again and the PNG's value changes. The exporter names the PNG as the
// WebP, so its label is `image:<name>#2`, a '#' in it, and each of those textures builds (the cross-piece fix texture-1;
// seen failing at 290572ee's Texture builder, which took what follows the last '#': "sub-asset '2' is no variant").
TEST_F(BlenderEndToEndTest, AWebpBaseColourIsThePngTheExportWroteAndIsAWarning)
{
	constexpr FStringView model = "/Project/webp.blend";
	Copy("webp.blend");
	Copy("textures/webp_file.webp");
	StartRegistry();
	CBuildService* const serviceStarted = StartService();
	ASSERT_NE(serviceStarted, nullptr);
	CBuildService& service = *serviceStarted;
	ASSERT_TRUE(Resolve());
	FString failure;
	ASSERT_EQ(Build(service, IdOf(model), &failure), EEnsureResult::Ready) << failure.CStr();
	std::set<FString> embedded;   // the labels of the model's embedded images
	{
		const CRegistryView& view = Registry->Live();
		const std::optional<SRecordId> record = view.FindByPath(model);
		ASSERT_TRUE(record.has_value());
		view.ForEachSubEntry(*record, [&] (SRecordId Sub)
		{
			SAssetData data;
			if (view.GetRecord(Sub, data) && data.Name.View().StartsWith("image:")
				&& HasAnyFlags(data.Flags, ERecordFlags::Embedded))
			{
				embedded.insert(data.Name);
			}
		});
	}
	for (const FString& label : embedded)
	{
		EXPECT_EQ(Build(service, IdOf(FString::Format("{}#{}", model, label).View()), &failure), EEnsureResult::Ready)
			<< label.CStr() << "'s texture: " << failure.CStr();
	}
	EndServices();
	std::optional<SBuildStateEntry> entry = TranslateEntryOf(model);
	ASSERT_TRUE(entry.has_value());
	SModelIntermediate intermediate;
	FString error;
	const std::vector<uint8> bytes = ValueOf(*entry, ModelIntermediateValue);
	ASSERT_TRUE(ReadModelIntermediate(bytes, intermediate, error)) << error.CStr();
	FString fileLabel;
	for (const FStringView name : { "PackedWebp", "FileWebp" })
	{
		const FString materialLabel = FString::Format("material:{}Material", name);
		const auto material = std::find_if(
			intermediate.Materials.begin(), intermediate.Materials.end(),
			[&] (const SModelMaterial& Material) { return Material.Label == materialLabel; });
		ASSERT_NE(material, intermediate.Materials.end()) << materialLabel.CStr();
		const uint32 slot = static_cast<uint32>(EModelMaterialSlot::BaseColor);
		EXPECT_EQ(material->SlotMountPaths[slot], FString(model))
			<< materialLabel.CStr() << ": the slot names an image the export wrote";
		const FString& label = material->SlotLabels[slot];
		EXPECT_TRUE(embedded.contains(label))
			<< materialLabel.CStr() << " names '" << label.CStr() << "', no embedded image";
		EXPECT_TRUE(
			label.View().StartsWith("image:")
			&& !ValueOf(*entry, FString::Format("Image:{}", label.View().Mid(6u)).View()).empty())
			<< materialLabel.CStr() << ": no translated image for '" << label.CStr() << "'";
		fileLabel = name == FStringView("FileWebp") ? material->SlotLabels[slot] : fileLabel;
		const FString warning = FString::Format("image '{}' is written as WebP", name);
		const auto warned = std::find_if(
			entry->Diagnostics.begin(), entry->Diagnostics.end(), [&] (const FString& Diagnostic)
		{
			return Diagnostic.Contains(warning.View()) && Diagnostic.Contains("convert it to PNG or JPEG");
		});
		ASSERT_NE(warned, entry->Diagnostics.end()) << "the warning: " << warning.CStr();
		std::printf("[ real ] %s\n", warned->CStr());
	}
	ASSERT_TRUE(fileLabel.View().StartsWith("image:"));
	const FString fileValue = FString::Format("Image:{}", fileLabel.View().Mid(6u));
	const std::map<FString, std::vector<uint8>> before = ImageValuesOf(*entry);
	ASSERT_TRUE(before.contains(fileValue)) << fileValue.CStr();

	Replace("textures/webp_file.webp", "B/textures/webp_file.webp");
	Rescan({ "/Project/textures/webp_file.webp" });
	CBuildService* const againStarted = StartService();
	ASSERT_NE(againStarted, nullptr);
	CBuildService& again = *againStarted;
	ASSERT_EQ(Build(again, IdOf(model), &failure), EEnsureResult::Ready) << failure.CStr();
	EXPECT_EQ(again.GetCounters().Translated, 1u) << "the WebP file is an input of the export, not a pass-through";
	EndServices();
	entry = TranslateEntryOf(model);
	ASSERT_TRUE(entry.has_value());
	const std::map<FString, std::vector<uint8>> after = ImageValuesOf(*entry);
	ASSERT_TRUE(after.contains(fileValue)) << fileValue.CStr();
	EXPECT_NE(after.at(fileValue), before.at(fileValue)) << "the PNG of the replaced WebP";
	std::printf(
		"[ real ] WebP base colours: %zu embedded images; the PNG of the WebP file %s its edit\n", embedded.size(),
		after.at(fileValue) != before.at(fileValue) ? "followed" : "did NOT follow");
}

// The hard cancel (decision 18): Quiesce, its window shortened, during an export ends it at once - the export's process
// killed - and the Translate step commits nothing.
TEST_F(BlenderEndToEndTest, QuiesceDuringAnExportKillsItAndTheTranslateCommitsNothing)
{
	Copy("lib.blend");
	Delaying = std::make_unique<CDelayingBlender>(DdcRoot(), 1u, 20000u);
	CExternalTools::Get().SetToolForTest(Delaying.get());
	std::atomic<bool> bSent { false };
	// On every exit: the services ended (no worker left inside a send, holding a copy of the hooks), then the hooks withdrawn
	// (they name bSent).
	using SFixture = std::remove_reference_t<decltype(*this)>;   // as above
	struct SResetHooks
	{
		SFixture& Test;
		~SResetHooks ()
		{
			Test.EndServices();
			ResetToolBridgeTestHooks();
		}
	} const resetHooks { *this };
	SToolBridgeTestHooks hooks;
	hooks.OnBeforeSend = [&bSent] (uint32 /*ProcessId*/) { bSent.store(true); };
	SetToolBridgeTestHooks(std::move(hooks));
	StartRegistry();
	CBuildService* const serviceStarted = StartService();
	ASSERT_NE(serviceStarted, nullptr);
	CBuildService& service = *serviceStarted;
	service.SetQuiesceWindowForTest(1.0);
	const SAssetId64 lib = IdOf(LibPath);
	ASSERT_EQ(service.EnsureTranslate(lib, EBuildPriority::Escalated), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([&bSent] { return bSent.load(); }, 60.0)) << "the export is in Blender";
	std::this_thread::sleep_for(std::chrono::milliseconds(300));   // written: Blender waits 20 s before it exports
	const auto start = std::chrono::steady_clock::now();
	service.Quiesce();
	const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	ResetToolBridgeTestHooks();
	EXPECT_LT(seconds, 10.0) << "Quiesce waited for the export";
	EXPECT_GE(Delaying->Inner.GetBridge().GetCounters().Kills, 1u) << "the export's process killed";
	EXPECT_EQ(Delaying->Inner.GetBridge().GetCounters().Exports, 0u);
	EndServices();
	EXPECT_FALSE(TranslateEntryOf(LibPath).has_value()) << "the aborted Translate committed";
}

// The corpus run (piece M's verification): Analyze and a Translate of every .blend below the folder FRT_BLEND_CORPUS_DIR names,
// read in place as the /Engine mount's content - no copy; the registry writes no meta without a lifecycle, and the build
// service, the label index and the bridge write only below the scratch project and its DDC. Prints counts and timings, never
// a path or a name (the user's own files are personal). DISABLED_: run by hand, with no blender.exe of anyone else running.
TEST_F(BlenderEndToEndTest, DISABLED_ACorpusFolderAnalyzesAndTranslates)
{
	EngineContent = platform::GetEnvironmentPath("FRT_BLEND_CORPUS_DIR");
	if (EngineContent.empty() || !std::filesystem::is_directory(EngineContent))
	{
		GTEST_SKIP() << "FRT_BLEND_CORPUS_DIR names no folder";
	}
	std::vector<FString> blends;
	uint64 bytes = 0u;
	for (const auto& entry : std::filesystem::recursive_directory_iterator(
		EngineContent, std::filesystem::directory_options::skip_permission_denied))
	{
		if (entry.is_regular_file() && entry.path().extension() == ".blend")
		{
			FString relative = FString::FromPath(entry.path().lexically_relative(EngineContent));
			relative.ReplaceCharInline('\\', '/');
			blends.push_back(FString::Format("/Engine/{}", relative));
			bytes += entry.file_size();
		}
	}
	ASSERT_FALSE(blends.empty());
	using clock = std::chrono::steady_clock;
	const auto seconds = [] (clock::time_point Start)
	{
		return std::chrono::duration<double>(clock::now() - Start).count();
	};

	clock::time_point start = clock::now();
	StartRegistry();
	const double scan = seconds(start);
	uint32 pending = 0u;
	uint32 analyzeFailed = 0u;
	for (const FString& path : blends)
	{
		const std::optional<SStoredFile> stored = FindStoredFile(Registry->Live(), path);
		pending += stored && HasAnyFlags(stored->Flags, ERecordFlags::LabelsPending) ? 1u : 0u;
		analyzeFailed += !stored || !stored->Record.IsValid() ? 1u : 0u;
	}
	// Analyze again, one file at a time: the header and the label-index lookup (a miss now).
	start = clock::now();
	for (const FString& path : blends)
	{
		if (Registry->RequestAnalyze(path.View()))
		{
			ASSERT_TRUE(Settle());
		}
	}
	const double analyze = seconds(start);

	CBuildService* const serviceStarted = StartService();
	ASSERT_NE(serviceStarted, nullptr);
	CBuildService& service = *serviceStarted;
	start = clock::now();
	const bool bResolved = Resolver->ResolveNow(1800.0);
	ASSERT_TRUE(Settle());
	const double resolve = seconds(start);
	const SExternalToolCounters tool = CExternalTools::Get().GetCounters();

	uint32 labelled = 0u;
	uint32 subs = 0u;
	uint32 meshes = 0u;
	uint32 materials = 0u;
	uint32 images = 0u;
	uint32 embedded = 0u;
	uint32 warnings = 0u;
	std::map<FString, uint32> failures;
	const CRegistryView& view = Registry->Live();
	for (const FString& path : blends)
	{
		const std::optional<SStoredFile> stored = FindStoredFile(view, path);
		if (!stored || !stored->Record.IsValid())
		{
			continue;
		}
		if (HasAnyFlags(stored->Flags, ERecordFlags::LabelsPending))
		{
			// Why: the failure an Ensure settled on, else the first code of its failed Translate step's entry (the resolver's
			// request, which no Ensure of the record made).
			FString why;
			(void)service.GetFailure(IdOf(path.View()), why);
			FString code = why.IsEmpty() ? FString() : CodeOf(why.View());
			if (const std::optional<SBuildStateEntry> entry = TranslateEntryOf(path.View());
				entry && (code.IsEmpty() || code == "(no code)"))
			{
				for (const FString& diagnostic : entry->Diagnostics)
				{
					if (const FString found = CodeOf(diagnostic.View()); found != "(no code)")
					{
						code = found;
						break;
					}
				}
			}
			++failures[code.IsEmpty() ? FString("(still pending, no failure)") : code];
			continue;
		}
		++labelled;
		view.ForEachSubEntry(stored->Record, [&] (SRecordId Sub)
		{
			SAssetData data;
			if (!view.GetRecord(Sub, data))
			{
				return;
			}
			++subs;
			meshes += data.Name.View().StartsWith("mesh:") ? 1u : 0u;
			materials += data.Name.View().StartsWith("material:") ? 1u : 0u;
			images += data.Name.View().StartsWith("image:") ? 1u : 0u;
			embedded +=
				data.Name.View().StartsWith("image:") && HasAnyFlags(data.Flags, ERecordFlags::Embedded) ? 1u : 0u;
		});
		view.ForEachDiagnosticAt(path.View(), [&warnings] (EProblemSource /*Source*/, const SDiagnostic& Problem)
		{
			warnings += Problem.Severity == ESeverity::Warning ? 1u : 0u;
		});
	}
	std::printf(
		"[ corpus ] %zu .blend files, %.1f MB; initial scan %.2f s (every file of the folder); %u LabelsPending, %u without a "
		"record\n",
		blends.size(), static_cast<double>(bytes) / (1024.0 * 1024.0), scan, pending, analyzeFailed);
	std::printf(
		"[ corpus ] Analyze again one at a time (header + label index miss, with the registry's commit): %.1f ms per file\n",
		analyze * 1000.0 / static_cast<double>(blends.size()));
	std::printf(
		"[ corpus ] ResolveNow %s in %.1f s: Blender starts %llu, exports %llu, retries %llu, kills %llu, timeouts %llu "
		"(%.2f s per export, wall)\n",
		bResolved ? "resolved" : "did NOT resolve", resolve, static_cast<unsigned long long>(tool.Starts),
		static_cast<unsigned long long>(tool.Exports), static_cast<unsigned long long>(tool.Retries),
		static_cast<unsigned long long>(tool.Kills), static_cast<unsigned long long>(tool.Timeouts),
		tool.Exports != 0u ? resolve / static_cast<double>(tool.Exports) : 0.0);
	std::printf(
		"[ corpus ] labelled %u: %u sub-entries (%u meshes, %u materials, %u images of which %u embedded), %u warnings\n",
		labelled, subs, meshes, materials, images, embedded, warnings);
	for (const auto& [code, count] : failures)
	{
		std::printf("[ corpus ] not labelled: %u x %s\n", count, code.CStr());
	}
}
#endif
