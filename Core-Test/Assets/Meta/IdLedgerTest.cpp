// The retired-id ledger, Schemas/Ids.lock.yml (Assets/Meta/IdLedger.h, design §4.3, §4.6, §4.8; M5 decision 16, piece K5):
// the file round-trips canonically, sorted by Retired with each entry once on its own line, so two appends merge to their
// union in either order; a malformed or newer file is refused with its position; the live redirects of a registry
// (consolidated GUIDs, renamed sub-assets and CSV rows, pinned rows) are what a ledger must hold, META010 says when it
// lacks some, and UpdateIdLedger appends exactly those (through the provider's CheckOut for an existing file, never over a
// malformed one). End to end: the owner's repairs append the ledger on a quiet tick with Safety.IdLedger on, while a run
// whose lifecycle only reports (a guest, --ci), a reader and a project with the switch off append nothing, and each of
// them (and an owner whose append fails) shows META010 among its problems until the ledger holds the entry; the registry
// reads the ledger at start-up and when the watcher reports it, so a retired id resolves after its alias is pruned from
// the meta. What a sync brings into the file while the check-out runs is kept, whoever appends. REF002's pin text has one
// definition, which the registry writes and FindRowPinFix reads (AppendRowPinText, ParseRowPinText). Small trees in
// non-ASCII temporary directories.
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <tuple>
#include <vector>

#include "../Rules/RulesTestUtils.h"
#include "Assets/Query/QueryTestFixture.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Vcs/RecordingVcsProvider.h"
#include "TestCommon.h"
#include "TestProcess.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"

using namespace frt;
using namespace frt::assets;
using frt::test::CRecordingVcsProvider;
using frt::test::rules::CRulesTree;


namespace
{
constexpr FStringLiteral GuidA = "5d1e7a3b9c0f42d68e1a2b3c4d5e6f70";
constexpr FStringLiteral GuidB = "3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1b";
constexpr FStringLiteral GuidC = "1b2c3d4e5f604182a3b4c5d6e7f80912";

SGuid MakeGuid (FStringView Text)
{
	return SGuid::Parse(Text).value_or(SGuid {});
}

SIdLedgerEntry Entry (
	FStringView Retired,
	uint64 RetiredSub,
	FStringView Canonical,
	uint64 CanonicalSub,
	EIdLedgerKind Kind)
{
	SIdLedgerEntry entry;
	entry.Retired = SAssetId { MakeGuid(Retired), RetiredSub };
	entry.Canonical = SAssetId { MakeGuid(Canonical), CanonicalSub };
	entry.Kind = Kind;
	return entry;
}

FString ReadText (const std::filesystem::path& Path)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	return bytes.has_value()
		? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
		: FString();
}

// A PNG's header as stb_image's info reads it (AssetRepairsTest's).
std::vector<uint8> MakePng (uint32 Size)
{
	std::vector<uint8> png = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	const auto u32 = [&] (uint32 Value)
	{
		png.insert(png.end(), { uint8(Value >> 24u), uint8(Value >> 16u), uint8(Value >> 8u), uint8(Value) });
	};
	u32(13u);
	png.insert(png.end(), { 'I', 'H', 'D', 'R' });
	u32(Size);
	u32(Size);
	png.insert(png.end(), { 8u, 6u, 0u, 0u, 0u });
	u32(0u);
	for (const char* type : { "IDAT", "IEND" })
	{
		u32(0u);
		png.insert(png.end(), type, type + 4);
		u32(0u);
	}
	return png;
}
}


// ---------------- REF002's pin text ----------------

// The registry writes REF002's pin at the end of the message and FindRowPinFix reads it back through one pair of functions
// (AssetDiagnosticCodes.h): what AppendRowPinText writes, ParseRowPinText reads as it was given (a table path with spaces
// and non-ASCII names, the last pin of a message that names two), and a message that only resembles it reads as none.
TEST(IdLedgerTest, Ref002sPinTextIsReadBackExactlyAsTheRegistryWritesIt)
{
	FString message =
		"dangling row reference /Project/Data/Набої 2.frt#Rifle: did 'Rifle' become 'Rifle556'? A $id pin keeps the old id";
	AppendRowPinText(message, "/Project/Data/Набої 2.frt", "Rifle556", 0x00ab00000000cd01ull);
	EXPECT_TRUE(message.EndsWith(" [pin: /Project/Data/Набої 2.frt#Rifle556 $00ab00000000cd01]")) << message.CStr();
	const std::optional<SRowPinText> read = ParseRowPinText(message.View());
	ASSERT_TRUE(read.has_value());
	EXPECT_EQ(read->Table, "/Project/Data/Набої 2.frt");
	EXPECT_EQ(read->Row, "Rifle556");
	EXPECT_EQ(read->Pin, 0x00ab00000000cd01ull);

	FString twice = message;
	twice += ", again";
	AppendRowPinText(twice, "/Project/B.frt", "Second", 7u);
	ASSERT_TRUE(ParseRowPinText(twice.View()).has_value());
	EXPECT_EQ(ParseRowPinText(twice.View())->Row, "Second") << "the last pin, which ends the message";

	for (const FStringView text : {
		FStringView("dangling row reference /Project/A.frt#Rifle"),
		FStringView("x [pin: /Project/A.frt#Rifle $00ab00000000cd01] and more"),
		FStringView("x [pin: /Project/A.frt#Rifle $00ab00000000cd0]"),
		FStringView("x [pin: /Project/A.frt#Rifle $00ab00000000cd0g]"),
		FStringView("x [pin: /Project/A.frt#Rifle $0000000000000000]"),
		FStringView("x [pin: /Project/A.frt Rifle $00ab00000000cd01]"),
		FStringView("x [pin: /Project/A.frt# $00ab00000000cd01]"),
		FStringView("x [pin: #Rifle $00ab00000000cd01]")
	})
	{
		EXPECT_FALSE(ParseRowPinText(text).has_value()) << FString(text).CStr();
	}

	SDiagnostic problem;
	problem.Code = Ref003;
	problem.Message = message;
	EXPECT_FALSE(FindRowPinFix(CRegistryView(), problem).has_value()) << "only REF002 carries a pin";
}


// ---------------- The file ----------------

TEST(IdLedgerTest, ALedgerRoundTripsCanonicallySortedByRetiredWithEachEntryOnce)
{
	const uint64 pin = 0x4c1f9e27a05d3b68ull;
	const uint64 current = 0x0c2a5d0f4e81b3a9ull;
	std::vector<SIdLedgerEntry> entries = {
		Entry(GuidC, current, GuidC, pin, EIdLedgerKind::Pin),
		Entry(GuidB, 0u, GuidA, 0u, EIdLedgerKind::Consolidation),
		Entry(GuidC, current, GuidC, pin, EIdLedgerKind::Pin),   // twice: kept once
	};
	SIdLedgerEntry former;
	former.Kind = EIdLedgerKind::FormerName;
	former.RetiredName = FString("Weapon:OldRifle");
	former.Canonical = SAssetId { MakeGuid(GuidA), 0u };
	entries.push_back(former);

	FString text;
	ASSERT_TRUE(EmitIdLedger(entries, text));
	const FString expected = FString::Format(
		"FormatVersion: 1\n"
		"Entries:\n"
		"  - {{ Retired: \"{}#0c2a5d0f4e81b3a9\", Canonical: \"{}#4c1f9e27a05d3b68\", Kind: Pin }}\n"
		"  - {{ Retired: {}, Canonical: {}, Kind: Consolidation }}\n"
		"  - {{ Retired: \"Weapon:OldRifle\", Canonical: {}, Kind: FormerName }}\n",
		GuidC, GuidC, GuidB, GuidA, GuidA);
	EXPECT_EQ(text, expected) << text.CStr();

	SIdLedger parsed;
	SDiagnostic error;
	ASSERT_TRUE(ParseIdLedger(text.View(), parsed, &error)) << error.Message.CStr();
	ASSERT_EQ(parsed.Entries.size(), 3u);
	FString again;
	ASSERT_TRUE(EmitIdLedger(parsed.Entries, again));
	EXPECT_EQ(again, text) << "canonical: the same bytes again";
	EXPECT_EQ(parsed.Entries[2], former);

	// The kinds' names are the file's words.
	const auto names = enum_::GetValueNames<EIdLedgerKind>();
	EXPECT_EQ(
		std::vector<FStringView>(names.begin(), names.end()),
		(std::vector<FStringView> { "Alias", "Pin", "FormerName", "Consolidation" }));

	// The aliases the registry takes: every id entry, never a name.
	const std::vector<SIdLedgerAlias> aliases = GetLedgerAliases(parsed);
	ASSERT_EQ(aliases.size(), 2u);
	EXPECT_EQ(aliases[0].Retired, (SAssetId { MakeGuid(GuidC), current }));
	EXPECT_EQ(aliases[0].Canonical, (SAssetId { MakeGuid(GuidC), pin }));

	// The former names it takes: every name entry that names an alias and an asset; a name may hold ':' itself.
	SIdLedgerEntry colon = former;
	colon.RetiredName = FString("Weapon:Old:Rifle");
	SIdLedgerEntry noAlias = former;
	noAlias.RetiredName = FString("OldRifle");
	parsed.Entries.push_back(colon);
	parsed.Entries.push_back(noAlias);
	EXPECT_EQ(
		GetLedgerNames(parsed),
		(std::vector<SIdLedgerName> {
			SIdLedgerName { "Weapon", "OldRifle", MakeGuid(GuidA) },
			SIdLedgerName { "Weapon", "Old:Rifle", MakeGuid(GuidA) }
		}));
}

TEST(IdLedgerTest, TwoAppendsMergeToTheirUnionInEitherOrder)
{
	// Two branches each append an entry to the same ledger: the union, sorted, whatever the order; equal entries once.
	const std::vector<SIdLedgerEntry> base = { Entry(GuidB, 0u, GuidA, 0u, EIdLedgerKind::Consolidation) };
	std::vector<SIdLedgerEntry> left = base;
	left.push_back(Entry(GuidC, 7u, GuidC, 9u, EIdLedgerKind::Pin));
	std::vector<SIdLedgerEntry> right = base;
	right.push_back(Entry(GuidA, 3u, GuidA, 4u, EIdLedgerKind::Alias));
	const std::vector<SIdLedgerEntry> merged = MergeIdLedgers(left, right);
	EXPECT_EQ(merged, MergeIdLedgers(right, left));
	ASSERT_EQ(merged.size(), 3u);
	EXPECT_EQ(merged[0].Kind, EIdLedgerKind::Pin) << "1b2c... sorts first";
	EXPECT_EQ(merged[1].Kind, EIdLedgerKind::Consolidation);
	EXPECT_EQ(merged[2].Kind, EIdLedgerKind::Alias);
	FString a;
	FString b;
	ASSERT_TRUE(EmitIdLedger(merged, a));
	std::vector<SIdLedgerEntry> concatenated = left;
	concatenated.insert(concatenated.end(), right.begin(), right.end());
	ASSERT_TRUE(EmitIdLedger(concatenated, b));
	EXPECT_EQ(a, b) << "a text merge that keeps both lines reads back as the union";
}

TEST(IdLedgerTest, AMalformedOrNewerLedgerIsRefusedWithItsPosition)
{
	const auto refuse = [] (FStringView Text, FStringView Contains)
	{
		SIdLedger ledger;
		SDiagnostic error;
		EXPECT_FALSE(ParseIdLedger(Text, ledger, &error)) << Text.ToStdString();
		EXPECT_EQ(error.File, IdLedgerFile);
		EXPECT_TRUE(error.Message.View().Contains(Contains)) << error.Message.CStr();
		return error;
	};
	refuse("Entries: [", "not YAML");
	EXPECT_EQ(
		refuse("FormatVersion: 1\nEntries:\n<<<<<<< HEAD\n  - a\n=======\n", "has merge conflicts (line 3)").Line, 3u);
	refuse("Entries: []\n", "no FormatVersion");
	EXPECT_EQ(refuse("FormatVersion: 2\nEntries: []\n", "newer").Line, 1u);
	const SDiagnostic bad = refuse(
		FString::Format(
			"FormatVersion: 1\nEntries:\n  - {{ Retired: {}, Canonical: {}, Kind: Pin }}\n  - {{ Retired: x, Canonical: {}, Kind: Pin }}\n",
			GuidB, GuidA, GuidA).View(),
		"no id");
	EXPECT_EQ(bad.Line, 4u);
	refuse(
		FString::Format("FormatVersion: 1\nEntries:\n  - {{ Retired: {}, Canonical: {}, Kind: Moved }}\n", GuidB, GuidA)
			.View(),
		"Kind");
	refuse(
		FString::Format(
			"FormatVersion: 1\nEntries:\n  - {{ Retired: OldRifle, Canonical: {}, Kind: FormerName }}\n", GuidA).View(),
		"primary id");
	refuse(
		FString::Format(
			"FormatVersion: 1\nEntries:\n  - {{ Retired: {}#00ff, Canonical: {}, Kind: Alias }}\n", GuidB, GuidA)
			.View(),
		"no id");

	SIdLedger empty;
	ASSERT_TRUE(ParseIdLedger("FormatVersion: 1\n", empty));
	EXPECT_TRUE(empty.Entries.empty());
	EXPECT_EQ(ParseLedgerId(FString::Format("{}#{:016x}", GuidB, 42u).View()), (SAssetId { MakeGuid(GuidB), 42u }));
	EXPECT_FALSE(ParseLedgerId("00000000000000000000000000000000").has_value()) << "no GUID";
	EXPECT_EQ(FormatLedgerId(SAssetId { MakeGuid(GuidB), 42u }), FString::Format("{}#000000000000002a", GuidB));
}


// ---------------- What a ledger must hold ----------------

TEST(IdLedgerTest, TheLiveRedirectsAreWhatTheLedgerMustHoldAndUpdateAppendsExactlyWhatItLacks)
{
	// A store with a consolidated GUID (the meta's Aliases), a renamed sub-asset, a CSV row renamed through
	// SubAssets.Renamed and a pinned row: four redirects of /Project (the /Engine one is another root's). META010 while
	// the ledger lacks them; UpdateIdLedger writes them (no CheckOut for a new file), then nothing; a second redirect
	// later is appended through the provider's CheckOut of the existing file; a malformed file is never written over.
	CRulesTree tree("Реєстр ідентифікаторів");
	CRegistryStore store;
	SRegistryDelta delta;
	delta.Mounts.push_back(SMountUpsert { "Engine", false, EngineMountId });
	delta.Mounts.push_back(SMountUpsert { "Project", false, ProjectMountId });
	const auto add = [&] (SRecordUpsert&& Record)
	{
		delta.FileUpserts.push_back(query_test::MakeFile(Record.FileMountPath, 10u));
		delta.RecordUpserts.push_back(std::move(Record));
	};
	SRecordUpsert texture = query_test::MakeRecord("/Project/T.png", reflect::core_types::Get().Texture, "Texture");
	texture.Guid = MakeGuid(GuidA);
	texture.Aliases = { SAssetId { MakeGuid(GuidB), 0u } };
	add(std::move(texture));
	SRecordUpsert model = query_test::MakeRecord("/Project/Hero.gltf", reflect::core_types::Get().Model, "Model.Gltf");
	model.SubEntries.push_back(SSubEntryDecl {
		"mesh:Torso", MakeSubId("mesh:Body"), reflect::core_types::Get().Mesh, ERecordFlags::None, {}
	});
	AppendRenamedSubAliases(model.Guid, model.SubEntries, model.Aliases);
	add(std::move(model));
	SRecordUpsert table = query_test::MakeRecord("/Project/Ammo.frt", reflect::core_types::Get().DataTable, "Document");
	table.SubEntries.push_back(SSubEntryDecl {
		"Rifle556", MakeRowId("Rifle"), reflect::core_types::Get().Unknown, ERecordFlags::PinnedId, {}
	});
	table.SubEntries.push_back(
		SSubEntryDecl { "Gold", MakeRowId("GoldPile"), reflect::core_types::Get().Unknown, ERecordFlags::None, {} });
	AppendRenamedSubAliases(table.Guid, table.SubEntries, table.Aliases);
	add(std::move(table));
	SRecordUpsert engine = query_test::MakeRecord("/Engine/E.png", reflect::core_types::Get().Texture, "Texture");
	engine.Aliases = { SAssetId { MakeGuid(GuidC), 0u } };
	add(std::move(engine));
	store.Commit(std::move(delta));
	const CRegistryView& view = store.Live();

	const MountId project[] = { ProjectMountId };
	const std::vector<SIdLedgerEntry> live = CollectLiveRedirects(view, project);
	ASSERT_EQ(live.size(), 4u);
	const auto count = [&] (EIdLedgerKind Kind)
	{
		return std::count_if(live.begin(), live.end(), [&] (const SIdLedgerEntry& E) { return E.Kind == Kind; });
	};
	EXPECT_EQ(count(EIdLedgerKind::Consolidation), 1);
	EXPECT_EQ(count(EIdLedgerKind::Pin), 1);
	EXPECT_EQ(count(EIdLedgerKind::Alias), 2) << "the renamed sub-asset and the renamed CSV row";
	const SGuid tableGuid = MakeProvisionalGuid("/Project/Ammo.frt");
	const auto pinned =
		std::find_if(live.begin(), live.end(), [] (const SIdLedgerEntry& E) { return E.Kind == EIdLedgerKind::Pin; });
	EXPECT_EQ(pinned->Retired, (SAssetId { tableGuid, MakeRowId("Rifle556") }));
	EXPECT_EQ(pinned->Canonical, (SAssetId { tableGuid, MakeRowId("Rifle") }));

	const std::filesystem::path root = tree.Tree.ProjectDir();
	SIdLedger ledger;
	ASSERT_TRUE(ReadIdLedger(root, ledger));
	EXPECT_FALSE(ledger.bExists);
	const std::optional<SDiagnostic> gap = FindIdLedgerGap(view, project, ledger, "/Project", false);
	ASSERT_TRUE(gap.has_value());
	EXPECT_EQ(gap->Code, Meta010);
	EXPECT_EQ(gap->Severity, ESeverity::Warning);
	EXPECT_EQ(gap->Subject, "/Project");
	EXPECT_EQ(gap->File, IdLedgerFile);
	EXPECT_TRUE(gap->Message.View().Contains("lacks 4")) << gap->Message.CStr();
	EXPECT_TRUE(gap->Message.View().Contains("FRT.bat assets fix")) << gap->Message.CStr();

	CRecordingVcsProvider vcs;
	SIdLedgerUpdate update = UpdateIdLedger(root, view, project, &vcs);
	EXPECT_TRUE(update.Error.IsEmpty()) << update.Error.CStr();
	EXPECT_TRUE(update.bWritten);
	EXPECT_EQ(update.Added, 4u);
	EXPECT_TRUE(vcs.GetWriteCalls().empty()) << "a new file is no CheckOut";
	ASSERT_TRUE(ReadIdLedger(root, ledger));
	EXPECT_EQ(ledger.Entries, live);
	EXPECT_FALSE(FindIdLedgerGap(view, project, ledger, "/Project", false).has_value());
	update = UpdateIdLedger(root, view, project, &vcs);
	EXPECT_FALSE(update.bWritten);
	EXPECT_TRUE(vcs.GetWriteCalls().empty());

	// A second consolidation: appended through the provider, the first four kept (append-only).
	SRegistryDelta second;
	SRecordUpsert again = query_test::MakeRecord("/Project/T.png", reflect::core_types::Get().Texture, "Texture");
	again.Guid = MakeGuid(GuidA);
	again.Aliases = { SAssetId { MakeGuid(GuidC), 0u } };   // B pruned from the meta, C added
	second.RecordUpserts.push_back(std::move(again));
	store.Commit(std::move(second));
	update = UpdateIdLedger(root, store.Live(), project, &vcs);
	EXPECT_EQ(update.Added, 1u);
	const std::vector<CRecordingVcsProvider::SCall> calls = vcs.GetWriteCalls();
	ASSERT_EQ(calls.size(), 1u);
	EXPECT_EQ(calls[0].Name, "CheckOut");
	ASSERT_TRUE(ReadIdLedger(root, ledger));
	EXPECT_EQ(ledger.Entries.size(), 5u) << "the pruned alias stays in the ledger";

	// Malformed: reported, never written over.
	ASSERT_TRUE(platform::WriteFileAtomic(GetIdLedgerPath(root), FStringView("FormatVersion: 1\nEntries: {\n")));
	update = UpdateIdLedger(root, store.Live(), project, &vcs);
	EXPECT_FALSE(update.bWritten);
	EXPECT_FALSE(update.Error.IsEmpty());
	EXPECT_EQ(ReadText(GetIdLedgerPath(root)), "FormatVersion: 1\nEntries: {\n");
}


// ---------------- End to end: the owner's repairs and the registry ----------------


namespace
{
// A project with a texture whose meta consolidates GuidB into GuidA, Safety.IdLedger as given.
struct SLedgerTree : CRulesTree
{
	SLedgerTree (FStringView Name, bool bLedger, bool bAlias = true)
		: CRulesTree(Name)
	{
		WriteEngineRules("FormatVersion: 1\n");
		WriteProjectRules(bLedger ? "FormatVersion: 1\nSafety:\n  IdLedger: true\n" : "FormatVersion: 1\n");
		frt::test::rules::MakeDirectories(Tree.ProjectContent());
		EXPECT_TRUE(platform::WriteFileBytes(Tree.ProjectContent() / "T.png", MakePng(4u)));
		WriteMeta(bAlias);
	}

	void WriteMeta (bool bAlias) const
	{
		WriteProjectContent(
			"T.png.meta",
			bAlias
				? FString::Format("FormatVersion: 1\nGuid: {}\nAliases:\n  - {}\n", GuidA, GuidB).View()
				: FString::Format("FormatVersion: 1\nGuid: {}\n", GuidA).View());
	}

	[[nodiscard]] std::filesystem::path LedgerPath () const { return GetIdLedgerPath(Tree.ProjectDir()); }
};


// The META010 problems the registry holds (the lifecycle runs publish them).
std::vector<SDiagnostic> Meta010Of (const CRegistryView& View)
{
	std::vector<SDiagnostic> found;
	View.ForEachProblem([&] (FStringView, EProblemSource, const SDiagnostic& Diagnostic)
	{
		if (Diagnostic.Code == Meta010)
		{
			found.push_back(Diagnostic);
		}
	});
	return found;
}


struct SLedgerRig
{
	SLedgerRig (const SLedgerTree& Tree, bool bRepairs, bool bWriter, CFileWatcherService* Watcher = nullptr)
		: Pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u })
	{
		Lifecycle.Providers = { { ProjectMountId, &Vcs } };
		Lifecycle.ProjectSalt = FString("Реєстр");
		Lifecycle.bRepairs = bRepairs;
		Desc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
		Desc.Pool = &Pool;
		Desc.bWriter = bWriter;
		Desc.bLoadSnapshots = false;
		Desc.bSnapshotAtShutDown = false;
		Desc.Lifecycle = &Lifecycle;
		Desc.Watcher = Watcher;
		Registry = std::make_unique<CAssetRegistry>(Desc);
		Registry->Start();
		EXPECT_TRUE(Registry->WaitForInitialScan(60.0));
		Now = GetLifecycleNowMs();
		Settle();
	}

	~SLedgerRig () { Registry->ShutDown(); }

	void Settle (uint64 AdvanceMs = 0u)
	{
		Now += AdvanceMs;
		EXPECT_TRUE(Registry->GetRepairs()->Settle(Now, 30.0));
	}

	jobs::CWorkerPool Pool;
	CRecordingVcsProvider Vcs;
	SLifecycleDesc Lifecycle;
	SAssetRegistryDesc Desc;
	std::unique_ptr<CAssetRegistry> Registry;
	uint64 Now = 0u;
};
}


TEST(IdLedgerTest, TheOwnersRepairsAppendTheLedgerWhileAGuestCiRunReaderOrSwitchedOffProjectAppendsNothing)
{
	const MountId project[] = { ProjectMountId };
	{
		const SLedgerTree tree("Власник реєстру", true);
		SLedgerRig rig(tree, true, true);
		rig.Settle(2000u);
		ASSERT_TRUE(std::filesystem::exists(tree.LedgerPath()));
		SIdLedger ledger;
		ASSERT_TRUE(ReadIdLedger(tree.Tree.ProjectDir(), ledger));
		ASSERT_EQ(ledger.Entries.size(), 1u);
		EXPECT_EQ(ledger.Entries[0], Entry(GuidB, 0u, GuidA, 0u, EIdLedgerKind::Consolidation));
		EXPECT_FALSE(FindIdLedgerGap(rig.Registry->Live(), project, ledger, "/Project", false).has_value());
		EXPECT_TRUE(Meta010Of(rig.Registry->Live()).empty()) << "the owner appended: nothing is behind";
	}
	for (const auto& [bRepairs, bWriter, bLedger, name] : {
		std::tuple { false, true, true, "--ci" },
		std::tuple { true, false, true, "reader" },
		std::tuple { true, true, false, "switch off" }
	})
	{
		SCOPED_TRACE(name);
		const SLedgerTree tree(FString::Format("Реєстр {}", name).View(), bLedger);
		SLedgerRig rig(tree, bRepairs, bWriter);
		rig.Settle(2000u);
		EXPECT_FALSE(std::filesystem::exists(tree.LedgerPath()));
		const std::vector<SDiagnostic> reported = Meta010Of(rig.Registry->Live());
		if (bLedger)
		{
			// What `validate` reports for it (N5b), and what the lifecycle run publishes in this process: META010 on /Project.
			SIdLedger ledger;
			ASSERT_TRUE(ReadIdLedger(tree.Tree.ProjectDir(), ledger));
			const std::optional<SDiagnostic> gap =
				FindIdLedgerGap(rig.Registry->Live(), project, ledger, "/Project", false);
			ASSERT_TRUE(gap.has_value());
			EXPECT_EQ(gap->Code, Meta010);
			ASSERT_EQ(reported.size(), 1u);
			EXPECT_EQ(reported[0].Subject, "/Project");
			EXPECT_EQ(reported[0].Severity, ESeverity::Warning);
			EXPECT_TRUE(reported[0].Message.View().Contains("FRT.bat assets fix")) << reported[0].Message.CStr();
		}
		else
		{
			EXPECT_TRUE(reported.empty()) << "Safety.IdLedger off: no ledger is expected";
		}
	}
}

// The check-out is a call to a server, and a sync may write the file meanwhile. An id that is retired stands nowhere else.
TEST(IdLedgerTest, WhatArrivesInTheLedgerDuringTheCheckOutIsKept)
{
	const SIdLedgerEntry before = Entry(GuidC, 1u, GuidC, 2u, EIdLedgerKind::Alias);
	const SIdLedgerEntry theirs = Entry(GuidC, 3u, GuidC, 4u, EIdLedgerKind::Alias);
	const SIdLedgerEntry own = Entry(GuidB, 0u, GuidA, 0u, EIdLedgerKind::Consolidation);
	for (const bool bOwner : { true, false })   // by the owner's repairs, or by whoever calls UpdateIdLedger
	{
		for (const bool bOwnArrives : { false, true })
		{
			SCOPED_TRACE(FString::Format("owner {}, own arrives {}", bOwner, bOwnArrives).CStr());
			const SLedgerTree tree(FString::Format("Синхронізація {} {}", bOwner, bOwnArrives), true, false);
			const auto write = [&tree] (std::vector<SIdLedgerEntry> Entries)
			{
				FString text;
				EXPECT_TRUE(EmitIdLedger(Entries, text));
				EXPECT_TRUE(platform::WriteFileAtomic(tree.LedgerPath(), text.View()));
			};
			write({ before });
			SLedgerRig rig(tree, bOwner, true);
			rig.Vcs.SetDuringNextCheckOut([&]
			{
				write(bOwnArrives ? std::vector { before, theirs, own } : std::vector { before, theirs });
			});
			tree.WriteMeta(true);
			const FString paths[] = { FString("/Project") };
			ASSERT_TRUE(rig.Registry->ScanPathsSynchronous(paths, 30.0));
			if (bOwner)
			{
				rig.Settle(2000u);
			}
			else
			{
				const MountId project[] = { ProjectMountId };
				const SIdLedgerUpdate update =
					UpdateIdLedger(tree.Tree.ProjectDir(), rig.Registry->Live(), project, &rig.Vcs);
				EXPECT_TRUE(update.Error.IsEmpty()) << update.Error.CStr();
				EXPECT_EQ(update.bWritten, !bOwnArrives);
				EXPECT_EQ(update.Added, bOwnArrives ? 0u : 1u);
			}
			SIdLedger ledger;
			ASSERT_TRUE(ReadIdLedger(tree.Tree.ProjectDir(), ledger));
			EXPECT_EQ(ledger.Entries.size(), 3u);
			for (const SIdLedgerEntry& entry : { before, theirs, own })
			{
				EXPECT_NE(std::ranges::find(ledger.Entries, entry), ledger.Entries.end())
					<< (entry == before ? "before" : entry == theirs ? "theirs" : "own");
			}
		}
	}
}

TEST(IdLedgerTest, AReaderSeesMeta010UntilTheLedgerHoldsTheLiveRedirectsAndTheOwnerSeesItWhenItsAppendFails)
{
	// The reader's META010 goes once the ledger holds the entry (its next run of the whole tree); an owner whose append
	// cannot write (Schemas is a file, not a folder) reports META010 with the reason.
	{
		const SLedgerTree tree("Читач реєстру", true);
		SLedgerRig rig(tree, true, false);
		rig.Settle(2000u);
		ASSERT_EQ(Meta010Of(rig.Registry->Live()).size(), 1u);
		FString text;
		ASSERT_TRUE(EmitIdLedger(
			std::vector<SIdLedgerEntry> { Entry(GuidB, 0u, GuidA, 0u, EIdLedgerKind::Consolidation) }, text));
		ASSERT_TRUE(platform::WriteFileAtomic(tree.LedgerPath(), text.View()));
		rig.Registry->GetRepairs()->OnRulesChanged();   // what the watcher's report of the file does (no watcher here)
		rig.Settle(2000u);
		EXPECT_TRUE(Meta010Of(rig.Registry->Live()).empty());
	}
	const SLedgerTree tree("Власник без запису", true);
	ASSERT_TRUE(platform::WriteFileAtomic(tree.LedgerPath().parent_path(), FStringView("not a folder\n")));
	SLedgerRig rig(tree, true, true);
	rig.Settle(2000u);
	const std::vector<SDiagnostic> reported = Meta010Of(rig.Registry->Live());
	ASSERT_EQ(reported.size(), 1u);
	EXPECT_TRUE(reported[0].Message.View().Contains("append failed")) << reported[0].Message.CStr();
}

TEST(IdLedgerTest, TheRegistryReadsTheLedgerAtStartAndWhenTheWatcherReportsItSoAPrunedAliasStillResolves)
{
	// The meta no longer lists B (pruned by hand), but the committed ledger does: B resolves to A through the alias index,
	// flagged; with the switch off the ledger is ignored. A ledger written while the registry runs is read again.
	const SAssetId retired { MakeGuid(GuidB), 0u };
	const SLedgerTree tree("Читання реєстру", true, false);
	FString text;
	ASSERT_TRUE(
		EmitIdLedger(std::vector<SIdLedgerEntry> { Entry(GuidB, 0u, GuidA, 0u, EIdLedgerKind::Consolidation) }, text));
	ASSERT_TRUE(platform::WriteFileAtomic(tree.LedgerPath(), text.View()));
	{
		SLedgerRig rig(tree, false, false);
		bool bRedirected = false;
		const std::optional<SRecordId> found = rig.Registry->Live().Find(retired, &bRedirected);
		ASSERT_TRUE(found.has_value());
		EXPECT_TRUE(bRedirected);
		EXPECT_EQ(*found, registry_test::FindRecord(rig.Registry->Live(), "/Project/T.png"));
	}
	{
		const SLedgerTree off("Вимкнений реєстр", false, false);
		ASSERT_TRUE(platform::WriteFileAtomic(off.LedgerPath(), text.View()));
		SLedgerRig rig(off, false, false);
		EXPECT_FALSE(rig.Registry->Live().Find(retired).has_value()) << "Safety.IdLedger off: the ledger is not read";
	}

	// Through the watcher: the ledger appears while the registry runs.
	const SLedgerTree live("Живий реєстр", true, false);
	frt::test::rules::MakeDirectories(live.LedgerPath().parent_path());
	SFileWatcherSettings settings;
	settings.SettleMs = 50u;
	CFileWatcherService watcher(settings);
	const CMountTable mounts = live.Resolve();
	for (const SMount& mount : mounts.GetMounts())
	{
		watcher.AddMount(mount.ContentDir);
		watcher.AddMount(mount.RulesFile.parent_path());
	}
	watcher.AddMount(live.LedgerPath().parent_path());
	SLedgerRig rig(live, false, false, &watcher);
	EXPECT_FALSE(rig.Registry->Live().Find(retired).has_value());
	ASSERT_TRUE(platform::WriteFileAtomic(live.LedgerPath(), text.View()));
	EXPECT_TRUE(test::WaitUntil([&]
	{
		watcher.Pump();
		rig.Pool.PumpCompletions();
		rig.Registry->Pump();
		return rig.Registry->Live().Find(retired).has_value();
	}, std::chrono::seconds(30))) << "the watcher's change reloads the ledger";
}
