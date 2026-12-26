// The importers' common contract (E3, design §7.2, §5.2): every available ImporterTable row has an Analyze
// implementation and no unavailable one does; a game importer's row (M6 decision 2) is implemented by its module's
// importer, so FindAssetImporter finds it and its files are analyzed, never recorded ImporterUnavailable; AnalyzeFile
// sets the import status (Analyzed, AnalyzeFailed with the record kept, ImporterUnavailable, NotAnalyzed without an
// importer; an importer's own ImporterUnavailable is kept only when it runs an external tool); AppendRecordUpsert writes the whole record - provisional id, importer, AnalyzeStamp, the rules' cook rule,
// chunk and labels - and replaces the file's Analyze problems per subject; and what the importers produce commits into
// the registry store, each record under its committed meta's GUID, with every edge and companion resolved.
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <system_error>
#include <vector>

#include "ImporterTestUtils.h"
#include "TestProcess.h"
#include "TestGame/TestGame.h"
#include "Assets/Registry/ToolRecordTestSupport.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryView.h"
#include "BuildConfig.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "Jobs/WorkerPool.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::importers;


namespace
{
// An importer this build does not implement, in no table (M9c: the stand-in for Texture.Psd, which piece X implements): what
// a row of a later milestone, or a rule's importer that no module registered, is to AnalyzeFile and FindAssetImporter.
constexpr FStringLiteral UnimplementedExtensions[] = { ".unimplemented" };
constexpr SImporterDesc UnimplementedImporter {
	"Test.Unimplemented",
	UnimplementedExtensions,
	SGuid { { 0x51, 0x3a, 0x0c, 0x7e, 0x2d, 0x94, 0x4f, 0x16, 0x8b, 0x60, 0xe1, 0x37, 0xa8, 0x5c, 0x09, 0xd2 } },
	EAssetTypeIndex::Texture,
	"frt.TextureSettings",
	false
};

SFileUpsert MakeFileRow (FStringView MountPath, EFileClass Class)
{
	SFileUpsert file;
	file.MountPath = FString(MountPath);
	file.Size = 1u;
	file.MTime = 1;
	file.Class = Class;
	return file;
}
}


TEST(AssetImporterTest, EveryAvailableImporterHasAnImplementation)
{
	const std::span<const SImporterDesc> table = GetImporters();
	const std::span<const IAssetImporter* const> importers = GetAssetImporters();
	uint32 available = 0u;
	for (const SImporterDesc& desc : table)
	{
		SCOPED_TRACE(desc.Name.GetData());
		const IAssetImporter* importer = FindAssetImporter(desc);
		EXPECT_EQ(importer != nullptr, desc.bAvailable);
		if (importer != nullptr)
		{
			EXPECT_EQ(&importer->GetInfo(), &desc);
			ASSERT_LT(available, importers.size());
			EXPECT_EQ(importers[available], importer);   // in the table's order
			++available;
		}
	}
	EXPECT_EQ(available, importers.size());
	EXPECT_EQ(FindAssetImporter("model.GLTF"), FindAssetImporter(*FindImporter("Model.Gltf")));
	EXPECT_NE(FindAssetImporter("Document"), nullptr);   // M5
	EXPECT_EQ(FindAssetImporter(UnimplementedImporter), nullptr);
	EXPECT_EQ(FindAssetImporter("NoSuchImporter"), nullptr);
}

#if FRT_MONOLITHIC

TEST(AssetImporterTest, AGameImportersFilesAreAnalyzedByItsModulesImporterAndNeverRecordedUnavailable)
{
	GTEST_SKIP()
		<< "Release is monolithic: Core-TestGame, Core-TestGameStale and the frozen templates' DLLs exist in Debug and "
			"Development only, so the tests that load them run there";
}

#else

TEST(AssetImporterTest, AGameImportersFilesAreAnalyzedByItsModulesImporterAndNeverRecordedUnavailable)
{
	// Core-TestGame's importer Test.Blob (ABI 9's registrar, .testblob, records of frt.Raw) is the implementation of its own
	// row: FindAssetImporter gives it by the row and by name, AnalyzeFile runs it, and the registry records its files
	// Analyzed. Before the fix the lookup searched Core's importers alone and every such file was ImporterUnavailable.
	const std::filesystem::path module =
		test_game::GetModuleFile(test_game::GetTestBinariesDir(), test_game::ModuleName);
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::is_regular_file(module, ec))
		<< FString::FromPath(module).CStr()
		<< " is missing: it is built with Core-Test (Premake/Projects/core-test.lua)";
	const CImporterTree tree("Ігровий імпортер");
	const std::vector<uint8> blob { 0x46u, 0x52u, 0x54u, 0x00u, 0xFFu, 0x10u };
	tree.WriteBinary("Дані/Зразок.testblob", blob);
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	const CCoreModuleReleaseListener core;
	CGameModule game(&pool);
	game.SetQuiet(true);
	ASSERT_TRUE(game.Load(test_game::ModuleName, test_game::GetTestBinariesDir())) << game.GetLoadError().CStr();

	const SImporterDesc* const row = FindImporter(test_game::BlobImporterName);
	ASSERT_NE(row, nullptr);
	const IAssetImporter* const importer = FindGameImporter(*row);
	ASSERT_NE(importer, nullptr);
	EXPECT_TRUE(game.GetImage().Contains(importer));
	EXPECT_EQ(FindAssetImporter(*row), importer) << "the module's importer implements its row";
	EXPECT_EQ(FindAssetImporter("test.BLOB"), importer) << "by name, under the portable fold";
	EXPECT_EQ(FindImporterImplementation(*row), importer);
	EXPECT_EQ(FindAssetImporter("Raw"), FindAssetImporter(*FindImporter("Raw")))
		<< "Core's rows still find Core's importers";

	const FString blobPath = CImporterTree::MountPath("Дані/Зразок.testblob");
	const SAnalyzeResult analyzed = tree.Analyze("Дані/Зразок.testblob");
	EXPECT_EQ(analyzed.Status, EImportStatus::Analyzed) << DescribeDiagnostics(analyzed).CStr();
	EXPECT_EQ(analyzed.Type, reflect::core_types::Get().Raw);
	EXPECT_TRUE(analyzed.Diagnostics.empty()) << DescribeDiagnostics(analyzed).CStr();

	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
		desc.Pool = &pool;
		CAssetRegistry registry(desc);
		registry.Start();
		ASSERT_TRUE(registry.WaitForInitialScan(60.0));
		ASSERT_TRUE(test::WaitUntil([&]
		{
			pool.PumpCompletions();
			registry.Pump();
			return registry.IsIdle();
		}, std::chrono::seconds(60)));
		const std::optional<SStoredFile> stored = FindStoredFile(registry.Live(), blobPath);
		ASSERT_TRUE(stored.has_value());
		EXPECT_EQ(stored->ImportStatus, EImportStatus::Analyzed) << "never ImporterUnavailable";
		EXPECT_EQ(stored->Importer, FStringView(test_game::BlobImporterName));
		EXPECT_EQ(stored->Type, reflect::core_types::Get().Raw);
		registry.ShutDown();
	}

	game.Unload();   // the release barrier forgets the module's importer with its row
	EXPECT_EQ(FindImporter(test_game::BlobImporterName), nullptr);
	EXPECT_EQ(FindAssetImporter(test_game::BlobImporterName), nullptr);
}

#endif

TEST(AssetImporterTest, AnalyzeFileSetsTheImportStatus)
{
	const CImporterTree tree("Status");
	tree.Write("Data/table.frt", "$type: frt.DataTable\n");
	tree.Write("Fonts/font.ttf", "glyphs");
	const CMountTable mounts = tree.Resolve();
	const SMount& project = *mounts.Find("Project");

	SAnalyzeResult result;
	result.Tags.push_back({ "Stale", STagValue::FromInt64(1) });
	EXPECT_FALSE(
		AnalyzeFile(*SAnalyzeInput::FromMount(project, "/Project/Data/table.frt"), MakeSettings(nullptr), result));
	EXPECT_EQ(result.Status, EImportStatus::NotAnalyzed);
	EXPECT_TRUE(result.Tags.empty());   // reset first

	// A rule may name an importer this build does not have: the record says so.
	EXPECT_FALSE(AnalyzeFile(
		*SAnalyzeInput::FromMount(project, "/Project/Data/table.frt"), MakeSettings(&UnimplementedImporter), result));
	EXPECT_EQ(result.Status, EImportStatus::ImporterUnavailable);
	EXPECT_EQ(result.Type, reflect::core_types::Get().Texture);   // the importer's main type
	ASSERT_EQ(result.Diagnostics.size(), 1u);
	EXPECT_EQ(result.Diagnostics[0].Severity, ESeverity::Info);

	// Raw records the file and nothing else; nothing is read.
	EXPECT_TRUE(AnalyzeFile(
		*SAnalyzeInput::FromMount(project, "/Project/Fonts/font.ttf"), MakeSettings(FindImporter("Raw")), result));
	EXPECT_EQ(result.Status, EImportStatus::Analyzed);
	EXPECT_EQ(result.Type, reflect::core_types::Get().Raw);
	EXPECT_TRUE(result.Tags.empty());
	EXPECT_TRUE(result.Diagnostics.empty());
	EXPECT_FALSE(result.ContentHash.has_value());

	// A rule that gives a file another importer: Analyze fails, the record keeps that importer's type.
	const SAnalyzeResult forced = AnalyzeAt(mounts, "/Project/Fonts/font.ttf", FindImporter("Texture"));
	EXPECT_EQ(forced.Status, EImportStatus::AnalyzeFailed);
	EXPECT_EQ(forced.Type, reflect::core_types::Get().Texture);

	EXPECT_FALSE(SAnalyzeInput::FromMount(project, "/Engine/x.png").has_value());
	EXPECT_FALSE(SAnalyzeInput::FromMount(project, "/Project").has_value());
	EXPECT_FALSE(SAnalyzeInput::FromMount(project, "/Project/../x.png").has_value());
}

#if FRT_WITH_DEV_TOOLS
// M9c decisions 36 and 37: AnalyzeFile keeps an ImporterUnavailable the importer set - the machine meaning, its external tool
// missing here - and returns true for it, with the importer's IMP010 completed (subject and file) and no error added, and
// AppendRecordUpsert stamps such a record with the tool term saying so (2: unavailable); once the tool is there, the same
// file is Analyzed and stamped with 1, so a scan analyzes it again exactly when the tool comes. The build meaning (a row
// with no implementation, AnalyzeFileSetsTheImportStatus) keeps its Info line, false, and no stamp. Seen failing with
// AnalyzeFile's status overwritten from Analyze's bool (Analyzed, the record built) and with the upsert stamping only
// Analyzed and AnalyzeFailed records (stamp 0, analyzed again at every scan).
TEST(AssetImporterTest, AnalyzeFileKeepsTheImportersImporterUnavailableAndTheUpsertStampsIt)
{
	test::tool_records::CScopedToolRecords records;
	ASSERT_TRUE(records.IsRegistered());
	const CImporterTree tree("ToolStatus");
	tree.Write("Кораблі/Човен.rtool", "label hull\n");
	const CMountTable mounts = tree.Resolve();
	const SMount& project = *mounts.Find("Project");
	const SImporterDesc* importer = FindImporter(test::tool_records::ImporterName);
	ASSERT_NE(importer, nullptr);
	const std::optional<SAnalyzeInput> input = SAnalyzeInput::FromMount(project, "/Project/Кораблі/Човен.rtool");
	ASSERT_TRUE(input.has_value());

	records.Tool.SetMissing();
	CExternalTools::Get().SetToolForTest(&records.Tool);
	SAnalyzeResult result;
	EXPECT_TRUE(AnalyzeFile(*input, MakeSettings(importer), result));
	EXPECT_EQ(result.Status, EImportStatus::ImporterUnavailable);
	ASSERT_EQ(result.Diagnostics.size(), 1u) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(result.Diagnostics[0].Code, Imp010);
	EXPECT_EQ(result.Diagnostics[0].Severity, ESeverity::Warning);
	EXPECT_EQ(result.Diagnostics[0].Subject, "/Project/Кораблі/Човен.rtool");
	EXPECT_EQ(result.Diagnostics[0].File, "Content/Кораблі/Човен.rtool");
	EXPECT_EQ(
		result.Diagnostics[0].Message,
		DescribeToolUnavailable(CExternalTools::Get().GetStatus(test::tool_records::ToolName)));
	SRegistryDelta unavailable;
	AppendRecordUpsert(result, MakeSettings(importer), "/Project/Кораблі/Човен.rtool", unavailable);
	ASSERT_EQ(unavailable.RecordUpserts.size(), 1u);
	EXPECT_EQ(unavailable.RecordUpserts[0].ImportStatus, EImportStatus::ImporterUnavailable);
	EXPECT_EQ(unavailable.RecordUpserts[0].AnalyzeStamp, MakeAnalyzeStamp(importer->AnalyzeVersion, 0u, 2u));
	EXPECT_EQ(MakeRecordAnalyzeStamp(*importer, 0u), MakeAnalyzeStamp(importer->AnalyzeVersion, 0u, 2u));

	records.Tool.SetFound();
	CExternalTools::Get().SetToolForTest(&records.Tool);
	EXPECT_TRUE(AnalyzeFile(*input, MakeSettings(importer), result));
	EXPECT_EQ(result.Status, EImportStatus::Analyzed);
	EXPECT_TRUE(result.Diagnostics.empty());
	EXPECT_TRUE(HasAnyFlags(result.Flags, ERecordFlags::LabelsPending)) << "no labels for it yet";
	SRegistryDelta available;
	AppendRecordUpsert(result, MakeSettings(importer), "/Project/Кораблі/Човен.rtool", available);
	EXPECT_EQ(available.RecordUpserts[0].AnalyzeStamp, MakeAnalyzeStamp(importer->AnalyzeVersion, 0u, 1u));
	EXPECT_NE(available.RecordUpserts[0].AnalyzeStamp, unavailable.RecordUpserts[0].AnalyzeStamp);

	// The build meaning is unchanged: no implementation, the Info line, false, no stamp.
	EXPECT_FALSE(AnalyzeFile(*input, MakeSettings(&UnimplementedImporter), result));
	EXPECT_EQ(result.Status, EImportStatus::ImporterUnavailable);
	ASSERT_EQ(result.Diagnostics.size(), 1u);
	EXPECT_EQ(result.Diagnostics[0].Severity, ESeverity::Info);
	SRegistryDelta unimplemented;
	AppendRecordUpsert(result, MakeSettings(&UnimplementedImporter), "/Project/Кораблі/Човен.rtool", unimplemented);
	EXPECT_EQ(unimplemented.RecordUpserts[0].AnalyzeStamp, 0u);
}
#endif


namespace
{
// A game importer that runs no external tool and sets ImporterUnavailable itself, then fails (a module's way of saying "cannot
// import here", or a delegation to Model.Blender's Analyze on a machine without Blender): not its status to set.
constexpr FStringLiteral ClaimsUnavailableExtensions[] = { ".claimsunavailable" };


class CClaimsUnavailableImporter final : public IAssetImporter
{
public:
	CClaimsUnavailableImporter ()
	{
		Desc.Name = "Test.ClaimsUnavailable";
		Desc.Extensions = ClaimsUnavailableExtensions;
		Desc.AnalyzeVersion = SGuid {
			{ 0x7c, 0x13, 0x5e, 0xa2, 0x48, 0x0f, 0x4d, 0x91, 0xb6, 0x2a, 0x83, 0xd4, 0x1e, 0x67, 0xc0, 0x59 }
		};
		Desc.MainType = EAssetTypeIndex::Raw;
		Desc.bAvailable = true;
	}

	[[nodiscard]] virtual const SImporterDesc& GetInfo () const noexcept override { return Desc; }

	virtual bool Analyze (
		const SAnalyzeInput& /*In*/,
		const SResolvedSettings& /*Settings*/,
		SAnalyzeResult& Out) const override
	{
		Out.Status = EImportStatus::ImporterUnavailable;
		return false;
	}

private:
	SImporterDesc Desc {};
};
}


// The cross-piece review's layering-2: AnalyzeFile keeps an ImporterUnavailable only from an importer that runs an external tool
// (decision 37's machine meaning); a game importer with no tool that sets it and fails is AnalyzeFailed with the usual error, as
// before M9c, never a record that the registry shows unavailable while GetRecordBuildPlan plans its builds. Seen failing at
// 290572ee (AnalyzeFile kept any importer's ImporterUnavailable): the status stayed ImporterUnavailable, AnalyzeFile returned
// true and no error was added.
TEST(AssetImporterTest, AnImporterWithoutAToolThatSetsImporterUnavailableIsAnalyzeFailed)
{
	CClaimsUnavailableImporter importer;
	reflect::SRegisterContext context;
	context.ModuleName = "Core-Test.ClaimsUnavailable";
	for (uint8& byte : context.CodeStamp.Bytes)
	{
		byte = 0x3Cu;
	}
	ASSERT_TRUE(RegisterGameImporter(importer, context));
	struct SUnregister
	{
		const IAssetImporter& Importer;
		~SUnregister () { (void)UnregisterGameImporter(Importer); }
	} unregister { importer };
	const CImporterTree tree("ClaimsUnavailable");
	tree.Write("Модулі/Файл.claimsunavailable", "bytes");
	const CMountTable mounts = tree.Resolve();
	const std::optional<SAnalyzeInput> input =
		SAnalyzeInput::FromMount(*mounts.Find("Project"), "/Project/Модулі/Файл.claimsunavailable");
	ASSERT_TRUE(input.has_value());
	ASSERT_EQ(FindAssetImporter(importer.GetInfo()), &importer);
	ASSERT_TRUE(GetExternalTool(importer.GetInfo()).IsEmpty()) << "the case's premise: no tool";

	SAnalyzeResult result;
	EXPECT_FALSE(AnalyzeFile(*input, MakeSettings(&importer.GetInfo()), result));
	EXPECT_EQ(result.Status, EImportStatus::AnalyzeFailed);
	ASSERT_EQ(result.Diagnostics.size(), 1u) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(result.Diagnostics[0].Severity, ESeverity::Error);
	EXPECT_TRUE(result.Diagnostics[0].Message.Contains("could not analyze the file"))
		<< result.Diagnostics[0].Message.CStr();
}

TEST(AssetImporterTest, FromMountNeverLeavesTheMountAndSpellsTheMountItsOwnWay)
{
	// FromMount goes through SMount::ToAbsolute, the one mount-path-to-disk conversion: a '\' segment ("..\" is a
	// parent on Windows), a drive-relative "C:x" (std::filesystem's operator/ would replace the whole path) and a
	// NUL are refused, as CMountTable::FromMountPath refuses them.
	const CImporterTree tree("FromMount");
	tree.Write("Тека/a.png", "x");
	const CMountTable mounts = tree.Resolve();
	const SMount& project = *mounts.Find("Project");
	for (const FStringView bad : {
		FStringView("/Project/..\\..\\Secrets.txt"), FStringView("/Project/a\\..\\..\\b.png"),
		FStringView("/Project/C:x"), FStringView("/Project/Тека/C:\\Windows\\win.ini"),
		FStringView("/Project/a\0b.png", 16u)
	})
	{
		EXPECT_FALSE(SAnalyzeInput::FromMount(project, bad).has_value()) << FString::FromUtf8Lossy(bad).CStr();
	}

	const std::optional<SAnalyzeInput> input = SAnalyzeInput::FromMount(project, "/Project/Тека/a.png");
	ASSERT_TRUE(input.has_value());
	EXPECT_EQ(input->Path, *mounts.FromMountPath("/Project/Тека/a.png"));
	EXPECT_EQ(input->SourceFile, "Content/Тека/a.png");

	// A mount name typed in another case is the mount (CMountTable::Find's rule); the input spells it the mount's way.
	const std::optional<SAnalyzeInput> folded = SAnalyzeInput::FromMount(project, "/project/Тека/a.png");
	ASSERT_TRUE(folded.has_value());
	EXPECT_EQ(folded->FileMountPath, "/Project/Тека/a.png");
	EXPECT_EQ(folded->Path, input->Path);
	EXPECT_EQ(project.GetSourceFile(""), "Content");
	EXPECT_FALSE(project.ToAbsolute("x/./y").has_value());
	EXPECT_EQ(project.ToAbsolute(""), std::optional(project.ContentDir));
}

TEST(AssetImporterTest, AppendRecordUpsertWritesTheWholeRecordAndItsProblems)
{
	const CImporterTree tree("Upsert");
	tree.Write(
		"Models/m.gltf",
		R"({"asset":{"version":"2.0"},"meshes":[{"name":"A#2","primitives":[]},{"name":"A","primitives":[]},{"name":"A","primitives":[]}],
		"images":[{"uri":"../../../../x.png"}]})");
	const SAnalyzeResult result = tree.Analyze("Models/m.gltf");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed);
	ASSERT_EQ(result.Diagnostics.size(), 2u) << DescribeDiagnostics(result).CStr();

	const SImporterDesc* gltf = FindImporter("Model.Gltf");
	SEffectiveFileSettings settings = MakeSettings(gltf);
	settings.CookRule = ECookRule::Always;
	settings.Chunk = 3u;
	settings.RuleLabels = { "Props", "Hero" };

	SRegistryDelta delta;
	AppendRecordUpsert(result, settings, "/Project/Models/m.gltf", delta);
	ASSERT_EQ(delta.RecordUpserts.size(), 1u);
	const SRecordUpsert& record = delta.RecordUpserts[0];
	EXPECT_EQ(record.FileMountPath, "/Project/Models/m.gltf");
	EXPECT_EQ(record.Guid, MakeProvisionalGuid("/Project/Models/m.gltf"));
	EXPECT_EQ(record.Type, reflect::core_types::Get().Model);
	EXPECT_EQ(record.Importer, "Model.Gltf");
	EXPECT_EQ(record.CookRule, ECookRule::Always);
	EXPECT_EQ(record.Chunk, 3u);
	EXPECT_EQ(record.RuleLabels, (std::vector<FString> { "Props", "Hero" }));
	EXPECT_EQ(record.ImportStatus, EImportStatus::Analyzed);
	EXPECT_EQ(record.AnalyzeStamp, MakeAnalyzeStamp(gltf->AnalyzeVersion, 0u));
	EXPECT_EQ(record.Tags.size(), result.Tags.size());
	EXPECT_EQ(record.SubEntries.size(), 5u);   // mesh:#flat and material:#default (M9a decisions 9, 10), two meshes, the image
	EXPECT_TRUE(record.PrimaryName.IsEmpty());

	// The file's Analyze problems are cleared, then set per subject: the file's warning, the sub-entry's error.
	ASSERT_EQ(delta.ProblemClears.size(), 1u);
	EXPECT_EQ(delta.ProblemClears[0].MountPath, "/Project/Models/m.gltf");
	EXPECT_EQ(delta.ProblemClears[0].Source, EProblemSource::Analyze);
	ASSERT_EQ(delta.Problems.size(), 2u);
	for (const SProblemsSet& set : delta.Problems)
	{
		EXPECT_EQ(set.Source, EProblemSource::Analyze);
		ASSERT_EQ(set.Diagnostics.size(), 1u);
		EXPECT_EQ(set.Diagnostics[0].Subject, set.Subject);
	}
	EXPECT_EQ(delta.Problems[0].Subject, "/Project/Models/m.gltf#mesh:A#2");
	EXPECT_EQ(delta.Problems[1].Subject, "/Project/Models/m.gltf");

	// The rvalue form moves; an unavailable importer's record has no stamp.
	SAnalyzeResult moved = result;
	SRegistryDelta second;
	AppendRecordUpsert(std::move(moved), settings, "/Project/Models/m.gltf", second);
	EXPECT_EQ(second.RecordUpserts[0].SubEntries.size(), 5u);
	EXPECT_EQ(second.Problems.size(), 2u);

	SAnalyzeResult unavailable;
	unavailable.Status = EImportStatus::ImporterUnavailable;
	SRegistryDelta third;
	AppendRecordUpsert(unavailable, MakeSettings(FindImporter("Document")), "/Project/Data/t.frt", third);
	EXPECT_EQ(third.RecordUpserts[0].AnalyzeStamp, 0u);
	EXPECT_EQ(third.RecordUpserts[0].Importer, "Document");
	EXPECT_TRUE(third.Problems.empty());
	EXPECT_EQ(third.ProblemClears.size(), 1u);   // an earlier Analyze's problems do not survive
}

// Problems are grouped per subject in their first diagnostic's order, diagnostics in theirs, for interleaved
// subjects and for a file with thousands of them (a glTF full of SubId collisions) alike.
TEST(AssetImporterTest, ProblemsAreGroupedPerSubjectInOrder)
{
	SAnalyzeResult result;
	result.Status = EImportStatus::Analyzed;
	const auto add = [&] (FStringView Subject, FStringView Message)
	{
		SDiagnostic& diagnostic = result.Diagnostics.emplace_back();
		diagnostic.Severity = ESeverity::Error;
		diagnostic.Subject = FString(Subject);
		diagnostic.Message = FString(Message);
	};
	add("/Project/m.gltf#mesh:B", "1");
	add("/Project/m.gltf", "2");
	add("/Project/m.gltf#mesh:B", "3");
	add("/Project/m.gltf#mesh:A", "4");
	add("/Project/m.gltf", "5");
	constexpr uint32 Many = 20000u;
	for (uint32 i = 0u; i < Many; ++i)
	{
		add(FString::Format("/Project/m.gltf#mesh:N{}", i % (Many / 2u)), "n");
	}

	SRegistryDelta delta;
	AppendRecordUpsert(result, MakeSettings(FindImporter("Model.Gltf")), "/Project/m.gltf", delta);
	ASSERT_EQ(delta.Problems.size(), 3u + Many / 2u);
	EXPECT_EQ(delta.Problems[0].Subject, "/Project/m.gltf#mesh:B");
	EXPECT_EQ(delta.Problems[1].Subject, "/Project/m.gltf");
	EXPECT_EQ(delta.Problems[2].Subject, "/Project/m.gltf#mesh:A");
	ASSERT_EQ(delta.Problems[0].Diagnostics.size(), 2u);
	EXPECT_EQ(delta.Problems[0].Diagnostics[1].Message, "3");
	ASSERT_EQ(delta.Problems[1].Diagnostics.size(), 2u);
	EXPECT_EQ(delta.Problems[1].Diagnostics[1].Message, "5");
	EXPECT_EQ(delta.Problems[3].Subject, "/Project/m.gltf#mesh:N0");
	EXPECT_EQ(delta.Problems[3].Diagnostics.size(), 2u);
	EXPECT_EQ(delta.Problems.back().Subject, FString::Format("/Project/m.gltf#mesh:N{}", Many / 2u - 1u));
}

TEST(AssetImporterTest, AnalyzedDemoFilesCommitWithResolvedEdges)
{
	const CMountTable mounts = ResolveDemoMounts();
	constexpr FStringLiteral Model = "/Project/Models/Duck/Duck.gltf";
	constexpr FStringLiteral Buffer = "/Project/Models/Duck/Duck0.bin";
	constexpr FStringLiteral Texture = "/Project/Models/Duck/DuckCM.png";
	constexpr FStringLiteral Material = "/Project/Models/Duck/Duck_mat0.frt";
	constexpr FStringLiteral InputMap = "/Project/Input/IAM_Editor.frt";
	constexpr FStringLiteral Action = "/Project/Input/IA_MoveUp.frt";

	SRegistryDelta delta;
	delta.Mounts.push_back(SMountUpsert { "Engine", false, EngineMountId });
	delta.Mounts.push_back(SMountUpsert { "Project", false, ProjectMountId });
	delta.FileUpserts.push_back(MakeFileRow(Buffer, EFileClass::Unclaimed));
	for (const FStringLiteral path : { Model, Texture, Material, InputMap, Action })
	{
		delta.FileUpserts.push_back(MakeFileRow(path, EFileClass::Asset));
		SAnalyzeResult result = AnalyzeAt(mounts, path);
		ASSERT_EQ(result.Status, EImportStatus::Analyzed) << path.GetData() << DescribeDiagnostics(result).CStr();
		// Each record under its committed meta's GUID, as the registry service commits it: since migrate material-refs (M7)
		// the material names its texture by that GUID, which a provisional id would leave unresolved.
		const std::optional<std::filesystem::path> file = mounts.FromMountPath(path);
		ASSERT_TRUE(file.has_value()) << path.GetData();
		const std::optional<std::vector<uint8>> metaBytes =
			platform::ReadFileBytes((FString::FromPath(*file) + ".meta").ToPath());
		ASSERT_TRUE(metaBytes.has_value()) << path.GetData();
		SMetaParseResult meta;
		ParseMeta(
			FStringView(reinterpret_cast<const char*>(metaBytes->data()), static_cast<uint32>(metaBytes->size())),
			meta);
		ASSERT_EQ(meta.State, EMetaParseState::Ok) << path.GetData();
		AppendRecordUpsert(
			std::move(result), MakeSettings(FindImporterForFile(GetMountPathLeaf(path))), path, delta, meta.Meta.Guid,
			&meta.Meta);
	}
	CRegistryStore store;
	store.Commit(std::move(delta));
	const CRegistryView& view = store.Live();

	// The buffer is the model's companion; the sub-entries are reachable by "path#label".
	SFileData buffer;
	ASSERT_TRUE(view.GetFile(*view.FindFileExact(Buffer), buffer));
	EXPECT_EQ(buffer.Class, EFileClass::Companion);
	EXPECT_TRUE(view.FindByPath("/Project/Models/Duck/Duck.gltf#mesh:LOD3spShape").has_value());
	EXPECT_TRUE(view.FindByPath("/Project/Models/Duck/Duck.gltf#image:#0").has_value());

	const auto countUnresolved = [&] (FStringView Path)
	{
		uint32 total = 0u;
		uint32 unresolved = 0u;
		view.ForEachDependency(*view.FindByPath(Path), EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			++total;
			unresolved += (Edge.Flags & EDepFlags::Unresolved) != EDepFlags {} ? 1u : 0u;
		});
		return std::pair(total, unresolved);
	};
	// The image edge resolves to the texture's record. The buffer is named only as the companion (a FILES row
	// without a record of its own), never by an edge, so the Demo's models are no broken references.
	bool bTextureResolved = false;
	bool bBufferEdge = false;
	view.ForEachDependency(*view.FindByPath(Model), EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
	{
		if (Edge.TargetPath == Texture)
		{
			bTextureResolved =
				(Edge.Flags & EDepFlags::Unresolved) == EDepFlags {} && Edge.FromSub == MakeSubId("image:#0");
		}
		bBufferEdge = bBufferEdge || Edge.TargetPath == Buffer;
	});
	EXPECT_TRUE(bTextureResolved);
	EXPECT_FALSE(bBufferEdge);
	// The image's edge and the three to what the model imports (M9a decision 21: its mesh:#flat, its material, the default),
	// which resolve to its own sub-entries.
	EXPECT_EQ(countUnresolved(Model), std::pair(4u, 0u));
	EXPECT_EQ(countUnresolved(Material), std::pair(2u, 0u));
	// The material's two edges: its `base:`, the model's imported material it overrides since M9a's model-materials
	// content (decision 39: declared by GUID with the label's sub-asset, a build input, resolved to the model's
	// sub-entry), and its albedo texture's `$asset` reference: declared by GUID, soft, with the path as its hint.
	bool bMaterialBase = false;
	bool bMaterialTexture = false;
	view.ForEachDependency(*view.FindByPath(Material), EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
	{
		bMaterialBase = bMaterialBase
			|| (Edge.bGuidTarget && Edge.TargetPath == Model && Edge.FieldPath == FStringView("base")
				&& Edge.TargetSub == MakeSubId("material:blinn3-fx")
				&& (Edge.Flags & (EDepFlags::Hard | EDepFlags::Build | EDepFlags::Path)) == EDepFlags::Build);
		bMaterialTexture = bMaterialTexture
			|| (Edge.bGuidTarget && Edge.TargetPath == Texture && Edge.FieldPath == FStringView("albedo.texture")
				&& (Edge.Flags & (EDepFlags::Hard | EDepFlags::Build | EDepFlags::Path)) == EDepFlags {});
	});
	EXPECT_TRUE(bMaterialBase);
	EXPECT_TRUE(bMaterialTexture);
	// Only IA_MoveUp's file is registered here: three of the map's four edges, one per action, wait for theirs.
	EXPECT_EQ(countUnresolved(InputMap), std::pair(4u, 3u));

	STagValue width;
	ASSERT_TRUE(view.GetTag(*view.FindByPath(Texture), "Width", width));
	EXPECT_EQ(width, STagValue::FromInt64(512));
	SAssetData map;
	ASSERT_TRUE(view.GetRecord(*view.FindByPath(InputMap), map));
	EXPECT_TRUE((map.Flags & ERecordFlags::Primary) != ERecordFlags::None);

	// No legacy path reference is left for REF007 to name (migrate material-refs converted it).
	uint32 notices = 0u;
	view.ForEachDiagnosticAt(Material, [&] (EProblemSource Source, const SDiagnostic& Diagnostic)
	{
		notices += Source == EProblemSource::Analyze && Diagnostic.Code == Ref007 ? 1u : 0u;
	});
	EXPECT_EQ(notices, 0u);
}

TEST(AssetImporterTest, RemovingAnExcludedSubAssetTypeKeepsTheResultConsistent)
{
	// The Types filter after Analyze (Types: { Exclude: [frt.Texture] }): the Duck's image sub-entry goes, its edge
	// to DuckCM.png moves to the record (the file still reads it), its diagnostics go, and the commit raises no
	// contract violation for an edge from an undeclared SubId.
	const CMountTable mounts = ResolveDemoMounts();
	constexpr FStringLiteral Model = "/Project/Models/Duck/Duck.gltf";
	constexpr FStringLiteral Texture = "/Project/Models/Duck/DuckCM.png";
	SAnalyzeResult result = AnalyzeAt(mounts, Model);
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	SDiagnostic onImage;
	onImage.Severity = ESeverity::Warning;
	onImage.Subject = FString(Model) + "#image:#0";
	onImage.Message = "about the image";
	result.Diagnostics.push_back(onImage);
	SDiagnostic onFile = onImage;
	onFile.Subject = FString(Model);
	result.Diagnostics.push_back(onFile);

	RemoveSubEntries(result, Model, [] (reflect::TypeId Type) { return Type != reflect::core_types::Get().Texture; });
	EXPECT_EQ(result.SubEntries.size(), 4u);   // mesh:#flat, material:#default (M9a decisions 9, 10), the mesh and the material
	for (const SSubEntryDecl& sub : result.SubEntries)
	{
		EXPECT_NE(sub.Type, reflect::core_types::Get().Texture);
	}
	ASSERT_EQ(result.Edges.size(), 4u)
		<< "the image's edge, then the three to what the model imports (M9a decision 21), none a texture";
	EXPECT_EQ(result.Edges[0].TargetPath, Texture);
	EXPECT_EQ(result.Edges[0].FromSub, 0u);
	ASSERT_EQ(result.Diagnostics.size(), 1u);
	EXPECT_EQ(result.Diagnostics[0].Subject, Model);

	SRegistryDelta delta;
	delta.Mounts.push_back(SMountUpsert { "Engine", false, EngineMountId });
	delta.Mounts.push_back(SMountUpsert { "Project", false, ProjectMountId });
	delta.FileUpserts.push_back(MakeFileRow(Model, EFileClass::Asset));
	delta.FileUpserts.push_back(MakeFileRow(Texture, EFileClass::Asset));
	AppendRecordUpsert(std::move(result), MakeSettings(FindImporter("Model.Gltf")), Model, delta);
	SAnalyzeResult texture = AnalyzeAt(mounts, Texture);
	AppendRecordUpsert(std::move(texture), MakeSettings(FindImporter("Texture")), Texture, delta);
	CRegistryStore store;
	store.Commit(std::move(delta));
	const CRegistryView& view = store.Live();
	bool bViolation = false;
	view.ForEachProblem([&] (FStringView, EProblemSource Source, const SDiagnostic&)
	{
		bViolation = bViolation || Source == EProblemSource::Registry;
	});
	EXPECT_FALSE(bViolation);
	uint32 resolved = 0u;
	view.ForEachDependency(*view.FindByPath(Model), EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
	{
		resolved +=
			Edge.TargetPath == Texture && (Edge.Flags & EDepFlags::Unresolved) == EDepFlags {} && Edge.FromSub == 0u
				? 1u
				: 0u;
	});
	EXPECT_EQ(resolved, 1u);
	EXPECT_FALSE(view.FindByPath(FString(Model) + "#image:#0").has_value());
}
