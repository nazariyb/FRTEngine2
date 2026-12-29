// The writers of `.frt` documents (design §4.3, §4.6, §6.6; M5 decision 15, piece N5b), in-process through a real registry
// with a lifecycle of its own and the recording provider, as AssetTool opens one: `resave --type` brings a type's
// documents to its current version and names (upgraders, FormerTypeNames, FormerNames) and writes only those whose
// canonical bytes change, so a second run writes nothing and checks nothing out; a newer build's document (TYPE005) is
// never rewritten; `resave --redirected` rewrites what is:redirected lists; --drop-unknown removes an unknown key from
// every object of its type and refuses a field the type has and every `$`-key; resave reads assets only (never a `.frt`
// the rules exclude) and leaves a document (or a table) of a type (row type) not registered here as it is, TYPE001 info;
// a rewrite past the op journal's step limit is refused alone and never takes the rest of its op (or the dedupe's metas)
// down with it; once an op is left unfinished in the journal, the writer's later ops are not run; the dedupe rewrites a
// `.frt` loser's `$asset` with its batch's map, in the op that re-GUIDs its meta, and leaves the winner as it is;
// REF002's pin is a fix-it of the problems panel and ApplyRepairs writes `$id` into the row so the references resolve again,
// several pins of one table go in as one op (a row that cannot take its pin refused alone), and a limited run that names
// nothing collects none; validate reports one TYPE001 info instead of the documents it cannot check without the game
// module, META010 for a ledger behind its redirects, a table meta's SubAssets.Renamed written without `row:`, and the
// registry's REF003 also after a snapshot load. This file's types are registered per test (CScopedTestTypes, every
// configuration). Trees hold at most eight files, but for the unfinished-op test (MaxResaveSteps + 1 documents, the
// fewest that make two ops) and one document past 16 MiB (the journal's step limit; written once, parsed three times, not
// in Debug).
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

#include "../Rules/RulesTestUtils.h"
#include "Assets/Vcs/RecordingVcsProvider.h"
#include "MigrationsTestUtils.h"
#include "Reflect/ScopedTestTypes.h"
#include "TestCommon.h"

#include "Assets/Registry/TypeNames.h"
#include "BuildConfig.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/DocumentWriters.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/MetaVerbs.h"
#include "Assets/Meta/ProblemList.h"
#include "Assets/Meta/ReferenceRewriter.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/DocumentIO.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using frt::test::CRecordingVcsProvider;


namespace writertest
{
// A data asset at version 2, renamed from WriterTest.OldCrate: version 1 called Slots "Count", and Label was "OldLabel".
struct SCrate
{
	int32 Slots = 4;
	FString Label;
	float Weight = 1.5f;
	assets::TSoftAssetRef<SCrate> Next;
};


struct SLootRow
{
	int32 Gold = 1;
	FString Name;
};


// A data asset with a row reference (REF002's referrer) and one of the wrong type (REF003).
struct SChest
{
	assets::TSoftRowRef<SLootRow> Loot;
	assets::TSoftAssetRef<SCrate> Crate;
};


bool UpgradeCrateV1 (reflect::SUpgradeContext& /*Context*/, reflect::SDataNodeRef Crate)
{
	if (!Crate.Has("Count"))
	{
		return true;
	}
	const int64 count = Crate.GetInt64("Count", 4);
	(void)Crate.Remove("Count");
	return Crate.SetInt64("Slots", count);
}
}


FRT_DECLARE_TYPE(writertest::SCrate, "WriterTest.Crate");
FRT_DECLARE_TYPE(writertest::SLootRow, "WriterTest.LootRow");
FRT_DECLARE_TYPE(writertest::SChest, "WriterTest.Chest");

FRT_REFLECT_STRUCT(
	writertest::SCrate,
	meta::DataAsset,
	meta::Version(2),
	meta::Upgrade(1, &writertest::UpgradeCrateV1),
	meta::FormerTypeNames("WriterTest.OldCrate"))
	FRT_FIELD(Slots)
	FRT_FIELD(Label, meta::FormerNames("OldLabel"))
	FRT_FIELD(Weight)
	FRT_FIELD(Next)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(writertest::SLootRow, meta::TableRow)
	FRT_FIELD(Gold)
	FRT_FIELD(Name)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(writertest::SChest, meta::DataAsset)
	FRT_FIELD(Loot)
	FRT_FIELD(Crate)
FRT_REFLECT_END()


namespace
{
constexpr FStringLiteral GuidA = "5d1e7a3b9c0f42d68e1a2b3c4d5e6f70";
constexpr FStringLiteral GuidB = "3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1b";
constexpr FStringLiteral GuidLoot = "6a1e7a3b9c0f42d68e1a2b3c4d5e6f71";
constexpr FStringLiteral GuidChest = "7a1e7a3b9c0f42d68e1a2b3c4d5e6f72";

FString MetaText (FStringView Guid, FStringView Rest = {})
{
	return FString::Format("FormatVersion: 1\nGuid: {}\n{}", Guid, Rest);
}

FString P (FStringView Relative)
{
	return FString::Format("/Project/{}", Relative);
}


class CWriterTree : public test::rules::CRulesTree
{
public:
	explicit CWriterTree (FStringView Name, FStringView Rules = "FormatVersion: 1\n")
		: CRulesTree(Name)
	{
		WriteEngineRules("FormatVersion: 1\n");
		WriteProjectRules(Rules);
		test::rules::WriteFile(
			Tree.ProjectDir() / "Schemas" / "Migrations.yml", test::meta::GetCurrentMigrationsText());
	}

	[[nodiscard]] std::filesystem::path Abs (FStringView Relative) const
	{
		return Tree.ProjectContent() / Relative.ToPath();
	}

	// A document and its meta (the meta's GUID is the document's identity).
	void WriteDocument (FStringView Relative, FStringView Text, FStringView Guid) const
	{
		WriteProjectContent(Relative, Text);
		WriteProjectContent(GetMetaPath(Relative), MetaText(Guid));
	}

	[[nodiscard]] FString Read (FStringView Relative) const
	{
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(Abs(Relative));
		return bytes.has_value()
			? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
			: FString();
	}

	[[nodiscard]] SGuid MetaGuid (FStringView Relative) const
	{
		SMetaParseResult parsed;
		ParseMeta(Read(GetMetaPath(Relative)), parsed);
		return parsed.State == EMetaParseState::Ok ? parsed.Meta.Guid : SGuid {};
	}

	[[nodiscard]] FString Vcs (FStringView Relative) const { return FString::FromPath(Abs(Relative).make_preferred()); }
};


/**
 * The registry a writing verb opens in AssetTool: a lifecycle of its own with the recording provider on /Project, no live
 * ticks, a writer that repairs (unless bReport), snapshots as asked.
 */
class CWriterRig
{
public:
	explicit CWriterRig (const CWriterTree& InTree, bool bReport = false, bool bSnapshots = false)
		: Tree(InTree)
		, Pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u, .Name = FString("Document Writers Test") })
	{
		Lifecycle.Providers = { { ProjectMountId, &Vcs } };
		Lifecycle.ProjectSalt = FString("Писар");
		Lifecycle.bRepairs = !bReport;
		Desc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
		Desc.Pool = &Pool;
		Desc.bWriter = !bReport || bSnapshots;
		Desc.bLoadSnapshots = bSnapshots;
		Desc.bSnapshotAtShutDown = bSnapshots;
		Desc.Lifecycle = &Lifecycle;
		Registry = std::make_unique<CAssetRegistry>(Desc);
		Registry->Start();
		bOpened = Registry->WaitForInitialScan(60.0);
	}

	~CWriterRig () { Registry->ShutDown(); }

	[[nodiscard]] CAssetRepairs& Repairs () { return *Registry->GetRepairs(); }
	[[nodiscard]] const CRegistryView& View () const { return Registry->Live(); }

	[[nodiscard]] std::vector<SDiagnostic> Validate (FStringView MissingGameModule = {})
	{
		SRepairOptions repair;
		repair.Paths = { FString("/Project") };
		(void)Repairs().RunNow(repair);
		SValidateOptions options;
		options.Mounts = Desc.Mounts.get();
		options.Rules = &Registry->GetRules();
		options.Scope = { ProjectMountId };
		options.Providers = Lifecycle.Providers;
		options.MissingGameModule = FString(MissingGameModule);
		std::vector<SDiagnostic> problems;
		RunValidation(View(), options, problems);
		return problems;
	}

	// The write calls the provider saw that name File (CheckOut, Add, Move, Delete).
	[[nodiscard]] uint32 CountWrites (const FString& File) const
	{
		uint32 count = 0u;
		for (const CRecordingVcsProvider::SCall& call : Vcs.GetWriteCalls())
		{
			count += static_cast<uint32>(std::count(call.Files.begin(), call.Files.end(), File));
		}
		return count;
	}

	const CWriterTree& Tree;
	jobs::CWorkerPool Pool;
	CRecordingVcsProvider Vcs;
	SLifecycleDesc Lifecycle;
	SAssetRegistryDesc Desc;
	std::unique_ptr<CAssetRegistry> Registry;
	bool bOpened = false;
};


const SDiagnostic* Find (std::span<const SDiagnostic> Problems, uint32 Code, FStringView Subject)
{
	const auto found = std::find_if(
		Problems.begin(), Problems.end(),
		[&] (const SDiagnostic& Problem) { return Problem.Code == Code && Problem.Subject == Subject; });
	return found != Problems.end() ? &*found : nullptr;
}

FString Describe (std::span<const SDiagnostic> Problems)
{
	return test::rules::DescribeDiagnostics(Problems);
}

std::vector<SDiagnostic> ProblemsAt (const CRegistryView& View, FStringView Subject, uint32 Code)
{
	std::vector<SDiagnostic> found;
	View.ForEachDiagnosticAt(Subject, [&] (EProblemSource, const SDiagnostic& Diagnostic)
	{
		if (Diagnostic.Code == Code)
		{
			found.push_back(Diagnostic);
		}
	});
	return found;
}

// Text as EmitDocument writes it for Type: what a canonical document holds.
FString Canonical (FStringView Text, reflect::TypeId Type)
{
	reflect::CDataTree tree;
	FString out;
	EXPECT_TRUE(reflect::ParseYaml(Text, tree));
	EXPECT_TRUE(reflect::EmitDocument(tree, Type, out));
	return out;
}

const MountId ProjectMounts[] = { ProjectMountId };
}


// ---------------- resave --type / --redirected / --drop-unknown ----------------

TEST(DocumentWriters, ResaveTypeUpgradesAndRenamesAndWritesOnlyDocumentsWhoseCanonicalBytesChange)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<writertest::SCrate>(), test::TypeDescOf<writertest::SLootRow>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId crate = test::CScopedTestTypes::Find<writertest::SCrate>();
	CWriterTree tree("Перезапис документів");
	const FString old = "$type: WriterTest.OldCrate\nOldLabel: старий\nCount: 7\n";
	const FString canonical = Canonical("$type: WriterTest.Crate\n$version: 2\nSlots: 3\nLabel: готовий\n", crate);
	const FString newer = "$type: WriterTest.Crate\n$version: 9\nSlots: 1\nShiny: true\n";
	const FString loot = "$type: frt.DataTable\n$rowType: WriterTest.LootRow\nRows:\n  Coins: { Gold: 3 }\n";
	tree.WriteDocument("Data/Old.frt", old, GuidA);
	tree.WriteDocument("Data/Canonical.frt", canonical, GuidB);
	tree.WriteDocument("Data/Newer.frt", newer, GuidChest);
	tree.WriteDocument("Data/Loot.frt", loot, GuidLoot);
	tree.WriteProjectContent("Data/Ghost.frt", "$type: Nope.Ghost\nBoo: 1\n");
	// A table whose $rowType a person wrote after a field: its header ends before $rowType (DocumentHeader.h).
	const FString late = "$type: frt.DataTable\nRows:\n  Coins: { Gold: 4 }\n$rowType: WriterTest.LootRow\n";
	tree.WriteDocument("Data/Late.frt", late, "8a1e7a3b9c0f42d68e1a2b3c4d5e6f73");
	CWriterRig rig(tree);
	ASSERT_TRUE(rig.bOpened);

	SResaveDocumentsOptions options;
	options.Selection = EResaveSelection::Type;
	options.Type = crate;
	SResaveDocumentsResult planned;
	const std::vector<SAssetOp> ops =
		PlanResaveDocuments(*rig.Repairs().GetWriterOf(ProjectMountId), rig.View(), ProjectMounts, options, planned);
	ASSERT_EQ(ops.size(), 1u);
	EXPECT_EQ(ops[0].Verb, "resave-documents");
	EXPECT_EQ(planned.Rewritten, std::vector<FString> { P("Data/Old.frt") });
	EXPECT_EQ(planned.Newer, std::vector<FString> { P("Data/Newer.frt") })
		<< "TYPE005: a newer build's document is never rewritten";
	EXPECT_EQ(planned.Canonical, 1u);
	EXPECT_TRUE(planned.Skipped.empty()) << Describe(planned.Skipped).CStr()
		<< "the table and the unknown type are no WriterTest.Crate";

	const SResaveDocumentsResult result = ResaveDocuments(*rig.Registry, ProjectMounts, options);
	EXPECT_TRUE(result.Problems.empty()) << Describe(result.Problems).CStr();
	EXPECT_EQ(result.Rewritten, std::vector<FString> { P("Data/Old.frt") });
	const FString upgraded = tree.Read("Data/Old.frt");
	EXPECT_EQ(upgraded, Canonical("$type: WriterTest.Crate\n$version: 2\nSlots: 7\nLabel: старий\n", crate))
		<< upgraded.CStr();
	EXPECT_EQ(tree.Read("Data/Canonical.frt"), canonical);
	EXPECT_EQ(tree.Read("Data/Newer.frt"), newer);
	EXPECT_EQ(tree.Read("Data/Loot.frt"), loot);
	EXPECT_EQ(rig.CountWrites(tree.Vcs("Data/Old.frt")), 1u) << "checked out once";
	EXPECT_EQ(rig.CountWrites(tree.Vcs("Data/Canonical.frt")), 0u) << "a canonical document is not checked out";
	EXPECT_EQ(rig.CountWrites(tree.Vcs("Data/Newer.frt")), 0u);

	// The record was read again: it is no longer read through a redirect.
	SAssetData data;
	ASSERT_TRUE(rig.View().GetRecord(rig.View().FindByPath(P("Data/Old.frt")).value_or(SRecordId {}), data));
	EXPECT_FALSE(HasAnyFlags(data.Flags, ERecordFlags::LoadedThroughRedirect));
	STagValue slots;
	ASSERT_TRUE(rig.View().GetTag(data.Record, "Slots", slots));
	EXPECT_EQ(slots.AsInt64(), 7);

	// A second run writes nothing at all.
	const size_t callsBefore = rig.Vcs.GetWriteCalls().size();
	const SResaveDocumentsResult again = ResaveDocuments(*rig.Registry, ProjectMounts, options);
	EXPECT_TRUE(again.Rewritten.empty());
	EXPECT_EQ(again.Canonical, 2u);
	EXPECT_EQ(rig.Vcs.GetWriteCalls().size(), callsBefore) << "no CheckOut on a second run";

	// The type of a whole table: frt.DataTable resaves every table; a row type its tables.
	SResaveDocumentsOptions tables;
	tables.Type = reflect::core_types::Get().DataTable;
	SResaveDocumentsResult tablePlan;
	(void)PlanResaveDocuments(*rig.Repairs().GetWriterOf(ProjectMountId), rig.View(), ProjectMounts, tables, tablePlan);
	EXPECT_EQ(tablePlan.Rewritten.size() + tablePlan.Canonical, 2u);

	// --type=<row type> finds the table whose $rowType comes after a field too (the header cannot say), and moves it first.
	SResaveDocumentsOptions rows;
	rows.Type = test::CScopedTestTypes::Find<writertest::SLootRow>();
	const SResaveDocumentsResult rowResult = ResaveDocuments(*rig.Registry, ProjectMounts, rows);
	EXPECT_TRUE(rowResult.Problems.empty()) << Describe(rowResult.Problems).CStr();
	EXPECT_EQ(rowResult.Rewritten, (std::vector<FString> { P("Data/Late.frt"), P("Data/Loot.frt") }))
		<< "Loot.frt's rows are flow maps";
	EXPECT_TRUE(tree.Read("Data/Late.frt").StartsWith("$type: frt.DataTable\n$rowType: WriterTest.LootRow\n"))
		<< tree.Read("Data/Late.frt").CStr();
}

// Who opens a document to edit it, or has it written again, hears of the merge and not of the parser's trouble with it.
TEST(DocumentWriters, ADocumentInTheMiddleOfAMergeIsNamedAsSuch)
{
	const test::CScopedTestTypes types { test::TypeDescOf<writertest::SCrate>() };
	ASSERT_TRUE(types.IsRegistered());
	CWriterTree tree("Злиття документа");
	tree.WriteDocument(
		"Data/Скриня.frt",
		"$type: WriterTest.Crate\n$version: 2\n<<<<<<< HEAD\nSlots: 3\n=======\nSlots: 4\n>>>>>>> гілка\n", GuidA);
	CWriterRig rig(tree);
	ASSERT_TRUE(rig.bOpened);
	SDocumentRead read;
	SDiagnostic problem;
	ASSERT_FALSE(ReadDocumentForWrite(rig.Registry->GetMounts(), P("Data/Скриня.frt"), read, &problem));
	EXPECT_EQ(problem.Message, "/Project/Data/Скриня.frt has merge conflicts (line 3)");
	EXPECT_EQ(problem.Line, 3u);
	EXPECT_EQ(problem.Subject, P("Data/Скриня.frt"));
}

TEST(DocumentWriters, ResaveRedirectedRewritesWhatIsRedirectedListsAndDropUnknownRemovesOnlyUnknownKeys)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<writertest::SCrate>(), test::TypeDescOf<writertest::SLootRow>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId crate = test::CScopedTestTypes::Find<writertest::SCrate>();
	CWriterTree tree("Перенаправлені");
	tree.WriteDocument("Data/Old.frt", "$type: WriterTest.OldCrate\n$version: 2\nSlots: 2\nGone: 1\n", GuidA);
	const FString plain = "$type: WriterTest.Crate\n$version: 2\nSlots: 5\nGone: 2\n";
	tree.WriteDocument("Data/Plain.frt", plain, GuidB);
	tree.WriteDocument(
		"Data/Loot.frt",
		"$type: frt.DataTable\n$rowType: WriterTest.LootRow\nDefaults: { Gold: 2, Stale: x }\nRows:\n"
		"  Coins: { Gold: 3, Stale: y }\n  Gems: { Name: gem }\n",
		GuidLoot);
	CWriterRig rig(tree);
	ASSERT_TRUE(rig.bOpened);

	// --drop-unknown takes Type.Field, the field being one the type no longer has.
	std::vector<SDropUnknownField> drops;
	FString error;
	EXPECT_FALSE(ParseDropUnknownFields("WriterTest.Crate.Slots", drops, error));
	EXPECT_TRUE(error.Contains("is a field of WriterTest.Crate")) << error.CStr();
	EXPECT_FALSE(ParseDropUnknownFields("Nope.Ghost.Boo", drops, error));
	EXPECT_FALSE(ParseDropUnknownFields("Crate", drops, error));
	// A `$`-key is the document's own (a row's pin among them), never an unknown field: refused in a table's type as in
	// a data asset's, so that one option means one thing in both shapes.
	EXPECT_FALSE(ParseDropUnknownFields("WriterTest.LootRow.$id", drops, error));
	EXPECT_TRUE(error.Contains("$-key")) << error.CStr();
	EXPECT_FALSE(ParseDropUnknownFields("WriterTest.Crate.$note", drops, error));
	EXPECT_TRUE(drops.empty());
	drops.clear();
	ASSERT_TRUE(ParseDropUnknownFields("Crate.Gone, WriterTest.LootRow.Stale", drops, error))
		<< error.CStr() << " (a unique short name resolves)";
	ASSERT_EQ(drops.size(), 2u);
	EXPECT_EQ(drops[0].Type, crate);

	SResaveDocumentsOptions options;
	options.Selection = EResaveSelection::Redirected;
	options.DropUnknown = drops;
	const SResaveDocumentsResult result = ResaveDocuments(*rig.Registry, ProjectMounts, options);
	EXPECT_TRUE(result.Problems.empty()) << Describe(result.Problems).CStr();
	EXPECT_EQ(result.Rewritten, std::vector<FString> { P("Data/Old.frt") })
		<< "only the record read through a former type name";
	EXPECT_EQ(result.Dropped, 1u);
	EXPECT_EQ(tree.Read("Data/Old.frt"), Canonical("$type: WriterTest.Crate\n$version: 2\nSlots: 2\n", crate));
	EXPECT_EQ(tree.Read("Data/Plain.frt"), plain) << "not redirected: not selected";

	// --type with the same drops: the table's Defaults and rows lose Stale, the plain crate its Gone.
	options.Selection = EResaveSelection::Type;
	options.Type = test::CScopedTestTypes::Find<writertest::SLootRow>();
	const SResaveDocumentsResult rows = ResaveDocuments(*rig.Registry, ProjectMounts, options);
	EXPECT_EQ(rows.Rewritten, std::vector<FString> { P("Data/Loot.frt") });
	EXPECT_EQ(rows.Dropped, 2u);
	const FString loot = tree.Read("Data/Loot.frt");
	EXPECT_FALSE(loot.Contains("Stale")) << loot.CStr();
	EXPECT_TRUE(loot.Contains("Gold: 3")) << loot.CStr();
	options.Type = crate;
	const SResaveDocumentsResult crates = ResaveDocuments(*rig.Registry, ProjectMounts, options);
	EXPECT_EQ(crates.Rewritten, std::vector<FString> { P("Data/Plain.frt") });
	EXPECT_FALSE(tree.Read("Data/Plain.frt").Contains("Gone"));
}

// A document whose type is not registered cannot be written canonically, nor a table whose row type is not: resave lists
// each as left alone (TYPE001, info) when it selects it - --redirected the document whose reference resolves through an
// alias, --type=frt.DataTable the table - and writes neither. (The dedupe still remaps a loser's `$asset` whatever its type,
// emitted without descriptors: DocumentWriters.h.)
TEST(DocumentWriters, ADocumentWhoseTypeIsNotRegisteredIsLeftAsItIs)
{
	CWriterTree tree("Невідомий тип");
	tree.WriteProjectContent("Data/Target.frt", "$type: Nope.Target\nA: 1\n");
	tree.WriteProjectContent("Data/Target.frt.meta", MetaText(GuidA, FString::Format("Aliases:\n  - {}\n", GuidB)));
	const FString ghost = FString::Format("Boo: {{ $asset: {} }}\n$type: Nope.Ghost\n", GuidB);
	tree.WriteDocument("Data/Ghost.frt", ghost, GuidChest);
	// Rows out of order and a `$rowVersion: 1`: what EmitDocument without the row type's descriptors would change.
	const FString table =
		"$type: frt.DataTable\n$rowType: Nope.Row\n$rowVersion: 1\nRows:\n  B: { X: 1 }\n  A: { X: 2 }\n";
	tree.WriteDocument("Data/Table.frt", table, GuidLoot);
	CWriterRig rig(tree);
	ASSERT_TRUE(rig.bOpened);
	FString error;
	EXPECT_EQ(ResolveDocumentTypeName("Nope.Ghost", error), reflect::InvalidTypeId);
	EXPECT_TRUE(error.Contains("no reflected type")) << error.CStr();

	SResaveDocumentsOptions options;
	options.Selection = EResaveSelection::Redirected;
	const SResaveDocumentsResult result = ResaveDocuments(*rig.Registry, ProjectMounts, options);
	EXPECT_TRUE(result.Rewritten.empty());
	EXPECT_TRUE(result.Problems.empty()) << Describe(result.Problems).CStr();
	const SDiagnostic* skipped = Find(result.Skipped, Type001, P("Data/Ghost.frt"));
	ASSERT_NE(skipped, nullptr) << "selected through its alias and left as it is: " << Describe(result.Skipped).CStr();
	EXPECT_EQ(skipped->Severity, ESeverity::Info);
	EXPECT_TRUE(skipped->Message.Contains("'Nope.Ghost' is not registered here")) << skipped->Message.CStr();
	EXPECT_EQ(tree.Read("Data/Ghost.frt"), ghost);

	SResaveDocumentsOptions tables;
	tables.Type = reflect::core_types::Get().DataTable;
	const SResaveDocumentsResult tableResult = ResaveDocuments(*rig.Registry, ProjectMounts, tables);
	EXPECT_TRUE(tableResult.Rewritten.empty())
		<< "a table of an unregistered row type is never re-emitted without its descriptors";
	const SDiagnostic* rowType = Find(tableResult.Skipped, Type001, P("Data/Table.frt"));
	ASSERT_NE(rowType, nullptr) << Describe(tableResult.Skipped).CStr();
	EXPECT_EQ(rowType->Severity, ESeverity::Info);
	EXPECT_TRUE(rowType->Message.Contains("$rowType 'Nope.Row' is not registered here")) << rowType->Message.CStr();
	EXPECT_EQ(tree.Read("Data/Table.frt"), table);
	EXPECT_EQ(rig.CountWrites(tree.Vcs("Data/Table.frt")), 0u);
}

// A type name a person types follows decision 28 (ResolveTypeName, one rule with the rule files): the dotted name and a
// former name in any case, a unique short name, and the candidates of an ambiguous one. How a writer writes a document is
// the importer's routing: a document whose `$type` is a row type is TYPE001 there, so resave leaves it as it is, and the
// dedupe's `$asset` remap writes it without any type's descriptors (its other bytes as read), never as a row.
TEST(DocumentWriters, TypeNamesResolveByDecision28AndADocumentTheImporterDoesNotRouteIsNeverWrittenAsTheTypeItNames)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<writertest::SCrate>(), test::TypeDescOf<writertest::SLootRow>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId crate = test::CScopedTestTypes::Find<writertest::SCrate>();
	const reflect::TypeId loot = test::CScopedTestTypes::Find<writertest::SLootRow>();
	FString error;
	EXPECT_EQ(ResolveDocumentTypeName("writertest.CRATE", error), crate) << error.CStr();
	EXPECT_EQ(ResolveDocumentTypeName("WriterTest.oldcrate", error), crate)
		<< "a former name, in another case: " << error.CStr();
	EXPECT_EQ(ResolveDocumentTypeName("lootrow", error), loot) << error.CStr();
	EXPECT_EQ(ResolveDocumentTypeName("Nope.Crate", error), reflect::InvalidTypeId);
	// The same rule without the candidates, for a caller per record (a rule's type, Rules' MatchesTypeRef): no allocation,
	// so it is noexcept.
	const auto anyType = [] (const reflect::STypeInfo&) { return true; };
	static_assert(noexcept(FindTypeByName(FStringView(), anyType)));
	bool bRedirect = false;
	EXPECT_EQ(FindTypeByName("writertest.CRATE", anyType, &bRedirect), crate);
	EXPECT_FALSE(bRedirect);
	EXPECT_EQ(FindTypeByName("WriterTest.oldcrate", anyType, &bRedirect), crate);
	EXPECT_TRUE(bRedirect);
	EXPECT_EQ(FindTypeByName("lootrow", anyType), loot);
	EXPECT_EQ(FindTypeByName("Nope.Crate", anyType), reflect::InvalidTypeId);

	CWriterTree tree("Чужа роль");
	// `Gold: 03` is what the row type's descriptors would re-text (decision 14), and `Next` no field of it.
	const FString row = FString::Format("$type: WriterTest.LootRow\nGold: 03\nNext: {{ $asset: {} }}\n", GuidB);
	tree.WriteDocument("Data/Row.frt", row, GuidA);
	CWriterRig rig(tree);
	ASSERT_TRUE(rig.bOpened);
	SResaveDocumentsOptions options;
	options.Type = loot;
	const SResaveDocumentsResult result = ResaveDocuments(*rig.Registry, ProjectMounts, options);
	EXPECT_TRUE(result.Rewritten.empty()) << "a row type is no document's type";
	EXPECT_EQ(tree.Read("Data/Row.frt"), row);
	EXPECT_EQ(rig.CountWrites(tree.Vcs("Data/Row.frt")), 0u);

	const std::pair<SGuid, SGuid> map[] = { { *SGuid::Parse(GuidB), *SGuid::Parse(GuidChest) } };
	std::optional<SAssetOpStep> step;
	std::vector<SDiagnostic> problems;
	ASSERT_TRUE(PlanDocumentGuidRemap(*rig.Desc.Mounts, P("Data/Row.frt"), map, step, problems))
		<< Describe(problems).CStr();
	ASSERT_TRUE(step.has_value());
	const FString written(
		FStringView(reinterpret_cast<const char*>(step->Bytes.data()), static_cast<uint32>(step->Bytes.size())));
	EXPECT_EQ(written, row.Replace(GuidB, GuidChest)) << "only the GUID changes: " << written.CStr();
}

// resave reads assets only: a `.frt` the rules exclude (here a folder's Types filter leaves its type out) is no asset, and
// the person excluded it on purpose, so --type never rewrites it, while the same document elsewhere is upgraded.
TEST(DocumentWriters, ResaveTypeLeavesADocumentTheRulesExcludeAsItIs)
{
	const test::CScopedTestTypes types { test::TypeDescOf<writertest::SCrate>() };
	ASSERT_TRUE(types.IsRegistered());
	CWriterTree tree("Виключені документи");
	const FString old = "$type: WriterTest.Crate\nCount: 2\n";
	tree.WriteProjectContent("Scratch/Assets.yml", "FormatVersion: 1\nTypes: { Exclude: [ WriterTest.Crate ] }\n");
	tree.WriteProjectContent("Scratch/X.frt", old);
	tree.WriteDocument("Data/Y.frt", old, GuidA);
	CWriterRig rig(tree);
	ASSERT_TRUE(rig.bOpened);
	SResaveDocumentsOptions options;
	options.Type = test::CScopedTestTypes::Find<writertest::SCrate>();
	const SResaveDocumentsResult result = ResaveDocuments(*rig.Registry, ProjectMounts, options);
	EXPECT_TRUE(result.Problems.empty()) << Describe(result.Problems).CStr();
	EXPECT_EQ(result.Rewritten, std::vector<FString> { P("Data/Y.frt") });
	EXPECT_EQ(tree.Read("Scratch/X.frt"), old);
	EXPECT_EQ(rig.CountWrites(tree.Vcs("Scratch/X.frt")), 0u);
	EXPECT_TRUE(tree.Read("Data/Y.frt").Contains("Slots: 2"));
}

// A rewrite whose step would pass the op journal's 16 MiB frame is never put in an op: the writer would refuse the whole op
// before writing anything. resave reports it alone and writes the rest of its batch; the dedupe leaves such a loser as it
// is (a warning), so that its meta and the batch's other metas still take their new GUIDs. Longer than ~2 s for a reason:
// the step limit is 16 MiB, so 17 MB of YAML are parsed three times (Analyze, resave, the remap), ~5 s in Development and
// ~100 s in Debug, where it does not run (Development and Release do; the check is configuration-independent).
TEST(DocumentWriters, ARewriteTooLargeForOneJournalStepIsRefusedAloneAndTheRestOfItsOpIsWritten)
{
#if FRT_BUILD_DEBUG
	GTEST_SKIP() << "17 MB of YAML parsed three times takes ~100 s in Debug: Development and Release run this test";
#else
	const test::CScopedTestTypes types { test::TypeDescOf<writertest::SCrate>() };
	ASSERT_TRUE(types.IsRegistered());
	CWriterTree tree("Завеликий документ");
	// An unknown key holds the bulk: kept verbatim, gathered as no tag.
	const FString big = FString::Format(
		"$type: WriterTest.Crate\nCount: 1\nNext: {{ $asset: {} }}\nBulk: {}\n", GuidB,
		FString::Repeat("xxxxxxxxxxxxxxxx", 1024u * 1024u + 4096u));
	tree.WriteDocument("Data/Big.frt", big, GuidA);
	const FString smallDocument = "$type: WriterTest.Crate\nCount: 2\n";
	tree.WriteDocument("Data/Small.frt", smallDocument, GuidChest);
	CWriterRig rig(tree);
	ASSERT_TRUE(rig.bOpened);

	SResaveDocumentsOptions options;
	options.Type = test::CScopedTestTypes::Find<writertest::SCrate>();
	const SResaveDocumentsResult result = ResaveDocuments(*rig.Registry, ProjectMounts, options);
	EXPECT_EQ(result.Rewritten, std::vector<FString> { P("Data/Small.frt") }) << Describe(result.Problems).CStr();
	ASSERT_EQ(result.Problems.size(), 1u) << Describe(result.Problems).CStr();
	EXPECT_EQ(result.Problems[0].Subject, P("Data/Big.frt"));
	EXPECT_TRUE(result.Problems[0].Message.Contains("past the 16 MiB the operation journal holds in one step"))
		<< result.Problems[0].Message.CStr();
	EXPECT_TRUE(tree.Read("Data/Small.frt").Contains("Slots: 2"));
	EXPECT_EQ(rig.CountWrites(tree.Vcs("Data/Big.frt")), 0u);

	std::vector<SDiagnostic> problems;
	std::optional<SAssetOpStep> step;
	const std::pair<SGuid, SGuid> map[] = { { *SGuid::Parse(GuidB), *SGuid::Parse(GuidLoot) } };
	EXPECT_FALSE(PlanDocumentGuidRemap(*rig.Desc.Mounts, P("Data/Big.frt"), map, step, problems));
	EXPECT_FALSE(step.has_value()) << "a step the writer would refuse, with every meta of the batch";
	ASSERT_EQ(problems.size(), 1u);
	EXPECT_EQ(problems[0].Severity, ESeverity::Warning);
	EXPECT_TRUE(problems[0].Message.Contains("keep their old GUIDs")) << problems[0].Message.CStr();
	EXPECT_EQ(tree.Read("Data/Big.frt"), big);
#endif
}

// Once an op is left unfinished in the writer's journal, resave runs none of the writer's later ops: the next run rolls the
// unfinished one forward first, and the rest would be stale behind it or refused for the same cause. Each is named.
// MaxResaveSteps + 1 documents (no metas): the fewest that make two ops.
TEST(DocumentWriters, ResaveRunsNoFurtherOpOnceOneIsLeftUnfinished)
{
	const test::CScopedTestTypes types { test::TypeDescOf<writertest::SCrate>() };
	ASSERT_TRUE(types.IsRegistered());
	CWriterTree tree("Незавершений перезапис");
	const FString old = "$type: WriterTest.Crate\nCount: 2\n";
	for (uint32 i = 0u; i <= MaxResaveSteps; ++i)
	{
		tree.WriteProjectContent(FString::Format("Data/C{:04}.frt", i), old);
	}
	CWriterRig rig(tree);
	ASSERT_TRUE(rig.bOpened);
	SResaveDocumentsOptions options;
	options.Type = test::CScopedTestTypes::Find<writertest::SCrate>();
	SResaveDocumentsResult planned;
	const std::vector<SAssetOp> ops =
		PlanResaveDocuments(*rig.Repairs().GetWriterOf(ProjectMountId), rig.View(), ProjectMounts, options, planned);
	ASSERT_EQ(ops.size(), 2u);
	const FString last = FString::Format("Data/C{:04}.frt", MaxResaveSteps);
	ASSERT_EQ(ops[1].Steps.size(), 1u);
	ASSERT_EQ(ops[1].Steps[0].Path, P(last));

	rig.Repairs().GetWriterOf(ProjectMountId)->SetStopAfterStepForTest(1u);
	const SResaveDocumentsResult result = ResaveDocuments(*rig.Registry, ProjectMounts, options);
	EXPECT_TRUE(std::find(result.Rewritten.begin(), result.Rewritten.end(), P(last)) == result.Rewritten.end());
	EXPECT_EQ(tree.Read(last), old) << "the second op did not run";
	const SDiagnostic* notRun = Find(result.Problems, 0u, P(last));
	ASSERT_NE(notRun, nullptr) << Describe(result.Problems).CStr();
	EXPECT_TRUE(notRun->Message.Contains("not run: 1 document")) << notRun->Message.CStr();
	EXPECT_TRUE(notRun->Message.Contains("left unfinished in the journal")) << notRun->Message.CStr();
}


// ---------------- The dedupe `$asset` rewrite ----------------

TEST(DocumentWriters, ADedupeRewritesItsDocumentLosersWithTheBatchsMapAndLeavesTheWinnersAlone)
{
	// A copied folder of documents: Weapons2/ is a byte copy of Weapons/, metas included. The copies lose (their paths sort
	// after the originals'), get new GUIDs, and Weapons2/A.frt's reference to B follows to Weapons2/B.frt's new GUID, in the
	// same op as the metas. The originals keep every byte.
	const test::CScopedTestTypes types { test::TypeDescOf<writertest::SCrate>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId crate = test::CScopedTestTypes::Find<writertest::SCrate>();
	CWriterTree tree("Дублікати документів");
	const FString a = Canonical(
		FString::Format(
			"$type: WriterTest.Crate\n$version: 2\nSlots: 1\nNext: {{ $asset: {}, hint: /Project/Weapons/B.frt }}\n",
			GuidB),
		crate);
	const FString b = Canonical("$type: WriterTest.Crate\n$version: 2\nSlots: 2\n", crate);
	for (const FStringView folder : { FStringView("Weapons"), FStringView("Weapons2") })
	{
		tree.WriteDocument(FString::Format("{}/A.frt", folder), a, GuidA);
		tree.WriteDocument(FString::Format("{}/B.frt", folder), b, GuidB);
	}
	CWriterRig rig(tree);
	ASSERT_TRUE(rig.bOpened);
	SRepairOptions fix;
	fix.Kinds.assign(std::begin(SafeFixKinds), std::end(SafeFixKinds));
	const SRepairReport report = rig.Repairs().RunNow(fix);
	EXPECT_EQ(report.Refused, 0u) << Describe(report.Problems).CStr();

	EXPECT_EQ(tree.MetaGuid("Weapons/A.frt").ToString(), GuidA);
	EXPECT_EQ(tree.MetaGuid("Weapons/B.frt").ToString(), GuidB);
	const SGuid copyA = tree.MetaGuid("Weapons2/A.frt");
	const SGuid copyB = tree.MetaGuid("Weapons2/B.frt");
	ASSERT_TRUE(copyA.IsValid() && copyB.IsValid());
	ASSERT_NE(copyA.ToString(), GuidA);
	ASSERT_NE(copyB.ToString(), GuidB);
	EXPECT_EQ(tree.Read("Weapons/A.frt"), a) << "the winner keeps its bytes";
	const FString rewritten = tree.Read("Weapons2/A.frt");
	EXPECT_EQ(rewritten, a.Replace(GuidB, copyB.ToString()))
		<< "only the GUID of the reference changes: " << rewritten.CStr();
	EXPECT_TRUE(rewritten.Contains("hint: /Project/Weapons/B.frt")) << "what stands beside the GUID stays as read";
	EXPECT_EQ(tree.Read("Weapons2/B.frt"), b) << "nothing in B names a GUID of the batch";
	EXPECT_EQ(rig.CountWrites(tree.Vcs("Weapons2/A.frt")), 1u) << "checked out through the provider";
	EXPECT_EQ(rig.CountWrites(tree.Vcs("Weapons/A.frt")), 0u);

	// The registry read it again: the copy references the copy.
	const std::vector<SDiagnostic> problems = rig.Validate();
	EXPECT_EQ(Find(problems, Meta003, P("Weapons2/A.frt.meta")), nullptr) << Describe(problems).CStr();
}

// The changes that the dedupe asks of RewriteReferences: each GUID of its map to the new one, the hints left alone.
TEST(DocumentWriters, TheDocumentRemapChangesOnlyAssetGuidsOfTheMapAtAnyDepth)
{
	reflect::CDataTree tree;
	ASSERT_TRUE(reflect::ParseYaml(
		FString::Format(
			"$type: X\nA: {{ $asset: {}, hint: h }}\nList:\n  - {{ $asset: {} }}\n  - "
			"{{ Deep: {{ $asset: {} }} }}\nText: {}\n",
			GuidA, FString(GuidB).ToUpper(), GuidLoot, GuidA),
		tree));
	reflect::CDataTreeEdit edit(tree);
	const SGuid a = *SGuid::Parse(GuidA);
	const SGuid b = *SGuid::Parse(GuidB);
	const SGuid c = *SGuid::Parse(GuidChest);
	const ReferenceChange_D changes[] = { ReferenceChange_D::OfAsset(a, c), ReferenceChange_D::OfAsset(b, a) };
	std::vector<FString> left;
	ASSERT_TRUE(RewriteReferences(edit, changes, left));
	EXPECT_TRUE(left.empty());
	const reflect::CDataTree out = edit.Finish();
	EXPECT_EQ(out.GetRoot().Find("A.$asset").GetText(), GuidChest);
	EXPECT_EQ(out.GetRoot().Find("A.hint").GetText(), "h");
	EXPECT_EQ(out.GetRoot().Find("List.0.$asset").GetText(), GuidA) << "any spelling SGuid parses is matched";
	EXPECT_EQ(out.GetRoot().Find("List.1.Deep.$asset").GetText(), GuidLoot) << "a GUID outside the map stays";
	EXPECT_EQ(out.GetRoot().Find("Text").GetText(), GuidA) << "a GUID that is no $asset's stays";
}


// ---------------- REF002's row pin ----------------

TEST(DocumentWriters, Ref002OffersTheRowPinAndApplyingItWritesTheIdIntoTheRowSoTheReferenceResolves)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<writertest::SLootRow>(), test::TypeDescOf<writertest::SChest>()
	};
	ASSERT_TRUE(types.IsRegistered());
	CWriterTree tree("Закріплення рядка");
	tree.WriteDocument(
		"Data/Loot.frt",
		"$type: frt.DataTable\n$rowType: WriterTest.LootRow\nRows:\n  Coins: { Gold: 3 }\n  Rifle: { Gold: 9 }\n",
		GuidLoot);
	tree.WriteDocument(
		"Chest.frt", FString::Format("$type: WriterTest.Chest\nLoot: {{ $asset: {}, row: Rifle }}\n", GuidLoot),
		GuidChest);
	tree.WriteDocument(
		"Друга.frt", FString::Format("$type: WriterTest.Chest\nLoot: {{ $asset: {}, row: Rifle }}\n", GuidLoot), GuidB);
	CWriterRig rig(tree);
	ASSERT_TRUE(rig.bOpened);
	EXPECT_TRUE(ProblemsAt(rig.View(), P("Chest.frt"), Ref002).empty());

	// A rename by hand, with no pin: the chest's reference dangles, and REF002 names the row that appeared.
	const FString renamed =
		"$type: frt.DataTable\n$rowType: WriterTest.LootRow\nRows:\n  Coins: { Gold: 3 }\n  Rifle556: { Gold: 9 }\n";
	tree.WriteProjectContent("Data/Loot.frt", renamed);
	const FString paths[] = { P("Data/Loot.frt") };
	ASSERT_TRUE(rig.Registry->ScanPathsSynchronous(paths, 60.0));
	const std::vector<SDiagnostic> dangling = ProblemsAt(rig.View(), P("Chest.frt"), Ref002);
	ASSERT_EQ(dangling.size(), 1u);

	SProblemFixContext context;
	context.Mounts = rig.Desc.Mounts.get();
	context.Repairs = &rig.Repairs();
	context.View = &rig.View();
	const std::vector<SProblemFixIt> fixIts = GetProblemFixIts(dangling[0], context);
	ASSERT_EQ(fixIts.size(), 1u) << dangling[0].Message.CStr();
	EXPECT_EQ(fixIts[0].Kind, EProblemFixKind::Apply);
	ASSERT_EQ(fixIts[0].Command.Repairs.size(), 1u);
	const SLifecycleAction& action = fixIts[0].Command.Repairs[0];
	EXPECT_EQ(action.Kind, ELifecycleAction::PinRow);
	EXPECT_EQ(action.Path, P("Data/Loot.frt"));
	EXPECT_EQ(action.Row, "Rifle556");
	EXPECT_EQ(action.Pin, MakeRowId("Rifle"));
	EXPECT_TRUE(fixIts[0].Disabled.IsEmpty()) << fixIts[0].Disabled.CStr();
	EXPECT_TRUE(fixIts[0].Label.Contains("Rifle556")) << fixIts[0].Label.CStr();

	// Two assets name the lost row, and it takes its pin once.
	std::vector<SProblemEntry> entries(2u);
	entries[0].Problem = dangling[0];
	const std::vector<SDiagnostic> other = ProblemsAt(rig.View(), P("Друга.frt"), Ref002);
	ASSERT_EQ(other.size(), 1u);
	entries[1].Problem = other[0];
	EXPECT_EQ(GetSafeFixes({ &entries[1], 1u }, context).size(), 1u);
	EXPECT_EQ(GetSafeFixes(entries, context), std::vector<SLifecycleAction> { action });

	const SRepairReport applied = ApplyRepairs(*rig.Registry, { &action, 1u });
	EXPECT_EQ(applied.Applied, 1u) << Describe(applied.Problems).CStr();
	const FString pinned = tree.Read("Data/Loot.frt");
	EXPECT_TRUE(pinned.Contains(FString::Format("$id: ${:016x}", MakeRowId("Rifle")))) << pinned.CStr();
	EXPECT_EQ(rig.CountWrites(tree.Vcs("Data/Loot.frt")), 1u);
	EXPECT_TRUE(ProblemsAt(rig.View(), P("Chest.frt"), Ref002).empty()) << "the reference resolves to Rifle556 again";

	// Applied again (the panel kept the old list): the row has its pin, so nothing is written.
	std::vector<SDiagnostic> refused;
	SAssetOp op;
	EXPECT_FALSE(PlanRowPin(
		*rig.Repairs().GetWriterOf(ProjectMountId), P("Data/Loot.frt"), "Rifle556", MakeRowId("Rifle"), op, refused));
	ASSERT_EQ(refused.size(), 1u);
	EXPECT_TRUE(refused[0].Message.Contains("has a $id already")) << refused[0].Message.CStr();
	refused.clear();
	EXPECT_FALSE(PlanRowPin(*rig.Repairs().GetWriterOf(ProjectMountId), P("Data/Loot.frt"), "Ghost", 7u, op, refused));
}

// The offer may be older than the table: an id that a row of it has goes to no other one.
TEST(DocumentWriters, ARowPinWhoseIdARowOfTheTableHasIsRefused)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<writertest::SLootRow>(), test::TypeDescOf<writertest::SChest>()
	};
	ASSERT_TRUE(types.IsRegistered());
	CWriterTree tree("Зайнятий рядок");
	const auto table = [] (FStringView Rows)
	{
		return FString::Format("$type: frt.DataTable\n$rowType: WriterTest.LootRow\nRows:\n{}", Rows);
	};
	tree.WriteDocument("Data/Loot.frt", table("  Coins: { Gold: 3 }\n"), GuidLoot);
	CWriterRig rig(tree);
	ASSERT_TRUE(rig.bOpened);
	const uint64 rifle = MakeRowId("Rifle");
	const std::pair<FString, FStringView> tables[] = {
		{ table("  Coins: { Gold: 3 }\n  Rifle: { Gold: 9 }\n  Rifle556: { Gold: 9 }\n"), "'Rifle'" },
		{ table(FString::Format("  Bow: {{ Gold: 1, $id: ${:016x} }}\n  Rifle556: {{ Gold: 9 }}\n", rifle)), "'Bow'" }
	};
	for (const auto& [text, holder] : tables)
	{
		SCOPED_TRACE(text.CStr());
		tree.WriteProjectContent("Data/Loot.frt", text);
		SAssetOp op;
		std::vector<SDiagnostic> refused;
		EXPECT_FALSE(
			PlanRowPin(*rig.Repairs().GetWriterOf(ProjectMountId), P("Data/Loot.frt"), "Rifle556", rifle, op, refused));
		ASSERT_EQ(refused.size(), 1u);
		EXPECT_TRUE(refused[0].Message.Contains(holder)) << refused[0].Message.CStr();
	}

	// One id to two rows: the first one has it. A row that gets a pin has the id of its key no longer.
	tree.WriteProjectContent("Data/Loot.frt", table("  A: { Gold: 3 }\n  B: { Gold: 9 }\n  C: { Gold: 1 }\n"));
	const SRowPin pins[] = { { "A", rifle }, { "B", rifle }, { "C", MakeRowId("A") } };
	SAssetOp op;
	std::vector<SDiagnostic> refused;
	std::vector<bool> pinned;
	EXPECT_TRUE(
		PlanRowPins(*rig.Repairs().GetWriterOf(ProjectMountId), P("Data/Loot.frt"), pins, op, refused, &pinned));
	EXPECT_EQ(pinned, (std::vector<bool> { true, false, true })) << Describe(refused).CStr();
}

// The id ledger may miss several rows of one table, which `validate` tells as one problem. "Fix all safe" pins them all.
TEST(DocumentWriters, FixAllSafePinsEveryRowThatTheLedgerMissesAsTheVerbDoes)
{
	const test::CScopedTestTypes types { test::TypeDescOf<writertest::SLootRow>() };
	ASSERT_TRUE(types.IsRegistered());
	CWriterTree tree("Кілька втрачених рядків", "FormatVersion: 1\nSafety:\n  IdLedger: true\n");
	const auto table = [] (FStringView Rows)
	{
		return FString::Format("$type: frt.DataTable\n$rowType: WriterTest.LootRow\nRows:\n{}", Rows);
	};
	const FString bow = FString::Format("  Bow2: {{ Gold: 3, $id: ${:016x} }}\n", MakeRowId("Bow"));
	const FString rifle = FString::Format("  Rifle556: {{ Gold: 9, $id: ${:016x} }}\n", MakeRowId("Rifle"));
	tree.WriteDocument("Data/Loot.frt", table(bow + rifle), GuidLoot);
	{
		CWriterRig rig(tree);
		ASSERT_TRUE(rig.bOpened);
		const SIdLedgerUpdate update = UpdateIdLedger(tree.Tree.ProjectDir(), rig.View(), ProjectMounts, &rig.Vcs);
		ASSERT_TRUE(update.Error.IsEmpty()) << update.Error.CStr();
	}
	CWriterRig rig(tree);
	ASSERT_TRUE(rig.bOpened);
	// The pins go by hand, one after the other.
	const FString paths[] = { P("Data/Loot.frt") };
	for (const FString& rows :
		{ bow + "  Rifle556: { Gold: 9 }\n", FString("  Bow2: { Gold: 3 }\n  Rifle556: { Gold: 9 }\n") })
	{
		tree.WriteProjectContent("Data/Loot.frt", table(rows));
		ASSERT_TRUE(rig.Registry->ScanPathsSynchronous(paths, 60.0));
	}
	SProblemFixContext context;
	context.Mounts = rig.Desc.Mounts.get();
	context.Repairs = &rig.Repairs();
	context.View = &rig.View();
	std::vector<SProblemEntry> entries;
	for (SDiagnostic& problem : rig.Validate())
	{
		entries.emplace_back().Problem = std::move(problem);
	}
	const std::vector<SLifecycleAction> wanted = CollectRowPinFixIts(rig.View(), rig.Repairs(), std::nullopt);
	EXPECT_EQ(wanted.size(), 2u);
	EXPECT_EQ(GetSafeFixes(entries, context), wanted);
}

// A newer build's table is never rewritten by the pin, nor its document by the dedupe: each skips it with TYPE005.
TEST(DocumentWriters, ANewerBuildsDocumentIsSkippedWithType005ByThePinAndTheDedupe)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<writertest::SLootRow>(), test::TypeDescOf<writertest::SCrate>()
	};
	ASSERT_TRUE(types.IsRegistered());
	CWriterTree tree("Новіша збірка");
	const FString table =
		"$type: frt.DataTable\n$rowType: WriterTest.LootRow\n$rowVersion: 4\nRows:\n  Coins: { Gold: 3 }\n";
	tree.WriteDocument("Data/Loot.frt", table, GuidLoot);
	const FString crate = FString::Format("$type: WriterTest.Crate\n$version: 3\nNext: {{ $asset: {} }}\n", GuidB);
	tree.WriteDocument("Data/Crate.frt", crate, GuidA);
	CWriterRig rig(tree);
	ASSERT_TRUE(rig.bOpened);
	std::vector<SDiagnostic> problems;
	SAssetOp op;
	EXPECT_FALSE(PlanRowPin(*rig.Repairs().GetWriterOf(ProjectMountId), P("Data/Loot.frt"), "Coins", 7u, op, problems));
	ASSERT_EQ(problems.size(), 1u);
	EXPECT_EQ(problems[0].Code, Type005);
	problems.clear();
	std::optional<SAssetOpStep> step;
	const std::pair<SGuid, SGuid> map[] = { { *SGuid::Parse(GuidB), *SGuid::Parse(GuidChest) } };
	EXPECT_FALSE(PlanDocumentGuidRemap(*rig.Desc.Mounts, P("Data/Crate.frt"), map, step, problems));
	EXPECT_FALSE(step.has_value());
	ASSERT_EQ(problems.size(), 1u);
	EXPECT_EQ(problems[0].Code, Type005);
	EXPECT_EQ(tree.Read("Data/Loot.frt"), table);
	EXPECT_EQ(tree.Read("Data/Crate.frt"), crate);
}


// Several pins of one table applied together (fix's ApplyRepairs) are planned as one rewrite in one op, so the second is
// not planned against the bytes the first replaces; a row that cannot take its pin is refused alone, with its reason, and
// is not run. CollectRowPinFixIts takes REF002's pins in scope only: a limited run that names nothing has none.
TEST(DocumentWriters, PinsOfOneTableGoInAsOneOpAndALimitedRunThatNamesNothingCollectsNone)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<writertest::SLootRow>(), test::TypeDescOf<writertest::SChest>()
	};
	ASSERT_TRUE(types.IsRegistered());
	CWriterTree tree("Кілька закріплень");
	tree.WriteDocument(
		"Data/Loot.frt",
		"$type: frt.DataTable\n$rowType: WriterTest.LootRow\nRows:\n  Coins: { Gold: 3 }\n  Rifle: { Gold: 9 }\n",
		GuidLoot);
	tree.WriteDocument(
		"Chest.frt", FString::Format("$type: WriterTest.Chest\nLoot: {{ $asset: {}, row: Rifle }}\n", GuidLoot),
		GuidChest);
	CWriterRig rig(tree);
	ASSERT_TRUE(rig.bOpened);

	// REF002 with its pin candidate (the row renamed by hand in this process).
	tree.WriteProjectContent(
		"Data/Loot.frt",
		"$type: frt.DataTable\n$rowType: WriterTest.LootRow\nRows:\n  Coins: { Gold: 3 }\n  Rifle556: { Gold: 9 }\n");
	const FString paths[] = { P("Data/Loot.frt") };
	ASSERT_TRUE(rig.Registry->ScanPathsSynchronous(paths, 60.0));
	const FString chest[] = { P("Chest.frt") };
	const FString elsewhere[] = { P("Data") };
	EXPECT_EQ(CollectRowPinFixIts(rig.View(), rig.Repairs(), std::nullopt).size(), 1u) << "the whole run";
	EXPECT_EQ(CollectRowPinFixIts(rig.View(), rig.Repairs(), chest).size(), 1u) << "REF002's subject is the referrer";
	EXPECT_TRUE(CollectRowPinFixIts(rig.View(), rig.Repairs(), elsewhere).empty());
	EXPECT_TRUE(CollectRowPinFixIts(rig.View(), rig.Repairs(), std::span<const FString>()).empty())
		<< "`validate --staged --fix` with nothing staged pins nothing";

	const auto pin = [] (FStringView Row, uint64 Id)
	{
		SLifecycleAction action;
		action.Kind = ELifecycleAction::PinRow;
		action.Path = P("Data/Loot.frt");
		action.Row = FString(Row);
		action.Pin = Id;
		return action;
	};
	const SLifecycleAction pins[] = {
		pin("Rifle556", MakeRowId("Rifle")), pin("Coins", 0x00000000000000c0ull), pin("Ghost", 7u)
	};
	const SRepairReport report = ApplyRepairs(*rig.Registry, pins);
	EXPECT_EQ(report.Applied, 2u) << Describe(report.Problems).CStr();
	EXPECT_EQ(GetRepairOutcome(report, pins[0]), ERepairOutcome::Applied);
	EXPECT_EQ(GetRepairOutcome(report, pins[1]), ERepairOutcome::Applied)
		<< "planned with the first, not stale behind it";
	EXPECT_EQ(GetRepairOutcome(report, pins[2]), ERepairOutcome::NotRun);
	EXPECT_TRUE(std::any_of(report.Problems.begin(), report.Problems.end(), [] (const SDiagnostic& Problem)
	{
		return Problem.Message.Contains("has no row 'Ghost'");
	})) << Describe(report.Problems).CStr();
	const FString pinned = tree.Read("Data/Loot.frt");
	EXPECT_TRUE(pinned.Contains(FString::Format("$id: ${:016x}", MakeRowId("Rifle")))) << pinned.CStr();
	EXPECT_TRUE(pinned.Contains("$id: $00000000000000c0")) << pinned.CStr();
	EXPECT_EQ(rig.CountWrites(tree.Vcs("Data/Loot.frt")), 1u) << "checked out once, for the one rewrite";
	EXPECT_TRUE(ProblemsAt(rig.View(), P("Chest.frt"), Ref002).empty());
}


// ---------------- validate's M5 additions ----------------

TEST(DocumentWriters, ValidateWithoutTheGameModuleReportsOneInfoInsteadOfTheDocumentsItCannotCheck)
{
	CWriterTree tree("Без модуля");
	tree.WriteDocument("Data/Ghost.frt", "$type: Game.Ghost\nBoo: 1\n", GuidA);
	tree.WriteDocument("Data/Table.frt", "$type: frt.DataTable\n$rowType: Game.Row\nRows:\n  One: { A: 1 }\n", GuidB);
	tree.WriteDocument("Data/Wrong.frt", "$type: frt.Texture\nWidth: 4\n", GuidLoot);
	tree.WriteDocument("Data/Rowless.frt", "$type: frt.DataTable\nRows:\n  One: { A: 1 }\n", GuidChest);
	CWriterRig rig(tree, true);
	ASSERT_TRUE(rig.bOpened);

	const std::vector<SDiagnostic> loaded = rig.Validate();
	EXPECT_NE(Find(loaded, Type001, P("Data/Ghost.frt")), nullptr) << Describe(loaded).CStr();
	EXPECT_NE(Find(loaded, Type001, P("Data/Table.frt")), nullptr);
	EXPECT_EQ(CountValidation(loaded).Errors, 4u) << Describe(loaded).CStr();

	const std::vector<SDiagnostic> missing = rig.Validate("the game module Game is not built");
	EXPECT_EQ(Find(missing, Type001, P("Data/Ghost.frt")), nullptr) << Describe(missing).CStr();
	EXPECT_EQ(Find(missing, Type001, P("Data/Table.frt")), nullptr);
	const SDiagnostic* wrong = Find(missing, Type001, P("Data/Wrong.frt"));
	ASSERT_NE(wrong, nullptr) << "a wrong role is an error whatever is loaded";
	EXPECT_EQ(wrong->Severity, ESeverity::Error);
	const SDiagnostic* rowless = Find(missing, Type001, P("Data/Rowless.frt"));
	ASSERT_NE(rowless, nullptr) << "so is a table without $rowType: no module gives it one";
	EXPECT_EQ(rowless->Severity, ESeverity::Error);
	const SDiagnostic* info = Find(missing, Type001, "/Project");
	ASSERT_NE(info, nullptr) << Describe(missing).CStr();
	EXPECT_EQ(info->Severity, ESeverity::Info);
	EXPECT_TRUE(
		info->Message.Contains("game module not loaded (the game module Game is not built): 2 documents not checked"))
		<< info->Message.CStr();
	EXPECT_TRUE(info->Message.Contains("TYPE002")) << info->Message.CStr();
	EXPECT_EQ(CountValidation(missing).Errors, 2u);
	EXPECT_EQ(CountValidation(missing).Infos, 1u);
}

TEST(DocumentWriters, ValidateReportsALedgerBehindItsRedirectsAndARenamedRowWithoutItsPrefix)
{
	const test::CScopedTestTypes types { test::TypeDescOf<writertest::SLootRow>() };
	ASSERT_TRUE(types.IsRegistered());
	CWriterTree tree("Реєстр ідентифікаторів", "FormatVersion: 1\nSafety:\n  IdLedger: true\n");
	tree.WriteProjectContent(
		"Data/Loot.frt",
		"$type: frt.DataTable\n$rowType: WriterTest.LootRow\nRows:\n  Gold: { Gold: 3, $id: $00000000000000aa }\n");
	tree.WriteProjectContent("Data/Loot.frt.meta", MetaText(GuidLoot, "SubAssets:\n  Renamed:\n    Gold: GoldPile\n"));
	CWriterRig rig(tree, true);
	ASSERT_TRUE(rig.bOpened);
	const std::vector<SDiagnostic> problems = rig.Validate();
	const SDiagnostic* ledger = Find(problems, Meta010, "/Project");
	ASSERT_NE(ledger, nullptr) << Describe(problems).CStr();
	EXPECT_EQ(ledger->File, IdLedgerFile);
	const auto renamed = std::find_if(problems.begin(), problems.end(), [] (const SDiagnostic& Problem)
	{
		return Problem.Code == 0u && Problem.FieldPath == "SubAssets.Renamed.Gold";
	});
	ASSERT_NE(renamed, problems.end()) << Describe(problems).CStr();
	EXPECT_EQ(renamed->Subject, P("Data/Loot.frt.meta"));
	EXPECT_TRUE(renamed->Message.Contains("write \"row:Gold\": \"row:GoldPile\"")) << renamed->Message.CStr();

	// Appended (as `fix` does), the ledger holds every live redirect: no META010.
	const SIdLedgerUpdate update = UpdateIdLedger(tree.Tree.ProjectDir(), rig.View(), ProjectMounts, &rig.Vcs);
	EXPECT_TRUE(update.Error.IsEmpty()) << update.Error.CStr();
	EXPECT_TRUE(update.bWritten);
	const std::vector<SDiagnostic> after = rig.Validate();
	EXPECT_EQ(Find(after, Meta010, "/Project"), nullptr) << Describe(after).CStr();
}

TEST(DocumentWriters, ValidateListsTheRegistrysReferenceChecksAlsoAfterASnapshotLoad)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<writertest::SLootRow>(), test::TypeDescOf<writertest::SChest>(),
		test::TypeDescOf<writertest::SCrate>()
	};
	ASSERT_TRUE(types.IsRegistered());
	CWriterTree tree("Перевірки посилань");
	tree.WriteDocument(
		"Data/Loot.frt", "$type: frt.DataTable\n$rowType: WriterTest.LootRow\nRows:\n  Coins: { Gold: 3 }\n", GuidLoot);
	// The chest's Crate names the table: no WriterTest.Crate (REF003).
	tree.WriteDocument(
		"Chest.frt", FString::Format("$type: WriterTest.Chest\nCrate: {{ $asset: {} }}\n", GuidLoot), GuidChest);
	for (const bool bLoaded : { false, true })
	{
		CWriterRig rig(tree, true, true);
		ASSERT_TRUE(rig.bOpened);
		if (bLoaded)
		{
			// The second registry started from the first's snapshot and analyzed nothing: REF003 is derived again from
			// the adopted records, never stored in the snapshot.
			const std::span<const SSnapshotFileReport> reports = rig.Registry->GetSnapshotReports();
			ASSERT_TRUE(std::any_of(reports.begin(), reports.end(), [] (const SSnapshotFileReport& Report)
			{
				return Report.State == ESnapshotFileState::Loaded && Report.Records != 0u;
			})) << "no snapshot was loaded";
			EXPECT_EQ(rig.Registry->GetInitialScanReport().Analyzed, 0u);
		}
		const std::vector<SDiagnostic> problems = rig.Validate();
		const SDiagnostic* mistyped = Find(problems, Ref003, P("Chest.frt"));
		ASSERT_NE(mistyped, nullptr) << (bLoaded ? "after the snapshot load" : "after the scan")
			<< Describe(problems).CStr();
		EXPECT_EQ(mistyped->FieldPath, "Crate");
	}
}
