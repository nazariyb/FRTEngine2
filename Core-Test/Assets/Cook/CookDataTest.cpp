// Cook v0 over data (Assets/Cook/Cooker.h, Assets/Catalog/CookedRegistry.h; AssetManager-Design §5.10, §6.8, §11.1-§11.3;
// M6 decisions 30, 32, 34; piece I6b): the cook tests that need the DataAsset and DataTable builders (H6) and the
// cross-asset validators (V6), over a scratch project with non-ASCII paths and a DDC of its own (never the machine's).
// Dev builds only: the cooker drives the build service. Invariants:
// - V29: a cook made while a dev-only data-asset type is registered before the shipping ones (so every TypeId of theirs
//   differs from a process without it) has no asset of that type (its one document is EditorOnly by rule), only its name in
//   TYPES, as it has a cooked key; and a child process that registers only the shipping types mounts the cook, passes that
//   entry over and remaps every other one by name onto its own registries - each record's type and row type are the child's; a
//   child whose CookDataTest.Item has another layout refuses the mount with LOAD005 naming the type and its SchemaHash;
// - COOK001's chain: a cooked data asset's reference to a Cook: Never asset or to a row of a Never table is COOK001 on the
//   referrer and its field, the message naming the referrer's first instigator (AllIncluded, or "Always (<rule>)" for a
//   Cook: Always referrer), the field, the target and the target's rule; --keep-going lists each one, without it the cook
//   stops at the first; a failed cook moves nothing into place, and once the references go the same assets cook;
// - a reference under a meta::NoCook field (hard, so a followed edge would be a preload dependency) to a Never asset is no
//   COOK001: the dev registry keeps the edge flagged EditorOnly, the cook neither follows nor packages it, and the cooked
//   referrer has no hard dependency on it; the same reference in a plain field is COOK001;
// - a cooked data asset with a DATA001 error and two Test.Named documents sharing a DisplayName (Core-TestGame's validator,
//   DATA010) fail the cook, nothing moved out of <Target>.tmp (the last good cook stays as it was); without --keep-going the
//   first failure ends it, with it both are listed; once both are fixed the same records cook. Through AssetTool's cook
//   verb with Core-TestGame as the project's module, `cook --keep-going` exits 1, moves nothing and lists both (DATA009
//   there: Core-TestGame has no Required field), and that asset's failed build besides (BUILD001 from M7);
// - every validator error fails the cook, whichever record carries it: a cooked record, a record the cook leaves out (a
//   result about several records is reported on one of them: a name two cooked Test.Named documents share with a Never
//   one is reported on the Never one) or none (an id the registry does not hold, an empty subject); its severity is the
//   one `validate` shows: a Validation: list of its folder's rule files applies, the deepest first (the project's root's
//   for an empty subject);
// - a pinned and a renamed row (a `$id` pin keeping the old key's id) of a cooked table resolve in the mounted cook by key
//   and by "path#key" as dev's FindRow and FindByPath resolve them; the old key leads to the renamed row (its derived id is
//   the pin) and a key no row ever had to nothing; a data asset whose hard row reference still says the old key depends on the
//   table;
// - the rows of a table that another was consolidated into resolve by their ids under that one's GUID, as in dev, where an entry of
//   the id ledger that names such an id itself wins, while the row it leads to is there; an entry for a row that is gone leads nowhere;
// - a live redirect wins over the ledger's entry for its id, and of the ledger's own the last that finds a record, as in dev, so no
//   history stops a cook; two metas that list one id for two cooked assets, or a cooked asset's id, are a COOK002, and an id that dev
//   gives to an asset which does not ship leads nowhere in the package, never to another one;
// - bundle members of a primary asset that name no asset are a COOK001 for each path or GUID they name, on the first field that does,
//   and with --keep-going the cook says of each bundle which of them it leaves out;
// - a table with no rows keeps its row type in the mounted cook: its catalog entry names it, and what its slot serves while the
//   table loads, once it is loaded and when its chunk is gone is a table of that type with no rows, which TDataTable<TRow> takes.
// Core-TestGame and AssetTool exist in Debug and Development only: the tests that need them skip in Release, saying why.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <initializer_list>
#include <unordered_map>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Meta/MigrationsTestUtils.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Vcs/GitTestUtils.h"
#include "Log/LogCapture.h"
#include "Reflect/ScopedTestTypes.h"
#include "TestGame/TestGame.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/CatalogView.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Cook/CookReport.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Io/LooseChunkSource.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaTypes.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Targets.h"
#include "Assets/Types/DataAssetType.h"
#include "Assets/Types/DataTable.h"
#include "Assets/Types/DataTableType.h"
#include "Assets/Validation/DataValidator.h"
#include "BuildConfig.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "EnginePaths.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/IoBackend.h"
#include "Platform/ModuleImage.h"
#include "Platform/Platform.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeJson.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


namespace cookdatatest
{
// A type only dev tools register (an editor tool's settings), with a cooked key: registered before the others in the cooking
// process.
struct SDevOnly
{
	int32 Value = 1;
};


struct SRow
{
	int32 Damage = 5;
};


// The shipping data asset: a Required name (DATA001), a soft, a hard, a hard row and a NoCook hard reference.
struct SItem
{
	FString DisplayName;
	int32 Count = 2;
	assets::TSoftAssetRef<SItem> Upgrade;
	assets::TAssetRef<SItem> Part;
	assets::TRowRef<SRow> Ammo;
	assets::TAssetRef<SItem> Preview;
};


// CookDataTest.Item as a later build has it: one field more (another cook SchemaHash). Only V29's "changed" child
// registers it; its references name itself, so registering it never pulls SItem in.
struct SItemChanged
{
	FString DisplayName;
	int32 Count = 2;
	assets::TSoftAssetRef<SItemChanged> Upgrade;
	assets::TAssetRef<SItemChanged> Part;
	assets::TRowRef<SRow> Ammo;
	assets::TAssetRef<SItemChanged> Preview;
	int32 Weight = 0;
};


// A primary asset with the members of two bundles.
struct SPack
{
	assets::TSoftAssetRef<SItem> First;
	assets::TSoftAssetRef<SItem> Second;
	assets::TSoftAssetRef<SItem> Again;
	assets::TSoftAssetRef<SItem> Other;
};
}


FRT_DECLARE_TYPE(cookdatatest::SDevOnly, "CookDataTest.DevOnly");
FRT_DECLARE_TYPE(cookdatatest::SRow, "CookDataTest.Row");
FRT_DECLARE_TYPE(cookdatatest::SItem, "CookDataTest.Item");
FRT_DECLARE_TYPE(cookdatatest::SItemChanged, "CookDataTest.Item");
FRT_DECLARE_TYPE(cookdatatest::SPack, "CookDataTest.Pack");

FRT_REFLECT_STRUCT(cookdatatest::SDevOnly, meta::DataAsset)
	FRT_FIELD(Value, meta::CookTag)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(cookdatatest::SRow, meta::TableRow)
	FRT_FIELD(Damage)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(cookdatatest::SItem, meta::DataAsset)
	FRT_FIELD(DisplayName, meta::Required)
	FRT_FIELD(Count)
	FRT_FIELD(Upgrade)
	FRT_FIELD(Part)
	FRT_FIELD(Ammo)
	FRT_FIELD(Preview, meta::NoCook)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(cookdatatest::SItemChanged, meta::DataAsset)
	FRT_FIELD(DisplayName, meta::Required)
	FRT_FIELD(Count)
	FRT_FIELD(Upgrade)
	FRT_FIELD(Part)
	FRT_FIELD(Ammo)
	FRT_FIELD(Preview, meta::NoCook)
	FRT_FIELD(Weight)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(cookdatatest::SPack, meta::Primary("CookDataPack"))
	FRT_FIELD(First, meta::Bundle("Extras"))
	FRT_FIELD(Second, meta::Bundle("Extras"))
	FRT_FIELD(Again, meta::Bundle("Extras"))
	FRT_FIELD(Other, meta::Bundle("Others"))
FRT_REFLECT_END()


namespace
{
using namespace cookdatatest;

constexpr FStringLiteral ItemTypeName = "CookDataTest.Item";
constexpr FStringLiteral RowTypeName = "CookDataTest.Row";
constexpr FStringLiteral DevOnlyTypeName = "CookDataTest.DevOnly";

// The project's rule file: two Never assets, an Always one and an EditorOnly folder. The lines and rule numbers are what
// the cook's provenance names (COOK001's message, the report's instigators).
constexpr FStringLiteral ProjectRules =
	"FormatVersion: 1\n"
	"Scan:\n"
	"  Raw: [ \"/Project/Bin/*.bin\" ]\n"
	"Rules:\n"
	"  - { Match: \"/Project/Data/Ніколи.frt\", Cook: Never }\n"
	"  - { Match: \"/Project/Data/Набої ніколи.frt\", Cook: Never }\n"
	"  - { Match: \"/Project/Data/Завжди.frt\", Cook: Always }\n"
	"  - { Match: \"/Project/Editor/**\", Cook: EditorOnly }\n";
constexpr FStringLiteral NeverRule = "Cook: Never (Config/Assets.yml:5 (rule 1))";
constexpr FStringLiteral NeverAmmoRule = "Cook: Never (Config/Assets.yml:6 (rule 2))";
constexpr FStringLiteral AlwaysInstigator = "Always (Config/Assets.yml:7 (rule 3))";

constexpr FStringLiteral NeverPath = "/Project/Data/Ніколи.frt";
constexpr FStringLiteral NeverAmmoPath = "/Project/Data/Набої ніколи.frt";
constexpr FStringLiteral AlwaysPath = "/Project/Data/Завжди.frt";
constexpr FStringLiteral RiflePath = "/Project/Data/Гвинтівка.frt";
constexpr FStringLiteral SwordPath = "/Project/Data/Меч.frt";
constexpr FStringLiteral AmmoPath = "/Project/Data/Набої.frt";

constexpr FStringLiteral NeverGuid = "d6b10001a1b24c3d8e4f5a6b7c8d9e01";
constexpr FStringLiteral NeverAmmoGuid = "d6b10002a1b24c3d8e4f5a6b7c8d9e02";
constexpr FStringLiteral AlwaysGuid = "d6b10003a1b24c3d8e4f5a6b7c8d9e03";
constexpr FStringLiteral RifleGuid = "d6b10004a1b24c3d8e4f5a6b7c8d9e04";
constexpr FStringLiteral SwordGuid = "d6b10005a1b24c3d8e4f5a6b7c8d9e05";
constexpr FStringLiteral AmmoGuid = "d6b10006a1b24c3d8e4f5a6b7c8d9e06";
constexpr FStringLiteral ToolGuid = "d6b10007a1b24c3d8e4f5a6b7c8d9e07";
constexpr FStringLiteral FontGuid = "d6b10008a1b24c3d8e4f5a6b7c8d9e08";
constexpr FStringLiteral SketchGuid = "d6b10009a1b24c3d8e4f5a6b7c8d9e09";
constexpr FStringLiteral PlainGuid = "d6b1000aa1b24c3d8e4f5a6b7c8d9e0a";
constexpr FStringLiteral NamelessGuid = "d6b1000ba1b24c3d8e4f5a6b7c8d9e0b";
constexpr FStringLiteral AlphaGuid = "d6b1000ca1b24c3d8e4f5a6b7c8d9e0c";
constexpr FStringLiteral BetaGuid = "d6b1000da1b24c3d8e4f5a6b7c8d9e0d";
constexpr FStringLiteral GammaGuid = "d6b1000ea1b24c3d8e4f5a6b7c8d9e0e";
constexpr FStringLiteral RetiredGuid = "d6b1000fa1b24c3d8e4f5a6b7c8d9e0f";

// What a failed cook must leave alone: a last good cook, here one file.
constexpr FStringLiteral LastGoodFile = "Остання добра.txt";

[[nodiscard]] SAssetId64 IdOfGuid (FStringView Guid, uint64 SubId = 0u)
{
	return MakeAssetId64(SAssetId { SGuid::Parse(Guid).value_or(SGuid {}), SubId });
}

// Every file below Root as '/'-separated relative paths, sorted by bytes.
std::vector<FString> ListFiles (const std::filesystem::path& Root)
{
	std::vector<FString> files;
	std::error_code ec;
	for (std::filesystem::recursive_directory_iterator it(Root, ec), end; !ec && it != end; it.increment(ec))
	{
		if (it->is_regular_file(ec))
		{
			files.push_back(
				FString(platform::GetRelativePath(it->path(), Root).value_or(FString())).Replace("\\", "/"));
		}
	}
	std::sort(
		files.begin(), files.end(),
		[] (const FString& A, const FString& B) { return binary::CompareBytes(A.View(), B.View()) < 0; });
	return files;
}

std::filesystem::path WithSuffix (const std::filesystem::path& Path, FStringView Suffix)
{
	std::filesystem::path out = Path;
	out += Suffix.ToPath();
	return out;
}

// Output holds the last good cook as WriteLastGood left it, and neither <Target>.tmp nor <Target>.old exists.
::testing::AssertionResult HoldsOnlyTheLastGoodCook (const std::filesystem::path& Output)
{
	std::error_code ec;
	for (const FStringView suffix : { FStringView(".tmp"), FStringView(".old") })
	{
		if (std::filesystem::exists(WithSuffix(Output, suffix), ec))
		{
			return ::testing::AssertionFailure() << FString(suffix).CStr() << " is left behind";
		}
	}
	const std::vector<FString> files = ListFiles(Output);
	if (files.size() != 1u || files[0] != LastGoodFile)
	{
		return ::testing::AssertionFailure() << "the output holds " << files.size() << " file(s), the first "
			<< (files.empty() ? "none" : files[0].CStr());
	}
	return ::testing::AssertionSuccess();
}

void WriteLastGood (const std::filesystem::path& Output)
{
	std::error_code ec;
	std::filesystem::create_directories(Output, ec);
	ASSERT_TRUE(platform::WriteFileText(Output / LastGoodFile.View().ToPath(), "the last good cook"));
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

const SDiagnostic* FindProblem (
	std::span<const SDiagnostic> Problems,
	uint32 Code,
	FStringView Subject,
	FStringView FieldPath)
{
	const auto it = std::find_if(Problems.begin(), Problems.end(), [&] (const SDiagnostic& Problem)
	{
		return Problem.Code == Code && Problem.Subject == Subject && Problem.FieldPath == FieldPath;
	});
	return it != Problems.end() ? &*it : nullptr;
}

uint32 CountCode (std::span<const SDiagnostic> Problems, uint32 Code)
{
	return static_cast<uint32>(std::count_if(
		Problems.begin(), Problems.end(), [Code] (const SDiagnostic& Problem) { return Problem.Code == Code; }));
}

// A validator over CookDataTest.Item that reports an error on each id of GReportOn, whatever the records hold: the
// cook's validator filter under test. Registered under an image of its own, released at the end of its scope.
std::vector<SAssetId64> GReportOn;
constexpr FStringLiteral ReportingValidatorName = "CookDataTest.Reports";


class CReportingValidator final : public IDataValidator
{
public:
	virtual SDataValidatorInfo GetInfo () const noexcept override
	{
		return SDataValidatorInfo { ReportingValidatorName, ItemTypeName };
	}

	virtual void Validate (const SDataValidatorLookup& /*Lookup*/, SDataValidateContext& Context) const override
	{
		for (const SAssetId64 id : GReportOn)
		{
			Context.Error(id, "the test reports it");
		}
	}
};


class CScopedReportingValidator
{
public:
	CScopedReportingValidator () { bRegistered = RegisterDataValidator(Validator, &Image); }

	~CScopedReportingValidator ()
	{
		ReleaseDataValidators(Image);
		GReportOn.clear();
	}

	CScopedReportingValidator (const CScopedReportingValidator&) = delete;
	CScopedReportingValidator& operator= (const CScopedReportingValidator&) = delete;

	bool bRegistered = false;

private:
	uint8 ImageBytes[16] = {};
	platform::SModuleImage Image { ImageBytes, ImageBytes + sizeof(ImageBytes) };
	CReportingValidator Validator;
};


// ---------------- The fixture ----------------


class CookDataTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
#if !FRT_WITH_DEV_TOOLS
		GTEST_SKIP() << "the cooker is a dev tool: Release hosts mount a cook, they never make one";
#else
		// The tree is named after the test's line, not its name: the cook's chunk files lie 83 characters below the tree
		// (<project>/Local/Cooked/<Target>.tmp/Content/Chunks/<aa>/<id>.chunk), and a sentence name of over 100 characters
		// put them past MAX_PATH, and their folders past CreateDirectoryW's 248, where TEMP is 15 characters longer than
		// on the machine that wrote this.
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Кук даних 数据 {}", test->line()).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules(ProjectRules);
		FString error;
		ASSERT_TRUE(Ddc.Open(Tree->Tree.Root / FStringView("Кеш DDC 缓存").ToPath(), &error)) << error.CStr();
		Pool = std::make_unique<jobs::CWorkerPool>(jobs::SWorkerPoolDesc { .ThreadCount = 4u });
		// The dev-only type first, in every test of this file: whichever registers these names first in the process, the
		// shipping types' TypeIds come after it (later registrations rebind the same ids), so they differ from those of a
		// process that registers the shipping types alone (V29's child).
		Types = std::make_unique<test::CScopedTestTypes>(
			std::initializer_list<const reflect::STypeDesc*> {
				test::TypeDescOf<SDevOnly>(), test::TypeDescOf<SItem>(), test::TypeDescOf<SRow>()
			},
			"Core-Test.CookData");
		ASSERT_TRUE(Types->IsRegistered());
#endif
	}

	virtual void TearDown () override
	{
		StopRegistry();
#if !FRT_MONOLITHIC
		if (Game)
		{
			Game->Unload();
			Game.reset();
		}
		CoreListener.reset();
		GameVariant.reset();
#endif
		Types.reset();
		Pool.reset();
		Ddc.Close();
		Tree.reset();
	}

	[[nodiscard]] std::filesystem::path ProjectDir () const { return Tree->Tree.ProjectDir(); }
	// Where the cook for this build's own target goes (Win64-D3D12, or Win64-Headless under a *-Headless Core-Test), so the
	// mounts below (this executable's and V29's child's) take it.
	[[nodiscard]] std::filesystem::path Output () const { return GetCookedDir(ProjectDir(), GetCurrentTarget()); }

	// Relative's text and its meta with that GUID (a cooked file needs one).
	void WriteDocument (FStringView Relative, FStringView Guid, FStringView Text, SAssetMeta Meta = {}) const
	{
		Tree->WriteProjectContent(Relative, Text);
		SAssetMeta meta = std::move(Meta);
		meta.Guid = SGuid::Parse(Guid).value_or(SGuid {});
		ASSERT_TRUE(meta.Guid.IsValid()) << FString(Guid).CStr();
		FString metaText;
		ASSERT_TRUE(EmitMeta(meta, metaText));
		Tree->WriteProjectContent(FString::Format("{}.meta", Relative).View(), metaText.View());
	}

#if !FRT_MONOLITHIC
	// Core-TestGame loaded as the engine loads a game (its types, Test.Named among them, and its validator), before the
	// registry starts; unloaded in TearDown after the registry stops.
	::testing::AssertionResult LoadTestGame ()
	{
		const std::filesystem::path file =
			test_game::GetModuleFile(test_game::GetTestBinariesDir(), test_game::ModuleName);
		std::error_code ec;
		if (!std::filesystem::is_regular_file(file, ec))
		{
			return ::testing::AssertionFailure()
				<< FString::FromPath(file).CStr() << " is not built: build Core-TestGame (it builds with Core-Test)";
		}
		GameVariant.emplace("FRT_TEST_GAME_VARIANT", "base");
		CoreListener = std::make_unique<CCoreModuleReleaseListener>();
		Game = std::make_unique<CGameModule>(Pool.get());
		Game->SetQuiet(true);
		if (!Game->Load(test_game::ModuleName, test_game::GetTestBinariesDir()))
		{
			return ::testing::AssertionFailure() << Game->GetLoadError().CStr();
		}
		return ::testing::AssertionSuccess();
	}
#endif

	CAssetRegistry& StartRegistry ()
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		desc.Pool = Pool.get();
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		EXPECT_TRUE(Registry->WaitForInitialScan(60.0));
		EXPECT_TRUE(test::WaitUntil([this]
		{
			Pool->PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60)));
		return *Registry;
	}

	// The registry sees the changed files now (no watcher wait).
	void Rescan (std::initializer_list<FStringView> MountPaths)
	{
		std::vector<FString> paths;
		for (const FStringView path : MountPaths)
		{
			paths.emplace_back(path);
		}
		ASSERT_TRUE(Registry->ScanPathsSynchronous(paths, 60.0));
		ASSERT_TRUE(test::WaitUntil([this]
		{
			Pool->PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60)));
	}

	void StopRegistry ()
	{
		Service.reset();
		Chunks.reset();
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
	}

	CBuildService& MakeService ()
	{
		Chunks = std::make_unique<CDdcChunkSource>(Ddc.GetRoot());
		SBuildServiceDesc desc;
		desc.Ddc = &Ddc;
		desc.Registry = Registry.get();
		desc.Pool = Pool.get();
		desc.ChunkSource = Chunks.get();
		desc.Heap = &Heap;
		desc.StateRoot = ProjectDir();
		desc.bWriter = true;
		desc.Target = GetCurrentTarget();
		FString error;
		Service = CreateBuildService(desc, &error);
		EXPECT_NE(Service, nullptr) << error.CStr();
		return *Service;
	}

	// The id a ledger's line has for an asset, or for a row of a table by the key it had.
	[[nodiscard]] static SAssetId LedgerId (FStringView Guid, FStringView RowKey = {})
	{
		return SAssetId { SGuid::Parse(Guid).value_or(SGuid {}), RowKey.IsEmpty() ? 0u : MakeRowId(RowKey) };
	}

	// The project's id ledger with a line for each (retired id, canonical id); its rules turn it on.
	void WriteLedger (std::initializer_list<std::pair<SAssetId, SAssetId>> Lines) const
	{
		std::vector<SIdLedgerEntry> entries;
		for (const auto& [retired, canonical] : Lines)
		{
			SIdLedgerEntry& entry = entries.emplace_back();
			entry.Retired = retired;
			entry.Canonical = canonical;
			entry.Kind = retired.SubId == 0u ? EIdLedgerKind::Consolidation : EIdLedgerKind::Alias;
		}
		SortIdLedger(entries);
		FString text;
		ASSERT_TRUE(EmitIdLedger(entries, text));
		test::rules::WriteFile(GetIdLedgerPath(ProjectDir()), text);
	}

	SCookResult Cook (bool bKeepGoing = false)
	{
		SCookDesc desc;
		desc.Registry = Registry.get();
		desc.Service = Service.get();
		desc.OutputDir = Output();
		desc.Options.bKeepGoing = bKeepGoing;
		return RunCook(desc);
	}

	[[nodiscard]] std::optional<SRecordId> RecordOf (FStringView MountPath) const
	{
		const std::optional<SRecordId> record = Registry->Live().FindByPath(MountPath);
		EXPECT_TRUE(record.has_value()) << FString(MountPath).CStr() << " has no record";
		return record;
	}

	[[nodiscard]] SAssetId64 IdOf (FStringView MountPath) const
	{
		SAssetData data;
		const std::optional<SRecordId> record = RecordOf(MountPath);
		return record && Registry->Live().GetRecord(*record, data) ? data.Id64 : SAssetId64 {};
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	CDerivedDataCache Ddc;
	CAssetHeap Heap;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<test::CScopedTestTypes> Types;
#if !FRT_MONOLITHIC
	std::optional<test::CScopedEnvironment> GameVariant;
	std::unique_ptr<CCoreModuleReleaseListener> CoreListener;
	std::unique_ptr<CGameModule> Game;
#endif
	std::unique_ptr<CAssetRegistry> Registry;
	std::unique_ptr<CDdcChunkSource> Chunks;
	std::unique_ptr<CBuildService> Service;
};


// ---------------- V29's child ----------------

/**
 * "Core-Test --frt-test-child=cook-data-mount <Content dir> <same|changed>": registers the shipping types alone (no
 * CookDataTest.DevOnly; "changed": CookDataTest.Item with one field more), mounts the cook for this build's target and
 * prints, one per line:
 *   "reflected <name> mapped=<the TypeId the mount gave the entry> own=<this process's TypeId for the name>"
 *   "asset <name> mapped=<the asset type index the mount gave> own=<this process's index for the name>"
 *   "record <id, 16 hex digits> type=<Find's Type> row=<Find's RowType>"
 * Exit 0 when it mounted; 3 when it was refused (the diagnostic printed); 2 for bad arguments, 4 when the types did not
 * register.
 */
int RunCookDataMount (std::span<const FString> Arguments)
{
	if (Arguments.size() != 2u || (Arguments[1] != "same" && Arguments[1] != "changed"))
	{
		return 2;
	}
	std::optional<test::CScopedTestTypes> types;
	if (Arguments[1] == "changed")
	{
		types.emplace(std::initializer_list<const reflect::STypeDesc*> {
			test::TypeDescOf<SItemChanged>(), test::TypeDescOf<SRow>()
		});
	}
	else
	{
		types.emplace(
			std::initializer_list<const reflect::STypeDesc*> { test::TypeDescOf<SItem>(), test::TypeDescOf<SRow>() });
	}
	if (!types->IsRegistered())
	{
		return 4;
	}
	CCookedRegistry registry;
	SDiagnostic error;
	if (!registry.Mount(Arguments[0].ToPath(), GetCurrentTarget(), &error))
	{
		std::printf("%s %s\n", FormatDiagnosticCode(error.Code).CStr(), error.Message.CStr());
		return 3;
	}
	for (const SCookedType& type : registry.GetTypes())
	{
		if (type.Kind == ECookedTypeKind::Reflected)
		{
			std::printf(
				"reflected %s mapped=%u own=%u\n", FString(type.Name).CStr(), static_cast<unsigned>(type.Type),
				static_cast<unsigned>(reflect::CTypeRegistry::Get().Find(type.Name).Type));
		}
		else
		{
			const std::optional<EAssetTypeIndex> own = CAssetTypeRegistry::Get().FindExact(type.Name);
			std::printf(
				"asset %s mapped=%u own=%u\n", FString(type.Name).CStr(), static_cast<unsigned>(type.AssetType),
				static_cast<unsigned>(own.value_or(EAssetTypeIndex::Invalid)));
		}
	}
	for (const uint64 id : registry.GetIds())
	{
		const std::optional<SCatalogEntry> entry = registry.Find(SAssetId64 { id });
		std::printf(
			"record %016llx type=%u row=%u\n", static_cast<unsigned long long>(id),
			static_cast<unsigned>(entry ? entry->Type : reflect::InvalidTypeId),
			static_cast<unsigned>(entry ? entry->RowType : reflect::InvalidTypeId));
	}
	return 0;
}

const bool GCookDataMountChildRegistered = test::RegisterChildMode("cook-data-mount", &RunCookDataMount);


// One line of the child's output: its kind and name (or id), and its numbers by key.
struct SChildLine
{
	FString Kind;
	FString Name;
	std::unordered_map<FString, uint32> Values;
};


std::vector<SChildLine> ParseChildLines (FStringView Output)
{
	std::vector<SChildLine> lines;
	for (const FStringView line : Output.Lines())
	{
		const FStringView text = line.TrimStartAndEnd();
		if (text.IsEmpty())
		{
			continue;
		}
		SChildLine& parsed = lines.emplace_back();
		uint32 index = 0u;
		for (const FStringView token : text.Split(' '))
		{
			if (index == 0u)
			{
				parsed.Kind = FString(token);
			}
			else if (index == 1u)
			{
				parsed.Name = FString(token);
			}
			else if (const uint32 equals = token.Find('='); equals != FStringView::NotFound)
			{
				parsed.Values[FString(token.Left(equals))] = token.RightChop(equals + 1u).ToUInt32().value_or(~0u);
			}
			++index;
		}
	}
	return lines;
}
}


TEST_F(
	CookDataTest,
	ACookWithADevOnlyTypeRegisteredFirstMountsInAChildWithoutItThatRemapsEveryTypeByNameAndRefusesAChangedSchemaHash)
{
	ASSERT_TRUE(GCookDataMountChildRegistered);
	// A data asset with a hard row reference, its table, a Raw file, and the dev-only type's one document (EditorOnly by
	// rule, so nothing of that type is cooked).
	WriteDocument(
		"Data/Меч.frt", SwordGuid,
		FString::Format("$type: CookDataTest.Item\nDisplayName: Меч\nAmmo: {{ $asset: {}, row: Heavy }}\n", AmmoGuid)
			.View());
	WriteDocument(
		"Data/Набої.frt", AmmoGuid,
		"$type: frt.DataTable\n$rowType: CookDataTest.Row\nRows:\n  Heavy: { Damage: 40 }\n  Light: { Damage: 10 }\n");
	WriteDocument("Bin/Шрифт.bin", FontGuid, "glyphs glyphs glyphs");
	WriteDocument("Editor/Інструмент.frt", ToolGuid, "$type: CookDataTest.DevOnly\nValue: 3\n");
	StartRegistry();
	MakeService();
	const SCookResult result = Cook();
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	ASSERT_EQ(result.Report.Assets.size(), 3u);
	ASSERT_EQ(result.Report.Excluded.size(), 1u);
	EXPECT_EQ(result.Report.Excluded[0].Path, "/Project/Editor/Інструмент.frt");
	EXPECT_TRUE(result.Report.Excluded[0].Reason.Contains("Cook: EditorOnly"))
		<< result.Report.Excluded[0].Reason.CStr();

	// This process mounts its own cook; TYPES names the shipping types, and the dev-only one without an asset.
	const std::filesystem::path content = Output() / "Content";
	CCookedRegistry cooked;
	SDiagnostic mountError;
	ASSERT_TRUE(cooked.Mount(content, GetCurrentTarget(), &mountError)) << mountError.Message.CStr();
	std::unordered_map<FString, reflect::TypeId> parentTypes;
	for (const SCookedType& type : cooked.GetTypes())
	{
		if (type.Kind == ECookedTypeKind::Reflected)
		{
			parentTypes[FString(type.Name)] = type.Type;
		}
	}
	ASSERT_TRUE(parentTypes.contains(FString(DevOnlyTypeName))) << "it has a cooked key";
	for (uint32 record = 0u; record < cooked.GetRecordCount(); ++record)
	{
		EXPECT_TRUE(cooked.GetType(record) == nullptr || cooked.GetType(record)->Name != DevOnlyTypeName)
			<< "an EditorOnly document is not cooked";
	}
	ASSERT_TRUE(parentTypes.contains(FString(ItemTypeName)));
	ASSERT_TRUE(parentTypes.contains(FString(RowTypeName)));
	EXPECT_EQ(parentTypes[FString(ItemTypeName)], test::CScopedTestTypes::Find<SItem>());
	EXPECT_LT(test::CScopedTestTypes::Find<SDevOnly>(), test::CScopedTestTypes::Find<SItem>())
		<< "the dev-only type was registered first";

	// The child registers the shipping types alone and mounts the same files.
	const std::filesystem::path self = platform::GetExecutablePath();
	const test::SProcessResult same = test::RunProcess(
		self,
		std::vector<FString> { FString(test::ChildModeSwitch) + "cook-data-mount", FString::FromPath(content), "same" },
		{}, std::chrono::seconds(60));
	ASSERT_EQ(same.ExitCode, 0) << same.Output.CStr() << same.Errors.CStr();
	const std::vector<SChildLine> lines = ParseChildLines(same.Output.View());
	std::unordered_map<FString, uint32> childTypes;   // reflected and asset type names -> the child's own id or index
	uint32 typeLines = 0u;
	uint32 recordLines = 0u;
	for (const SChildLine& line : lines)
	{
		if (line.Kind == "reflected" || line.Kind == "asset")
		{
			++typeLines;
			const uint32 mapped = line.Values.contains("mapped") ? line.Values.at("mapped") : ~0u;
			const uint32 own = line.Values.contains("own") ? line.Values.at("own") : ~1u;
			EXPECT_EQ(mapped, own) << line.Name.CStr()
				<< ": every TYPES entry is remapped by name onto the child's own registry";
			EXPECT_EQ(
				own == (line.Kind == "reflected"
					? static_cast<uint32>(reflect::InvalidTypeId)
					: static_cast<uint32>(EAssetTypeIndex::Invalid)),
				line.Name == DevOnlyTypeName)
				<< line.Name.CStr() << ": the child has every type but the dev-only one";
			childTypes[line.Name] = own;
		}
	}
	EXPECT_EQ(typeLines, static_cast<uint32>(cooked.GetTypes().size())) << same.Output.CStr();
	ASSERT_TRUE(childTypes.contains(FString(ItemTypeName))) << same.Output.CStr();
	ASSERT_TRUE(childTypes.contains(FString(RowTypeName))) << same.Output.CStr();
	EXPECT_NE(childTypes[FString(ItemTypeName)], static_cast<uint32>(parentTypes[FString(ItemTypeName)]))
		<< "the child must assign CookDataTest.Item another TypeId, or the remap proves nothing";
	EXPECT_NE(childTypes[FString(RowTypeName)], static_cast<uint32>(parentTypes[FString(RowTypeName)]))
		<< "the child must assign CookDataTest.Row another TypeId, or the remap proves nothing";
	// Each record's type and row type, as the child's catalog answers them, are the child's ids for the names the cook
	// recorded (records in the same order in both processes: ascending ids).
	for (const SChildLine& line : lines)
	{
		if (line.Kind != "record")
		{
			continue;
		}
		ASSERT_LT(recordLines, cooked.GetRecordCount());
		const uint32 record = recordLines++;
		EXPECT_EQ(line.Name, FString::Format("{:016x}", cooked.GetIds()[record]));
		const SCookedType* type = cooked.GetType(record);
		const SCookedType* rowType = cooked.GetRowType(record);
		ASSERT_NE(type, nullptr) << line.Name.CStr();
		EXPECT_EQ(line.Values.at("type"), childTypes[FString(type->Name)])
			<< line.Name.CStr() << " " << FString(type->Name).CStr();
		EXPECT_EQ(
			line.Values.at("row"),
			rowType != nullptr ? childTypes[FString(rowType->Name)] : static_cast<uint32>(reflect::InvalidTypeId))
			<< line.Name.CStr();
	}
	EXPECT_EQ(recordLines, 3u) << same.Output.CStr();
	const std::optional<uint32> ammo = cooked.FindRecord(IdOfGuid(AmmoGuid));
	ASSERT_TRUE(ammo.has_value());
	ASSERT_NE(cooked.GetRowType(*ammo), nullptr);
	EXPECT_EQ(cooked.GetRowType(*ammo)->Name, RowTypeName)
		<< "the table's row type is in TYPES and remapped with the rest";

	// A child whose CookDataTest.Item has one field more refuses the mount, naming the type and the hash.
	const test::SProcessResult changed = test::RunProcess(
		self,
		std::vector<FString> {
			FString(test::ChildModeSwitch) + "cook-data-mount", FString::FromPath(content), "changed"
		},
		{}, std::chrono::seconds(60));
	EXPECT_EQ(changed.ExitCode, 3) << changed.Output.CStr() << changed.Errors.CStr();
	EXPECT_TRUE(changed.Output.Contains("LOAD005")) << changed.Output.CStr();
	EXPECT_TRUE(changed.Output.Contains(
		FString::Format("was cooked with a different {} layout (SchemaHash differs)", ItemTypeName)))
		<< changed.Output.CStr();
}

TEST_F(
	CookDataTest, ADataAssetReferencingANeverAssetIsCook001WithEachReferrersInstigatorChainAndCooksOnceTheReferencesGo)
{
	WriteDocument("Data/Ніколи.frt", NeverGuid, "$type: CookDataTest.Item\nDisplayName: Ніколи\n");
	WriteDocument(
		"Data/Набої ніколи.frt", NeverAmmoGuid,
		"$type: frt.DataTable\n$rowType: CookDataTest.Row\nRows:\n  Heavy: { Damage: 40 }\n");
	WriteDocument(
		"Data/Завжди.frt", AlwaysGuid,
		"$type: CookDataTest.Item\nDisplayName: Завжди\nUpgrade: /Project/Data/Ніколи.frt\n");
	WriteDocument(
		"Data/Гвинтівка.frt", RifleGuid,
		FString::Format(
			"$type: CookDataTest.Item\nDisplayName: Гвинтівка\nPart: /Project/Data/Ніколи.frt\n"
			"Ammo: {{ $asset: {}, row: Heavy }}\n",
			NeverAmmoGuid).View());
	StartRegistry();
	MakeService();
	WriteLastGood(Output());

	// --keep-going: a soft reference from the Always asset, a hard one and a hard row reference from an AllIncluded one.
	const SCookResult all = Cook(true);
	EXPECT_FALSE(all.bSucceeded);
	EXPECT_TRUE(HoldsOnlyTheLastGoodCook(Output())) << "a failed cook moves nothing into place";
	ASSERT_EQ(all.Problems.size(), 3u) << DescribeProblems(all.Problems).CStr();
	EXPECT_EQ(CountCode(all.Problems, Cook001), 3u) << DescribeProblems(all.Problems).CStr();
	const SDiagnostic* const upgrade = FindProblem(all.Problems, Cook001, AlwaysPath, "Upgrade");
	const SDiagnostic* const part = FindProblem(all.Problems, Cook001, RiflePath, "Part");
	const SDiagnostic* const row = FindProblem(all.Problems, Cook001, RiflePath, "Ammo");
	ASSERT_NE(upgrade, nullptr) << DescribeProblems(all.Problems).CStr();
	ASSERT_NE(part, nullptr) << DescribeProblems(all.Problems).CStr();
	ASSERT_NE(row, nullptr) << DescribeProblems(all.Problems).CStr();
	EXPECT_EQ(upgrade->Severity, ESeverity::Error);
	EXPECT_EQ(
		upgrade->Message,
		FString::Format("{} → {}.Upgrade → {}: {}", AlwaysInstigator, AlwaysPath, NeverPath, NeverRule));
	EXPECT_EQ(part->Message, FString::Format("AllIncluded → {}.Part → {}: {}", RiflePath, NeverPath, NeverRule));
	EXPECT_EQ(
		row->Message, FString::Format("AllIncluded → {}.Ammo → {}#Heavy: {}", RiflePath, NeverAmmoPath, NeverAmmoRule))
		<< "a row's dependency is its table: the table's rule";
	ASSERT_EQ(all.Report.Excluded.size(), 2u);
	for (const SCookReportExcluded& excluded : all.Report.Excluded)
	{
		EXPECT_EQ(excluded.Reason, excluded.Path == NeverPath ? FString(NeverRule) : FString(NeverAmmoRule))
			<< excluded.Path.CStr();
	}

	// Without --keep-going the cook stops at the first: the first referrer in path order (Гвинтівка before Завжди).
	const SCookResult first = Cook();
	EXPECT_FALSE(first.bSucceeded);
	ASSERT_EQ(first.Problems.size(), 1u) << DescribeProblems(first.Problems).CStr();
	EXPECT_EQ(first.Problems[0].Code, Cook001);
	EXPECT_EQ(first.Problems[0].Subject, RiflePath);
	EXPECT_EQ(first.Problems[0].Message, all.Problems[0].Message);
	EXPECT_TRUE(HoldsOnlyTheLastGoodCook(Output()));

	// The references go: the same data assets build and cook, each with its first instigator.
	WriteDocument(
		"Data/Завжди.frt", AlwaysGuid,
		"$type: CookDataTest.Item\nDisplayName: Завжди\nUpgrade: /Project/Data/Гвинтівка.frt\n");
	WriteDocument("Data/Гвинтівка.frt", RifleGuid, "$type: CookDataTest.Item\nDisplayName: Гвинтівка\n");
	Rescan({ AlwaysPath, RiflePath });
	const SCookResult fixed = Cook();
	ASSERT_TRUE(fixed.bSucceeded) << DescribeProblems(fixed.Problems).CStr();
	ASSERT_EQ(fixed.Report.Assets.size(), 2u);
	for (const SCookReportAsset& asset : fixed.Report.Assets)
	{
		EXPECT_EQ(asset.AssetType, "frt.DataAsset") << asset.Path.CStr();
		EXPECT_EQ(asset.Type, ItemTypeName) << asset.Path.CStr();
		EXPECT_EQ(asset.Instigator, asset.Path == AlwaysPath ? FString(AlwaysInstigator) : FString("AllIncluded"))
			<< asset.Path.CStr();
	}
	EXPECT_EQ(fixed.Builds.Builds + fixed.Builds.DdcHits + fixed.Builds.StateHits + fixed.Builds.WorkerStateHits, 2u);
	CCookedRegistry cooked;
	ASSERT_TRUE(cooked.Mount(Output() / "Content", GetCurrentTarget()));
	EXPECT_EQ(cooked.GetRecordCount(), 2u);
	EXPECT_FALSE(cooked.Find(IdOfGuid(NeverGuid)).has_value());
	EXPECT_EQ(cooked.ResolvePath(AlwaysPath), IdOfGuid(AlwaysGuid));
	EXPECT_FALSE(std::filesystem::exists(Output() / LastGoodFile.View().ToPath()))
		<< "the good cook replaced the last one";
}

TEST_F(CookDataTest, ANoCookFieldReferencingANeverAssetIsNoCook001AndTheCookedAssetDoesNotDependOnIt)
{
	// Ескіз's Preview is a hard reference under meta::NoCook; Звичайний names the same asset in a plain hard field.
	WriteDocument("Data/Ніколи.frt", NeverGuid, "$type: CookDataTest.Item\nDisplayName: Ніколи\n");
	WriteDocument(
		"Data/Ескіз.frt", SketchGuid,
		"$type: CookDataTest.Item\nDisplayName: Ескіз\nPreview: /Project/Data/Ніколи.frt\n");
	WriteDocument(
		"Data/Звичайний.frt", PlainGuid,
		"$type: CookDataTest.Item\nDisplayName: Звичайний\nPart: /Project/Data/Ніколи.frt\n");
	StartRegistry();
	MakeService();

	// Dev keeps the NoCook edge, hard and EditorOnly; the plain one is hard and not EditorOnly.
	const CRegistryView& view = Registry->Live();
	const std::optional<SRecordId> sketch = RecordOf("/Project/Data/Ескіз.frt");
	const std::optional<SRecordId> never = RecordOf(NeverPath);
	ASSERT_TRUE(sketch && never);
	uint32 sketchEdges = 0u;
	view.ForEachDependency(*sketch, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
	{
		++sketchEdges;
		EXPECT_EQ(Edge.To, *never);
		EXPECT_EQ(Edge.FieldPath, FStringView("Preview"));
		EXPECT_TRUE(HasAnyFlags(Edge.Flags, EDepFlags::Hard)) << "a TAssetRef is hard whatever the field above it";
		EXPECT_TRUE(HasAnyFlags(Edge.Flags, EDepFlags::EditorOnly)) << "under a NoCook field";
	});
	EXPECT_EQ(sketchEdges, 1u);

	const SCookResult both = Cook(true);
	EXPECT_FALSE(both.bSucceeded);
	ASSERT_EQ(both.Problems.size(), 1u) << "only the plain field's reference" << DescribeProblems(both.Problems).CStr();
	EXPECT_EQ(both.Problems[0].Code, Cook001);
	EXPECT_EQ(both.Problems[0].Subject, "/Project/Data/Звичайний.frt");
	EXPECT_EQ(both.Problems[0].FieldPath, "Part");
	EXPECT_FALSE(std::filesystem::exists(Output())) << "a failed cook moves nothing into place";

	// Without the plain reference the cook succeeds; the NoCook one is neither followed nor packaged.
	WriteDocument("Data/Звичайний.frt", PlainGuid, "$type: CookDataTest.Item\nDisplayName: Звичайний\n");
	Rescan({ "/Project/Data/Звичайний.frt" });
	const SCookResult result = Cook();
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(result.Report.Assets.size(), 2u);
	ASSERT_EQ(result.Report.Excluded.size(), 1u);
	EXPECT_EQ(result.Report.Excluded[0].Path, NeverPath);
	CCookedRegistry cooked;
	ASSERT_TRUE(cooked.Mount(Output() / "Content", GetCurrentTarget()));
	EXPECT_FALSE(cooked.Find(IdOfGuid(NeverGuid)).has_value()) << "the NoCook target is not packaged";
	ASSERT_TRUE(cooked.Find(IdOfGuid(SketchGuid)).has_value());
	uint32 hardDependencies = 0u;
	cooked.ForEachHardDependency(IdOfGuid(SketchGuid), [&] (SAssetId64 Target, bool /*bRow*/)
	{
		++hardDependencies;
		ADD_FAILURE() << "a hard dependency on " << FString::Format("{:016x}", Target.Value).CStr();
	});
	EXPECT_EQ(hardDependencies, 0u) << "the cooked referrer does not preload what its NoCook field names";
}

TEST_F(CookDataTest, ADataAssetWithAData001ErrorAndTwoNamedDocumentsWithAData010ErrorFailTheCookAndKeepGoingListsBoth)
{
#if FRT_MONOLITHIC
	GTEST_SKIP()
		<< "Release is monolithic: Core-TestGame (Test.Named and its validator) exists in Debug and Development only";
#else
	ASSERT_TRUE(LoadTestGame());
	// Безіменний has no DisplayName (Required: DATA001, Analyze); Alpha and Gamma share Sword (Test.UniqueDisplayName:
	// DATA010 once, on Alpha, naming both); Beta's name is its own.
	WriteDocument("Data/Безіменний.frt", NamelessGuid, "$type: CookDataTest.Item\nCount: 4\n");
	WriteDocument("Named/Alpha.frt", AlphaGuid, "$type: Test.Named\nDisplayName: Sword\n");
	WriteDocument("Named/Beta.frt", BetaGuid, "$type: Test.Named\nDisplayName: Axe\n");
	WriteDocument("Named/Gamma.frt", GammaGuid, "$type: Test.Named\nDisplayName: Sword\n");
	StartRegistry();
	MakeService();
	WriteLastGood(Output());
	constexpr FStringLiteral namelessPath = "/Project/Data/Безіменний.frt";
	constexpr FStringLiteral alphaPath = "/Project/Named/Alpha.frt";

	// Without --keep-going: the first failure (the cooked records' own problems come before the validators').
	const SCookResult first = Cook();
	EXPECT_FALSE(first.bSucceeded);
	ASSERT_EQ(first.Problems.size(), 1u) << DescribeProblems(first.Problems).CStr();
	EXPECT_EQ(first.Problems[0].Code, Data001);
	EXPECT_EQ(first.Problems[0].Severity, ESeverity::Error);
	EXPECT_EQ(first.Problems[0].Subject, namelessPath);
	EXPECT_EQ(first.Problems[0].FieldPath, "DisplayName");
	EXPECT_TRUE(HoldsOnlyTheLastGoodCook(Output())) << "nothing moved out of <Target>.tmp";

	// --keep-going: both.
	const SCookResult all = Cook(true);
	EXPECT_FALSE(all.bSucceeded);
	EXPECT_TRUE(HoldsOnlyTheLastGoodCook(Output())) << "nothing moved out of <Target>.tmp";
	ASSERT_EQ(all.Problems.size(), 2u) << DescribeProblems(all.Problems).CStr();
	EXPECT_EQ(all.Problems[0].Code, Data001);
	EXPECT_EQ(all.Problems[0].Subject, namelessPath);
	const SDiagnostic& shared = all.Problems[1];
	EXPECT_EQ(shared.Code, Data010);
	EXPECT_EQ(shared.Severity, ESeverity::Error);
	EXPECT_EQ(shared.Subject, alphaPath);
	EXPECT_EQ(shared.FieldPath, "DisplayName");
	EXPECT_EQ(
		shared.Message,
		FString::Format(
			"{}: DisplayName 'Sword' is shared by 2 {} records: {}, /Project/Named/Gamma.frt",
			test_game::UniqueDisplayNameValidatorName, test_game::NamedTypeName, alphaPath));

	// Both fixed: the same records cook, Core-TestGame's type among them.
	WriteDocument(
		"Data/Безіменний.frt", NamelessGuid, "$type: CookDataTest.Item\nDisplayName: Тепер з іменем\nCount: 4\n");
	WriteDocument("Named/Gamma.frt", GammaGuid, "$type: Test.Named\nDisplayName: Mace\n");
	Rescan({ namelessPath, "/Project/Named/Gamma.frt" });
	const SCookResult fixed = Cook();
	ASSERT_TRUE(fixed.bSucceeded) << DescribeProblems(fixed.Problems).CStr();
	EXPECT_EQ(fixed.Report.Assets.size(), 4u);
	const auto named = std::count_if(
		fixed.Report.Assets.begin(), fixed.Report.Assets.end(),
		[] (const SCookReportAsset& Asset) { return Asset.Type == test_game::NamedTypeName; });
	EXPECT_EQ(named, 3);
#endif
}

TEST_F(CookDataTest, AValidatorErrorFailsTheCookOnACookedRecordOnARecordTheCookLeavesOutAndOnAnIdTheRegistryDoesNotHold)
{
	const CScopedReportingValidator validator;
	ASSERT_TRUE(validator.bRegistered);
	WriteDocument("Data/Ніколи.frt", NeverGuid, "$type: CookDataTest.Item\nDisplayName: Ніколи\n");
	WriteDocument("Data/Меч.frt", SwordGuid, "$type: CookDataTest.Item\nDisplayName: Меч\n");
	StartRegistry();
	MakeService();

	// Nothing reported: the cook succeeds, so what fails below is the validator's result.
	const SCookResult clean = Cook(true);
	ASSERT_TRUE(clean.bSucceeded) << DescribeProblems(clean.Problems).CStr();

	// About a cooked record: its subject.
	GReportOn = { IdOf(SwordPath) };
	const SCookResult cooked = Cook(true);
	EXPECT_FALSE(cooked.bSucceeded);
	ASSERT_EQ(cooked.Problems.size(), 1u) << DescribeProblems(cooked.Problems).CStr();
	EXPECT_EQ(cooked.Problems[0].Code, Data010);
	EXPECT_EQ(cooked.Problems[0].Subject, SwordPath);
	EXPECT_EQ(cooked.Problems[0].Message, FString::Format("{}: the test reports it", ReportingValidatorName));

	// About a record the cook leaves out (Cook: Never): a result about several records is reported on one of them, so the
	// cook cannot tell that it concerns no cooked record.
	GReportOn = { IdOf(NeverPath) };
	const SCookResult uncooked = Cook(true);
	EXPECT_FALSE(uncooked.bSucceeded);
	ASSERT_EQ(uncooked.Problems.size(), 1u) << DescribeProblems(uncooked.Problems).CStr();
	EXPECT_EQ(uncooked.Problems[0].Code, Data010);
	EXPECT_EQ(uncooked.Problems[0].Subject, NeverPath);

	// About an id the registry does not hold: an empty subject.
	constexpr SAssetId64 unknown { 0x0123456789ABCDEFull };
	GReportOn = { unknown };
	const SCookResult nowhere = Cook(true);
	EXPECT_FALSE(nowhere.bSucceeded);
	ASSERT_EQ(nowhere.Problems.size(), 1u) << DescribeProblems(nowhere.Problems).CStr();
	EXPECT_EQ(nowhere.Problems[0].Code, Data010);
	EXPECT_TRUE(nowhere.Problems[0].Subject.IsEmpty()) << nowhere.Problems[0].Subject.CStr();
	EXPECT_EQ(
		nowhere.Problems[0].Message,
		FString::Format(
			"{}: the test reports it (reported on asset 0123456789abcdef, which the registry does not hold)",
			ReportingValidatorName));
}

TEST_F(CookDataTest, AValidatorResultFailsTheCookWithTheSeverityAFoldersValidationListGivesItInValidate)
{
	const CScopedReportingValidator validator;
	ASSERT_TRUE(validator.bRegistered);
	// The project's rule file makes DATA010 a warning (appended: the rules keep the lines the other tests name), and Data/'s
	// own an error again: the deepest file that lists the code wins.
	Tree->WriteProjectRules(FString::Format("{}Validation:\n  DATA010: Warning\n", ProjectRules).View());
	Tree->WriteProjectContent("Data/Assets.yml", "FormatVersion: 1\nValidation:\n  DATA010: Error\n");
	constexpr FStringLiteral sketchPath = "/Project/Чернетки/Ескіз.frt";
	WriteDocument("Data/Меч.frt", SwordGuid, "$type: CookDataTest.Item\nDisplayName: Меч\n");
	WriteDocument("Чернетки/Ескіз.frt", SketchGuid, "$type: CookDataTest.Item\nDisplayName: Ескіз\n");
	StartRegistry();
	MakeService();

	// The run's one DATA010 as `validate` shows it: on what, with which severity.
	const auto validate = [this] () -> std::optional<std::pair<FString, ESeverity>>
	{
		SValidateOptions options;
		options.Mounts = &Registry->GetMounts();
		options.Rules = &Registry->GetRules();
		std::vector<SDiagnostic> problems;
		RunValidation(Registry->Live(), options, problems);
		std::optional<std::pair<FString, ESeverity>> shown;
		for (const SDiagnostic& problem : problems)
		{
			if (problem.Code == Data010)
			{
				EXPECT_FALSE(shown.has_value()) << "a second DATA010: " << problem.Message.CStr();
				shown.emplace(problem.Subject, problem.Severity);
			}
		}
		return shown;
	};
	struct SCase
	{
		FStringView What;
		SAssetId64 ReportOn;
		FStringView ShownOn;
		ESeverity Severity;
	};
	constexpr SAssetId64 unknown { 0x0123456789ABCDEFull };
	const SCase cases[] = {
		{ "a record in Data/ (Data/Assets.yml: an error)", IdOf(SwordPath), SwordPath, ESeverity::Error },
		{ "a record outside Data/ (Config/Assets.yml: a warning)", IdOf(sketchPath), sketchPath, ESeverity::Warning },
		{
			"an id the registry does not hold (the project's root, Config/Assets.yml: a warning)", unknown, "/Project",
			ESeverity::Warning
		},
	};
	for (const SCase& step : cases)
	{
		SCOPED_TRACE(FString(step.What).CStr());
		GReportOn = { step.ReportOn };
		const std::optional<std::pair<FString, ESeverity>> shown = validate();
		ASSERT_TRUE(shown.has_value());
		EXPECT_EQ(shown->first, step.ShownOn);
		EXPECT_EQ(shown->second, step.Severity);
		const SCookResult result = Cook(true);
		if (step.Severity != ESeverity::Error)
		{
			EXPECT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
			continue;
		}
		EXPECT_FALSE(result.bSucceeded);
		ASSERT_EQ(result.Problems.size(), 1u) << DescribeProblems(result.Problems).CStr();
		EXPECT_EQ(result.Problems[0].Code, Data010);
		EXPECT_EQ(result.Problems[0].Severity, ESeverity::Error);
		EXPECT_EQ(result.Problems[0].Subject, step.ShownOn);
	}
}

TEST_F(CookDataTest, ANameTwoCookedRecordsShareFailsTheCookThoughTheValidatorReportsItOnARecordTheCookLeavesOut)
{
#if FRT_MONOLITHIC
	GTEST_SKIP()
		<< "Release is monolithic: Core-TestGame (Test.Named and its validator) exists in Debug and Development only";
#else
	ASSERT_TRUE(LoadTestGame());
	// Three Test.Named documents named Sword: Ніколи (Cook: Never) comes first in the query's order, so Core-TestGame's
	// validator reports the name once, on it, naming all three, while Alpha and Gamma would ship it twice.
	constexpr FStringLiteral alphaPath = "/Project/Named/Alpha.frt";
	constexpr FStringLiteral gammaPath = "/Project/Named/Gamma.frt";
	WriteDocument("Data/Ніколи.frt", NeverGuid, "$type: Test.Named\nDisplayName: Sword\n");
	WriteDocument("Named/Alpha.frt", AlphaGuid, "$type: Test.Named\nDisplayName: Sword\n");
	WriteDocument("Named/Gamma.frt", GammaGuid, "$type: Test.Named\nDisplayName: Sword\n");
	StartRegistry();
	MakeService();
	WriteLastGood(Output());

	const SCookResult shared = Cook(true);
	EXPECT_FALSE(shared.bSucceeded);
	EXPECT_TRUE(HoldsOnlyTheLastGoodCook(Output())) << "nothing moved out of <Target>.tmp";
	ASSERT_EQ(shared.Problems.size(), 1u) << DescribeProblems(shared.Problems).CStr();
	EXPECT_EQ(shared.Problems[0].Code, Data010);
	EXPECT_EQ(shared.Problems[0].Subject, NeverPath) << "the first of the three in the query's order";
	EXPECT_EQ(
		shared.Problems[0].Message,
		FString::Format(
			"{}: DisplayName 'Sword' is shared by 3 {} records: {}, {}, {}", test_game::UniqueDisplayNameValidatorName,
			test_game::NamedTypeName, NeverPath, alphaPath, gammaPath));

	// Gamma renamed: Alpha shares its name with Ніколи alone, which ships nothing, and the result still fails the cook:
	// its subject is all the cook knows of it (`validate --ci` fails on it as well).
	WriteDocument("Named/Gamma.frt", GammaGuid, "$type: Test.Named\nDisplayName: Mace\n");
	Rescan({ gammaPath });
	const SCookResult once = Cook(true);
	EXPECT_FALSE(once.bSucceeded);
	ASSERT_EQ(once.Problems.size(), 1u) << DescribeProblems(once.Problems).CStr();
	EXPECT_EQ(once.Problems[0].Subject, NeverPath);

	// Ніколи renamed too: the two cooked records cook.
	WriteDocument("Data/Ніколи.frt", NeverGuid, "$type: Test.Named\nDisplayName: Spear\n");
	Rescan({ NeverPath });
	const SCookResult fixed = Cook();
	ASSERT_TRUE(fixed.bSucceeded) << DescribeProblems(fixed.Problems).CStr();
	EXPECT_EQ(fixed.Report.Assets.size(), 2u);
#endif
}

TEST_F(CookDataTest, APinnedAndARenamedRowResolveInTheCookByKeyAndByPathAsInDev)
{
	// Rifle was renamed Rifle556 and keeps its old id through a `$id` pin; Door is pinned to an id of its own; Pistol is
	// derived (row keys are identifiers, so ASCII). Меч's hard row reference still says the old key.
	const uint64 oldRifleId = MakeRowId("Rifle");
	WriteDocument(
		"Data/Набої.frt", AmmoGuid,
		FString::Format(
			"$type: frt.DataTable\n$rowType: CookDataTest.Row\nRows:\n"
			"  Pistol: {{ Damage: 10 }}\n  Rifle556: {{ $id: ${:016x}, Damage: 20 }}\n  Door: {{ $id: $00000000000000ab, Damage: 30 }}\n",
			oldRifleId).View());
	WriteDocument(
		"Data/Меч.frt", SwordGuid,
		FString::Format("$type: CookDataTest.Item\nDisplayName: Меч\nAmmo: {{ $asset: {}, row: Rifle }}\n", AmmoGuid)
			.View());
	StartRegistry();
	MakeService();
	const SCookResult result = Cook();
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	CCookedRegistry cooked;
	ASSERT_TRUE(cooked.Mount(Output() / "Content", GetCurrentTarget()));

	const CRegistryView& view = Registry->Live();
	const std::optional<SRecordId> table = RecordOf(AmmoPath);
	ASSERT_TRUE(table.has_value());
	const auto idOf = [&] (std::optional<SRecordId> Record) -> std::optional<SAssetId64>
	{
		SAssetData data;
		return Record && view.GetRecord(*Record, data) ? std::optional<SAssetId64>(data.Id64) : std::nullopt;
	};
	const SAssetId64 tableId = IdOfGuid(AmmoGuid);
	const SAssetId64 rifle = IdOfGuid(AmmoGuid, oldRifleId);
	const SAssetId64 door = IdOfGuid(AmmoGuid, 0xABu);
	EXPECT_EQ(idOf(view.FindRow(*table, "Rifle556")), std::optional<SAssetId64>(rifle))
		<< "dev: the renamed row keeps its old id";
	EXPECT_EQ(idOf(view.FindRow(*table, "Door")), std::optional<SAssetId64>(door));

	// Every key the table has, by key as dev's FindRow answers it and by "path#key" as dev's FindByPath answers it (the file
	// part under the fold, the key byte for byte).
	for (const FStringView key : { FStringView("Pistol"), FStringView("Rifle556"), FStringView("Door") })
	{
		EXPECT_EQ(cooked.ResolveRow(tableId, key), idOf(view.FindRow(*table, key))) << FString(key).CStr();
	}
	for (const FStringView path : {
		FStringView("/Project/Data/Набої.frt#Pistol"), FStringView("/Project/Data/Набої.frt#Rifle556"),
		FStringView("/Project/Data/Набої.frt#Door"), FStringView("/project/DATA/набої.FRT#Door"),
		FStringView("/Project/Data/Набої.frt")
	})
	{
		const std::optional<SAssetId64> dev = idOf(view.FindByPath(path));
		EXPECT_TRUE(dev.has_value()) << FString(path).CStr();
		EXPECT_EQ(cooked.ResolvePath(path), dev) << FString(path).CStr();
	}
	// The old key is no key of the table, but the id it derives is the pin: it leads to the renamed row. A row reference that
	// stores that id (`row: Rifle`, Меч's) is canonical in both. A key no row ever had leads nowhere.
	EXPECT_FALSE(view.FindRow(*table, "Rifle").has_value());
	SDiagnostic notice;
	EXPECT_EQ(
		idOf(view.FindByPath("/Project/Data/Набої.frt#Rifle", nullptr, &notice)), std::optional<SAssetId64>(rifle));
	EXPECT_EQ(notice.Code, Ref006) << notice.Message.CStr();
	EXPECT_FALSE(view.FindByPath("/Project/Data/Набої.frt#Cannon").has_value());
	EXPECT_EQ(cooked.ResolveRow(tableId, "Rifle"), std::optional<SAssetId64>(rifle))
		<< "the old key's derived id is the pin";
	EXPECT_EQ(cooked.ResolvePath("/Project/Data/Набої.frt#Rifle"), std::optional<SAssetId64>(rifle));
	EXPECT_FALSE(cooked.ResolveRow(tableId, "Cannon").has_value());
	EXPECT_FALSE(cooked.ResolvePath("/Project/Data/Набої.frt#Cannon").has_value());

	// Меч depends on the table through its row (the old key resolved to the renamed row in dev).
	std::vector<std::pair<SAssetId64, bool>> dependencies;
	cooked.ForEachHardDependency(
		IdOfGuid(SwordGuid), [&] (SAssetId64 Target, bool bRow) { dependencies.emplace_back(Target, bRow); });
	ASSERT_EQ(dependencies.size(), 1u);
	EXPECT_EQ(dependencies[0].first, tableId);
	EXPECT_TRUE(dependencies[0].second) << "a row of the target table";
}

TEST_F(CookDataTest, TheRowsOfATableResolveByTheirIdsUnderAGuidItAbsorbedWhereAnEntryOfTheLedgerForOneWins)
{
	Tree->WriteProjectRules(FString(ProjectRules) + "Safety: { IdLedger: true }\n");
	SAssetMeta meta;
	meta.Aliases.push_back(SGuid::Parse(RetiredGuid).value_or(SGuid {}));
	WriteDocument(
		"Data/Набої.frt", AmmoGuid,
		FString::Format(
			"$type: frt.DataTable\n$rowType: CookDataTest.Row\nRows:\n  Pistol: {{ Damage: 10 }}\n"
			"  Rifle556: {{ $id: ${:016x}, Damage: 20 }}\n  Door: {{ Damage: 30 }}\n",
			MakeRowId("Rifle")).View(),
		std::move(meta));
	// The table that is gone had a Door of its own, which became a Pistol.
	SIdLedgerEntry entry;
	entry.Retired = SAssetId { SGuid::Parse(RetiredGuid).value_or(SGuid {}), MakeRowId("Door") };
	entry.Canonical = SAssetId { SGuid::Parse(AmmoGuid).value_or(SGuid {}), MakeRowId("Pistol") };
	entry.Kind = EIdLedgerKind::Alias;
	FString ledger;
	ASSERT_TRUE(EmitIdLedger(std::span<const SIdLedgerEntry>(&entry, 1u), ledger));
	test::rules::WriteFile(GetIdLedgerPath(ProjectDir()), ledger);
	StartRegistry();
	MakeService();
	const SCookResult result = Cook(true);
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	CCookedRegistry cooked;
	ASSERT_TRUE(cooked.Mount(Output() / "Content", GetCurrentTarget()));
	const CRegistryCatalog dev(*Registry);
	EXPECT_EQ(cooked.ResolveAlias(IdOfGuid(RetiredGuid)), IdOfGuid(AmmoGuid));
	for (const auto& [former, now] : std::initializer_list<std::pair<FStringView, FStringView>> {
		{ "Pistol", "Pistol" },
		{ "Rifle", "Rifle" },
		{ "Door", "Pistol" }
	})
	{
		const SAssetId64 id = IdOfGuid(RetiredGuid, MakeRowId(former));
		EXPECT_EQ(dev.ResolveAlias(id), IdOfGuid(AmmoGuid, MakeRowId(now))) << FString(former).CStr();
		EXPECT_EQ(cooked.ResolveAlias(id), dev.ResolveAlias(id)) << FString(former).CStr();
	}
	EXPECT_FALSE(cooked.ResolveAlias(IdOfGuid(RetiredGuid, MakeRowId("Cannon"))).IsValid());
}

TEST_F(
	CookDataTest, AnEntryOfTheLedgerForARowThatIsGoneLeadsNowhereOrToTheRowOfThatIdInTheTableThatAbsorbedItsOwnAsInDev)
{
	Tree->WriteProjectRules(FString(ProjectRules) + "Safety: { IdLedger: true }\n");
	SAssetMeta meta;
	meta.Aliases.push_back(SGuid::Parse(RetiredGuid).value_or(SGuid {}));
	WriteDocument(
		"Data/Набої.frt", AmmoGuid,
		"$type: frt.DataTable\n$rowType: CookDataTest.Row\nRows:\n  Pistol: { Damage: 10 }\n  Door: { Damage: 30 }\n",
		std::move(meta));
	// The row Rifle was renamed Rifle556, and the absorbed table's Door became Cannon; both are deleted since. A sub-asset the
	// document never had is a third entry that leads nowhere.
	WriteLedger({
		{ LedgerId(AmmoGuid, "Rifle556"), LedgerId(AmmoGuid, "Rifle") },
		{ LedgerId(RetiredGuid, "Door"), LedgerId(AmmoGuid, "Cannon") },
		{ LedgerId(NamelessGuid, "Pistol"), LedgerId(AmmoGuid, "Shotgun") }
	});
	StartRegistry();
	MakeService();
	const SCookResult result = Cook(true);
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	CCookedRegistry cooked;
	ASSERT_TRUE(cooked.Mount(Output() / "Content", GetCurrentTarget()));
	const CRegistryCatalog dev(*Registry);
	const SAssetId64 renamed = IdOfGuid(AmmoGuid, MakeRowId("Rifle556"));
	EXPECT_FALSE(dev.ResolveAlias(renamed).IsValid());
	EXPECT_FALSE(cooked.ResolveAlias(renamed).IsValid()) << "a row that is gone, by the id its key had after a rename";
	const SAssetId64 absorbed = IdOfGuid(RetiredGuid, MakeRowId("Door"));
	EXPECT_EQ(dev.ResolveAlias(absorbed), IdOfGuid(AmmoGuid, MakeRowId("Door")));
	EXPECT_EQ(cooked.ResolveAlias(absorbed), IdOfGuid(AmmoGuid, MakeRowId("Door")))
		<< "the row of that id, as of any other of the absorbed table";
	const std::optional<SRecordId> door = Registry->Live().Find(LedgerId(RetiredGuid, "Door"));
	SAssetData found;
	ASSERT_TRUE(door && Registry->Live().GetRecord(*door, found))
		<< "the registry's own lookup, which the catalog's answer goes by";
	EXPECT_EQ(found.Id64, IdOfGuid(AmmoGuid, MakeRowId("Door")));
	EXPECT_FALSE(dev.ResolveAlias(IdOfGuid(NamelessGuid, MakeRowId("Pistol"))).IsValid());
	EXPECT_FALSE(cooked.ResolveAlias(IdOfGuid(NamelessGuid, MakeRowId("Pistol"))).IsValid());
}

// A row of a table that was consolidated away goes, by the ledger, to a row of a table that does not ship, though the table that
// absorbed it as a whole does. What refers to it cannot be answered with another row: the cook refuses, and without such a
// reference the package has no answer for the id. The row beside it, which the ledger does not name, is the shipped table's.
TEST_F(CookDataTest, ARowOfAConsolidatedTableWhoseReplacementDoesNotShipIsCook001)
{
	Tree->WriteProjectRules(FString(ProjectRules) + "Safety: { IdLedger: true }\n");
	SAssetMeta meta;
	meta.Aliases.push_back(SGuid::Parse(RetiredGuid).value_or(SGuid {}));
	WriteDocument(
		"Data/Набої.frt", AmmoGuid,
		"$type: frt.DataTable\n$rowType: CookDataTest.Row\nRows:\n  Heavy: { Damage: 10 }\n  Door: { Damage: 30 }\n",
		std::move(meta));
	WriteDocument(
		"Data/Набої ніколи.frt", NeverAmmoGuid,
		"$type: frt.DataTable\n$rowType: CookDataTest.Row\nRows:\n  Heavy: { Damage: 40 }\n");
	WriteLedger({ { LedgerId(RetiredGuid, "Heavy"), LedgerId(NeverAmmoGuid, "Heavy") } });
	const auto writeUser = [this] (FStringView Row)
	{
		WriteDocument(
			"Data/Гвинтівка.frt", RifleGuid,
			FString::Format(
				"$type: CookDataTest.Item\nDisplayName: Гвинтівка\nAmmo: {{ $asset: {}, row: {} }}\n", RetiredGuid, Row)
				.View());
	};
	writeUser("Heavy");
	StartRegistry();
	MakeService();
	const SCookResult refused = Cook(true);
	EXPECT_FALSE(refused.bSucceeded);
	ASSERT_EQ(refused.Problems.size(), 1u) << DescribeProblems(refused.Problems).CStr();
	EXPECT_EQ(refused.Problems[0].Code, Cook001);
	EXPECT_EQ(
		refused.Problems[0].Message,
		FString::Format("AllIncluded → {}.Ammo → {}#Heavy: {}", RiflePath, NeverAmmoPath, NeverAmmoRule));

	writeUser("Door");
	Rescan({ RiflePath });
	const SCookResult result = Cook(true);
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	CCookedRegistry cooked;
	ASSERT_TRUE(cooked.Mount(Output() / "Content", GetCurrentTarget()));
	const CRegistryCatalog dev(*Registry);
	EXPECT_EQ(dev.ResolveAlias(IdOfGuid(RetiredGuid, MakeRowId("Heavy"))), IdOfGuid(NeverAmmoGuid, MakeRowId("Heavy")));
	EXPECT_FALSE(cooked.ResolveAlias(IdOfGuid(RetiredGuid, MakeRowId("Heavy"))).IsValid());
	EXPECT_EQ(cooked.ResolveAlias(IdOfGuid(RetiredGuid, MakeRowId("Door"))), IdOfGuid(AmmoGuid, MakeRowId("Door")));
}

TEST_F(
	CookDataTest, ALiveRedirectWinsOverTheLedgersEntryForItsIdAndTheLastOfTheLedgersTwoWinsAsInDevSoNoHistoryStopsACook)
{
	// Gold was renamed Coin and then Money, and Silver took the key Coin: the ledger has Coin -> Gold for good, beside what the
	// table's pins say now. The same with a GUID: the sword absorbed one that the rifle's meta lists now. Alpha and Beta both
	// absorbed another, which neither lists any more: the ledger's later line, the greater id, wins. And an asset that was
	// consolidated once is there again, under its own id.
	Tree->WriteProjectRules(FString(ProjectRules) + "Safety: { IdLedger: true }\n");
	WriteDocument(
		"Data/Набої.frt", AmmoGuid,
		FString::Format(
			"$type: frt.DataTable\n$rowType: CookDataTest.Row\nRows:\n"
			"  Money: {{ $id: ${:016x}, Damage: 10 }}\n  Coin: {{ $id: ${:016x}, Damage: 20 }}\n",
			MakeRowId("Gold"), MakeRowId("Silver")).View());
	const FStringView item = "$type: CookDataTest.Item\nDisplayName: Річ\n";
	SAssetMeta meta;
	meta.Aliases.push_back(SGuid::Parse(RetiredGuid).value_or(SGuid {}));
	WriteDocument("Data/Меч.frt", SwordGuid, item);
	WriteDocument("Data/Гвинтівка.frt", RifleGuid, item, std::move(meta));
	WriteDocument("Data/Альфа.frt", AlphaGuid, item);
	WriteDocument("Data/Бета.frt", BetaGuid, item);
	WriteDocument("Data/Знову.frt", GammaGuid, item);
	WriteLedger({
		{ LedgerId(AmmoGuid, "Coin"), LedgerId(AmmoGuid, "Gold") },
		{ LedgerId(AmmoGuid, "Money"), LedgerId(AmmoGuid, "Gold") },
		{ LedgerId(AmmoGuid, "Coin"), LedgerId(AmmoGuid, "Silver") },
		{ LedgerId(RetiredGuid), LedgerId(SwordGuid) },
		{ LedgerId(RetiredGuid), LedgerId(RifleGuid) },
		{ LedgerId(NamelessGuid), LedgerId(BetaGuid) },
		{ LedgerId(NamelessGuid), LedgerId(AlphaGuid) },
		{ LedgerId(GammaGuid), LedgerId(SwordGuid) }
	});
	StartRegistry();
	MakeService();
	const SCookResult result = Cook(true);
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	CCookedRegistry cooked;
	ASSERT_TRUE(cooked.Mount(Output() / "Content", GetCurrentTarget()));
	const CRegistryCatalog dev(*Registry);
	const std::initializer_list<std::tuple<SAssetId, SAssetId, const char*>> expected = {
		{ LedgerId(AmmoGuid, "Coin"), LedgerId(AmmoGuid, "Silver"), "the row whose key it is now" },
		{ LedgerId(AmmoGuid, "Money"), LedgerId(AmmoGuid, "Gold"), "the row whose key it is now" },
		{ LedgerId(RetiredGuid), LedgerId(RifleGuid), "the asset whose meta lists it" },
		{ LedgerId(NamelessGuid), LedgerId(BetaGuid), "the ledger's last line" },
		{ LedgerId(GammaGuid), LedgerId(GammaGuid), "an asset's own id" }
	};
	for (const auto& [retired, now, why] : expected)
	{
		EXPECT_EQ(dev.ResolveAlias(MakeAssetId64(retired)), MakeAssetId64(now))
			<< FormatLedgerId(retired).CStr() << ": " << why;
		EXPECT_EQ(cooked.ResolveAlias(MakeAssetId64(retired)), MakeAssetId64(now))
			<< FormatLedgerId(retired).CStr() << ": " << why;
	}
}

TEST_F(CookDataTest, AnIdThatTwoMetasListIsACook002AndOneThatDevGivesToAnAssetThatDoesNotShipLeadsNowhere)
{
	const FStringView item = "$type: CookDataTest.Item\nDisplayName: Річ\n";
	const auto absorbing = [] (FStringView Guid)
	{
		SAssetMeta meta;
		meta.Aliases.push_back(SGuid::Parse(Guid).value_or(SGuid {}));
		return meta;
	};
	// Two assets that ship list one id: no answer of the package's could be dev's for both.
	WriteDocument("Data/Меч.frt", SwordGuid, item, absorbing(RetiredGuid));
	WriteDocument("Data/Гвинтівка.frt", RifleGuid, item, absorbing(RetiredGuid));
	StartRegistry();
	MakeService();
	const SCookResult refused = Cook(true);
	EXPECT_FALSE(refused.bSucceeded);
	ASSERT_EQ(CountCode(refused.Problems, Cook002), 1u) << DescribeProblems(refused.Problems).CStr();
	StopRegistry();

	// Nor may a meta list the id of an asset that is still there and ships.
	WriteDocument("Data/Меч.frt", SwordGuid, item, absorbing(RifleGuid));
	WriteDocument("Data/Гвинтівка.frt", RifleGuid, item);
	StartRegistry();
	MakeService();
	const SCookResult taken = Cook(true);
	EXPECT_FALSE(taken.bSucceeded);
	const SDiagnostic* const problem = FindProblem(taken.Problems, Cook002, "/Project/Data/Меч.frt", {});
	ASSERT_NE(problem, nullptr) << DescribeProblems(taken.Problems).CStr();
	EXPECT_EQ(problem->Message, FString::Format("the alias {} is the id of /Project/Data/Гвинтівка.frt", RifleGuid));
	StopRegistry();

	// Dev takes the first in the order of the files, which does not ship ("Альфа" by its rule): the package has no answer then,
	// never the other asset.
	Tree->WriteProjectRules(FString(ProjectRules) + "  - { Match: \"/Project/Data/Альфа.frt\", Cook: Never }\n");
	WriteDocument("Data/Меч.frt", SwordGuid, item);
	WriteDocument("Data/Гвинтівка.frt", RifleGuid, item, absorbing(RetiredGuid));
	WriteDocument("Data/Альфа.frt", AlphaGuid, item, absorbing(RetiredGuid));
	StartRegistry();
	MakeService();
	const SCookResult result = Cook(true);
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	CCookedRegistry cooked;
	ASSERT_TRUE(cooked.Mount(Output() / "Content", GetCurrentTarget()));
	const CRegistryCatalog dev(*Registry);
	EXPECT_EQ(dev.ResolveAlias(IdOfGuid(RetiredGuid)), IdOfGuid(AlphaGuid));
	EXPECT_FALSE(cooked.Find(IdOfGuid(AlphaGuid)).has_value());
	EXPECT_FALSE(cooked.ResolveAlias(IdOfGuid(RetiredGuid)).IsValid());
}

TEST_F(CookDataTest, BundleMembersThatNameNoAssetFailTheCookWithACook001AndALineForEachTheyName)
{
	const test::CScopedTestTypes pack({ test::TypeDescOf<SPack>() }, "Core-Test.CookDataPack");
	ASSERT_TRUE(pack.IsRegistered());
	WriteDocument(
		"Data/Набір.frt", SwordGuid,
		FString::Format(
			"$type: CookDataTest.Pack\nFirst: /Project/Data/Немає.frt\nSecond: /Project/Data/Зник.frt\n"
			"Again: /Project/Data/Немає.frt\nOther: {{ $asset: {} }}\n",
			NeverGuid).View());
	StartRegistry();
	MakeService();
	SCookResult result;
	std::vector<FString> said;
	{
		const test::CLogCapture capture;
		result = Cook(true);
		for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
		{
			if (entry.Text.Contains(" leaves out "))
			{
				said.push_back(entry.Text);
			}
		}
	}
	std::sort(said.begin(), said.end());
	EXPECT_EQ(
		said,
		(std::vector<FString> {
			"the cook of /Project/Data/Набір.frt: bundle Extras leaves out /Project/Data/Зник.frt, which names no asset",
			"the cook of /Project/Data/Набір.frt: bundle Extras leaves out /Project/Data/Немає.frt, which names no asset",
			FString::Format(
				"the cook of /Project/Data/Набір.frt: bundle Others leaves out {}, which names no asset", NeverGuid)
		}));
	EXPECT_FALSE(result.bSucceeded);
	EXPECT_EQ(CountCode(result.Problems, Cook001), 3u) << DescribeProblems(result.Problems).CStr();
	for (const FStringView field : { FStringView("First"), FStringView("Second"), FStringView("Other") })
	{
		const SDiagnostic* const problem = FindProblem(result.Problems, Cook001, "/Project/Data/Набір.frt", field);
		ASSERT_NE(problem, nullptr) << FString(field).CStr() << DescribeProblems(result.Problems).CStr();
		EXPECT_TRUE(problem->Message.Contains("resolves to nothing")) << problem->Message.CStr();
	}
}

TEST_F(CookDataTest, ATableWithNoRowsKeepsItsRowTypeInTheCookWhileItLoadsOnceLoadedAndWhenItsChunkIsGone)
{
	FRT_TEST_MEMORY_POOL();
	WriteDocument("Data/Порожня.frt", AmmoGuid, "$type: frt.DataTable\n$rowType: CookDataTest.Row\nRows: { }\n");
	StartRegistry();
	MakeService();
	const SCookResult result = Cook();
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	CCookedRegistry cooked;
	ASSERT_TRUE(cooked.Mount(Output() / "Content", GetCurrentTarget()));

	const SAssetId64 tableId = IdOfGuid(AmmoGuid);
	const reflect::TypeId rowType = reflect::CTypeRegistry::Get().Find("CookDataTest.Row").Type;
	const std::optional<SCatalogEntry> entry = cooked.Find(tableId);
	ASSERT_TRUE(entry.has_value());
	EXPECT_EQ(entry->RowType, rowType);
	ASSERT_NE(cooked.GetView(), nullptr);
	const SCatalogView& view = *cooked.GetView();
	ASSERT_EQ(view.Rows.size(), 1u);
	EXPECT_EQ(view.Rows[0].Owner, tableId);
	EXPECT_EQ(view.Rows[0].Type, rowType);
	EXPECT_TRUE(view.Rows[0].Ids.empty());

	// The table as a game reads it: a handle of another row type than the slot's is an empty one (an assert in Debug).
	const auto expectEmptyTable = [rowType] (HAsset Slot, const char* When)
	{
		const TAssetPtr<TDataTable<SRow>> table = TAssetPtr<TDataTable<SRow>>::FromSlot(Slot);
		ASSERT_TRUE(table.IsValid()) << When;
		ASSERT_NE(table.Get(), nullptr) << When;
		EXPECT_EQ(table->GetRowTypeId(), rowType) << When;
		EXPECT_EQ(table->GetCount(), 0u) << When;
		EXPECT_TRUE(table->GetRows().empty()) << When;
		EXPECT_EQ(table->Find("Pistol"), nullptr) << When;
	};
	(void)ReleaseTablePlaceholders(false);
	// Loads the table from the cook's folder, as a package does.
	const auto load = [&] (EAssetState Expected)
	{
		CLooseChunkSource source(cooked, Output() / "Content");
		const std::unique_ptr<platform::IIoBackend> backend = platform::CreateBlockingIoBackend();
		CIoDispatcher dispatcher(*backend, source, *Pool, &Heap);
		CSlotTable slots { 64u };
		slots.StartUp();
		{
			SStreamableDesc desc;
			desc.Catalog = &cooked;
			desc.Dispatcher = &dispatcher;
			desc.WorkerPool = Pool.get();
			desc.Heap = &Heap;
			CStreamableManager manager(desc);
			SetDataTypesPool(&GetCpuDataPool(manager));   // as the asset stage does
			{
				const SAssetId64 ids[] = { tableId };
				const CStreamableHandle handle = manager.Request(ids);
				ASSERT_TRUE(handle.GetSlot().IsValid());
				EXPECT_FALSE(slots.GetState(handle.GetSlot()) == Expected) << "it is still to be loaded";
				expectEmptyTable(handle.GetSlot(), "while it loads");
				const SLoadingPhaseScope phase = manager.BeginLoadingPhase("the table");
				(void)manager.LoadNowSlot(tableId);
				EXPECT_EQ(slots.GetState(handle.GetSlot()), Expected);
				expectEmptyTable(handle.GetSlot(), Expected == EAssetState::Ready ? "loaded" : "with no chunk");
			}
			(void)test::CStreamableTestAccess::Engine(manager).UnloadAll();
			dispatcher.DrainForBarrier();
			(void)dispatcher.DrainCompletions([] (SIoGroupResult&) {});
			Pool->CancelAllAndDrain();
		}
		(void)dispatcher.DrainCompletions([] (SIoGroupResult&) {});
		SetDataTypesPool(nullptr);
		EXPECT_EQ(slots.ShutDown(), 0u) << "a slot is left";
	};
	load(EAssetState::Ready);
	std::error_code ec;
	EXPECT_GT(std::filesystem::remove_all(Output() / "Content" / "Chunks", ec), 0u) << ec.value();
	load(EAssetState::Failed);
	(void)ReleaseTablePlaceholders(false);
}


// ---------------- Through AssetTool ----------------


namespace
{
#if !FRT_MONOLITHIC && FRT_WITH_DEV_TOOLS
// AssetTool beside this executable, named as the build names it: Core-Test-<config>.exe runs AssetTool-<config>.exe.
std::filesystem::path GetAssetToolPath ()
{
	const FString stem = FString::FromPath(platform::GetExecutablePath().stem());
	constexpr FStringLiteral prefix = "Core-Test";
	const FString suffix(stem.View().RightChop(stem.StartsWith(prefix) ? prefix.Len() : stem.Len()));
	return platform::GetExecutablePath().parent_path() / ("AssetTool" + suffix + ".exe").ToPath();
}


// Dir removed however the test ends.
class CScopedDirectory
{
public:
	explicit CScopedDirectory (std::filesystem::path InDir)
		: Dir(std::move(InDir))
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
	}

	~CScopedDirectory ()
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
	}

	CScopedDirectory (const CScopedDirectory&) = delete;
	CScopedDirectory& operator= (const CScopedDirectory&) = delete;

private:
	std::filesystem::path Dir;
};


FString JsonText (const reflect::CDataTree& Tree, FStringView Path)
{
	return FString(Tree.Find(Path).AsText().value_or(FStringView()));
}


// The cook verb's --json output: its "problem" lines (code, subject) and its "cook" line's succeeded and problems.
struct SCookVerbOutput
{
	std::vector<std::pair<FString, FString>> Problems;
	std::optional<bool> bSucceeded;
	std::optional<int64> CookProblems;
};


SCookVerbOutput ParseCookVerbOutput (FStringView Output)
{
	SCookVerbOutput out;
	for (const FStringView line : Output.Lines())
	{
		if (line.TrimStartAndEnd().IsEmpty())
		{
			continue;
		}
		reflect::CDataTree json;
		SDiagnostic error;
		if (!reflect::ParseJson(line, json, &error))
		{
			ADD_FAILURE() << error.Message.CStr() << ": " << FString(line).CStr();
			continue;
		}
		if (JsonText(json, "kind") == "problem")
		{
			out.Problems.emplace_back(JsonText(json, "code"), JsonText(json, "subject"));
		}
		else if (JsonText(json, "kind") == "cook")
		{
			out.bSucceeded = json.Find("succeeded").AsBool();
			out.CookProblems = json.Find("problems").AsInt64();
		}
	}
	return out;
}
#endif
}


// One AssetTool launch: it scans /Engine and, going on past the problems, builds the engine's four fonts into its empty
// DDC. The first-failure-ends-it half is the in-process test's (the verb's exit code comes from the same result).
TEST(CookDataVerbTest, ACookWithADataErrorAndAValidatorErrorExitsOneMovesNothingIntoPlaceAndKeepGoingListsBoth)
{
#if FRT_MONOLITHIC || !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "Release builds no AssetTool, and Core-TestGame exists in Debug and Development only";
#else
	using namespace frt::test_game;
	const std::filesystem::path module = GetModuleFile(GetTestBinariesDir(), ModuleName);
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::is_regular_file(module, ec))
		<< FString::FromPath(module).CStr() << " is not built: build Core-TestGame";
	const std::filesystem::path assetTool = GetAssetToolPath();
	ASSERT_TRUE(std::filesystem::is_regular_file(assetTool, ec)) << FString::FromPath(assetTool).CStr();
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Кук даних AssetTool 数据 {}", platform::GetCurrentProcessId()).ToPath();
	const CScopedDirectory scratch(dir);
	const test::CScopedEnvironment userData("FRT_USER_DATA_DIR", FString::FromPath(dir / "UserData").View());
	const test::CScopedEnvironment ddc("FRT_DDC_DIR", FString::FromPath(dir / FStringView("Кеш DDC").ToPath()).View());

	// The project: its module (a copy of Core-TestGame named TestGame, where CGameModule::Load finds it) and its content,
	// each document with its meta. Ґаджет's Charges cannot hold its text (DATA009, Analyze: Core-TestGame has no
	// Required field); Alpha and Gamma share Sword (DATA010).
	const std::filesystem::path project = dir / FStringView("Гра 游戏").ToPath();
	constexpr FStringLiteral moduleName = "TestGame";
	const std::filesystem::path binaries = project / "Binaries" / GetTestBinariesDir().filename();
	ASSERT_TRUE(std::filesystem::create_directories(binaries, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
	std::filesystem::copy_file(
		module, GetModuleFile(binaries, moduleName), std::filesystem::copy_options::overwrite_existing, ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	const std::filesystem::path projectFile = project / "Game.frtproject";
	ASSERT_TRUE(platform::WriteFileText(
		projectFile,
		FString::Format(
			"[Project]\nName=Game\nModule={}\nEngine={}\n", moduleName, FString::FromPath(paths::GetEngineDir()))));
	test::meta::WriteCurrentMigrations(project);
	constexpr FStringLiteral documents[][3] = {
		{ "Data/Ґаджет.frt", "$type: TestGame.Gadget\nCharges: багато\n", "d6b1000fa1b24c3d8e4f5a6b7c8d9e0f" },
		{ "Named/Alpha.frt", "$type: Test.Named\nDisplayName: Sword\n", AlphaGuid },
		{ "Named/Beta.frt", "$type: Test.Named\nDisplayName: Axe\n", BetaGuid },
		{ "Named/Gamma.frt", "$type: Test.Named\nDisplayName: Sword\n", GammaGuid },
	};
	for (const auto& [relative, text, guid] : documents)
	{
		const std::filesystem::path file = project / "Content" / relative.View().ToPath();
		std::filesystem::create_directories(file.parent_path(), ec);
		ASSERT_TRUE(platform::WriteFileText(file, text));
		ASSERT_TRUE(
			platform::WriteFileText(WithSuffix(file, ".meta"), FString::Format("FormatVersion: 1\nGuid: {}\n", guid)));
	}
	const std::filesystem::path cooked = GetCookedDir(project, GetCurrentTarget());
	WriteLastGood(cooked);
	const auto run = [&] (std::initializer_list<FStringView> Verb)
	{
		std::vector<FString> arguments { "-Project=" + FString::FromPath(projectFile) };
		for (const FStringView word : Verb)
		{
			arguments.emplace_back(word);
		}
		return test::RunProcess(assetTool, arguments, project, std::chrono::seconds(120));
	};
	const auto codes = [] (const SCookVerbOutput& Output)
	{
		std::vector<FString> out;
		for (const auto& [code, subject] : Output.Problems)
		{
			out.push_back(FString::Format("{} {}", code, subject));
		}
		return out;
	};
	const FString gadget = "DATA009 /Project/Data/Ґаджет.frt";
	const FString alpha = "DATA010 /Project/Named/Alpha.frt";

	const test::SProcessResult all = run({ "cook", "--keep-going", "--json" });
	EXPECT_EQ(all.ExitCode, 1) << all.Output.CStr() << all.Errors.CStr();
	const SCookVerbOutput allOutput = ParseCookVerbOutput(all.Output.View());
	EXPECT_EQ(allOutput.bSucceeded, std::optional<bool>(false)) << all.Output.CStr();
	// Both, and the failed build of Ґаджет: the DataAsset builder refuses the text its field cannot hold (DATA001's empty
	// Required string, in-process above, builds).
	EXPECT_EQ(allOutput.CookProblems, std::optional<int64>(3)) << all.Output.CStr();
	const std::vector<FString> allCodes = codes(allOutput);
	EXPECT_NE(std::find(allCodes.begin(), allCodes.end(), gadget), allCodes.end()) << all.Output.CStr();
	EXPECT_NE(std::find(allCodes.begin(), allCodes.end(), alpha), allCodes.end())
		<< "Core-TestGame's validator ran in the cook: " << all.Output.CStr();
	EXPECT_NE(std::find(allCodes.begin(), allCodes.end(), FString("BUILD001 /Project/Data/Ґаджет.frt")), allCodes.end())
		<< "its failed build, BUILD001 (M7, stage-1 orchestrator decision 3): " << all.Output.CStr();
	EXPECT_TRUE(all.Output.Contains("its build failed")) << all.Output.CStr();
	EXPECT_TRUE(HoldsOnlyTheLastGoodCook(cooked)) << "nothing moved out of <Target>.tmp";
#endif
}
