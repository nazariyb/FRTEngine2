// Identity in the registry store, part 2 (Assets/Registry/RegistryDelta.h, design §5.2, §5.3; M4's E4b). The alias
// index answers Find and id edges for a consolidated GUID and a renamed sub-asset's new label, after the canonical
// index and never before it; former paths answer FindByPath and path edges until a file takes the path over; an edge
// resolved through either is flagged (is:redirected) and reported as REF006 on its record, in any commit order. Meta
// copies and tombstones are kept one per GUID, a copy that is not what its hash says is refused, and registering a GUID
// drops its tombstone. All of it survives an image adopted in bulk or replayed, a snapshot (layout 4, METAS as blocks of
// copies; a layout 1 file is not used) and the journal; tombstones older than 30 days are pruned at write. A meta's
// FILES row shares its source's path bytes and takes no name, and keeps its path through all of that. A path edge with a
// label ("file#label") leads where FindByPath of its text leads: the label exact, else the one sub-asset equal to it under the
// fold, whatever comes, goes or is renamed later and in either commit order; another spelling of the label is REF006 as
// another spelling of the file is. The notice of a redirect names the entry it leads to by the label that one has now.
#include <gtest/gtest.h>

#include <algorithm>
#include <random>

#include "../Snapshot/SnapshotTestUtils.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/QueryEngine.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::snapshot_test;


namespace
{
SGuid Guid (FStringView Label)
{
	return MakeTestGuid(Label);
}

// A texture with a meta-given GUID.
SRecordUpsert MakeTexture (SRegistryDelta& Delta, FStringView Path, FStringView GuidLabel)
{
	Delta.FileUpserts.push_back(MakeFile(Path));
	Delta.FileUpserts.back().Meta = SFileMetaState { EMetaState::Paired, 1u };
	SRecordUpsert record = MakeRecord(Path);
	record.Guid = Guid(GuidLabel);
	return record;
}

SEdgeDecl MakeIdEdge (const SAssetId& Target)
{
	SEdgeDecl edge;
	edge.Target = Target;
	edge.Flags = EDepFlags::Declared;
	return edge;
}

// The query's matches as mount paths.
std::vector<FString> Query (const CRegistryView& View, FStringView Text)
{
	std::vector<SRecordId> records;
	EXPECT_TRUE(View.RunText(Text, records).has_value()) << FString(Text).CStr();
	std::vector<FString> paths;
	for (const SRecordId record : records)
	{
		SAssetData data;
		View.GetRecord(record, data);
		paths.push_back(data.MountPath);
	}
	return paths;
}

uint32 CountRef006 (const CRegistryView& View, FStringView Path)
{
	return static_cast<uint32>(GetDiagnostics(View, FindRecord(View, Path), Ref006).size());
}


// A sub-asset of the model below, and the label whose id it keeps after a rename (empty: its own label's).
struct SPart
{
	FStringView Label;
	FStringView IdOf;
};


constexpr FStringLiteral HeroPath = "/Project/Hero.gltf";
constexpr FStringLiteral HeroFormerPath = "/Project/Old/Hero.gltf";
constexpr FStringLiteral UserPath = "/Project/M/user.frtmat.yml";

// The model with these materials, as an importer declares it: a renamed one's new label is an alias. It had another path once,
// and took over the GUID of another model.
void CommitHero (CRegistryStore& Store, std::initializer_list<SPart> Parts, FStringView Path = HeroPath)
{
	SRegistryDelta delta;
	delta.FileUpserts.push_back(MakeFile(Path));
	SRecordUpsert model = MakeRecord(Path, reflect::core_types::Get().Model, "Model.Gltf");
	model.Guid = Guid("hero");
	model.FormerPaths = { FString(HeroFormerPath) };
	for (const SPart& part : Parts)
	{
		model.SubEntries.push_back(SSubEntryDecl {
			FString(part.Label), part.IdOf.IsEmpty() ? 0u : MakeSubId(part.IdOf), reflect::core_types::Get().Material,
			ERecordFlags::None, {}
		});
	}
	AppendRenamedSubAliases(model.Guid, model.SubEntries, model.Aliases);
	model.Aliases.push_back(SAssetId { Guid("absorbed hero"), 0u });
	delta.RecordUpserts.push_back(std::move(model));
	Store.Commit(std::move(delta));
}

// The messages of a record's REF006, in its edges' order.
std::vector<FString> GetNotices (const CRegistryView& View, FStringView Path = UserPath)
{
	std::vector<FString> texts;
	for (const SDiagnostic& diagnostic : GetDiagnostics(View, FindRecord(View, Path), Ref006))
	{
		texts.push_back(diagnostic.Message);
	}
	return texts;
}

// For each path edge of UserPath, by its text: the label of the sub-asset or row it leads to, "-" for the file's own record (it
// has none the text means), "?" for no record. Every edge leads where FindByPath of its text does, and where that finds
// nothing keeps the id the label gives; a store that adopts the view's image (a start from the snapshot) says the same.
std::vector<FString> GetLabelTargets (const CRegistryStore& Store, const std::vector<FString>& Paths)
{
	const auto read = [&Paths] (const CRegistryView& View)
	{
		std::vector<FString> targets;
		const std::vector<SDependencyView> edges = GetDependencies(View, FindRecord(View, UserPath));
		EXPECT_EQ(edges.size(), Paths.size());
		for (const FString& text : Paths)
		{
			const auto it = std::find_if(
				edges.begin(), edges.end(), [&] (const SDependencyView& Edge) { return Edge.TargetPath == text; });
			if (it == edges.end())
			{
				targets.push_back("no edge");
				continue;
			}
			const SDependencyView& edge = *it;
			SAssetData data;
			if (!edge.To.IsValid() || !View.GetRecord(edge.To, data))
			{
				targets.push_back("?");
				continue;
			}
			const std::optional<SRecordId> found = View.FindByPath(text);
			if (found)
			{
				SAssetData expected;
				EXPECT_TRUE(View.GetRecord(*found, expected));
				EXPECT_EQ(edge.To, *found) << text.CStr() << ": the edge leads to " << data.MountPath.CStr()
					<< ", the path to " << expected.MountPath.CStr();
				EXPECT_EQ(edge.TargetId, expected.Id) << text.CStr();
			}
			else
			{
				const FString label(text.View().RightChop(text.View().Find('#') + 1u));
				EXPECT_FALSE(edge.To.IsSubEntry())
					<< text.CStr() << " names no sub-asset, and the edge leads to " << data.MountPath.CStr();
				EXPECT_EQ(edge.TargetSub, MakeLabelSubId(label)) << text.CStr();
			}
			targets.push_back(
				edge.To.IsSubEntry()
					? FString(data.MountPath.View().RightChop(data.MountPath.View().Find('#') + 1u))
					: FString("-"));
			const std::vector<SRecordId> referencers = GetReferencers(View, edge.To);
			EXPECT_TRUE(std::any_of(
				referencers.begin(), referencers.end(), [&] (SRecordId Source) { return Source == edge.From; }))
				<< text.CStr();
		}
		return targets;
	};
	std::vector<FString> targets = read(Store.Live());
	CRegistryStore adopted;
	adopted.AdoptImage(Store.Live().ExportImage({}), 5u);
	EXPECT_FALSE(adopted.GetLastCommitStats().bReplayedImage);
	EXPECT_EQ(read(adopted.Live()), targets) << "a start from the snapshot";
	EXPECT_EQ(GetNotices(adopted.Live()), GetNotices(Store.Live())) << "a start from the snapshot";
	return targets;
}

std::vector<FString> Texts (std::initializer_list<FStringView> Views)
{
	return std::vector<FString>(Views.begin(), Views.end());
}
}


// ---------------- The alias index ----------------

TEST(RegistryIdentityTest, AConsolidatedGuidResolvesFindAndIdEdgesUntilARecordHoldsItItself)
{
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	SRecordUpsert rock = MakeTexture(delta, "/Project/T/Rock.png", "rock");
	rock.Aliases = { SAssetId { Guid("pebble"), 0u } };
	delta.RecordUpserts.push_back(std::move(rock));
	delta.FileUpserts.push_back(MakeFile("/Project/M/m.frtmat.yml"));
	SRecordUpsert material =
		MakeRecord("/Project/M/m.frtmat.yml", reflect::core_types::Get().Material, "Material.Legacy");
	material.Edges = { MakeIdEdge(SAssetId { Guid("pebble"), 0u }) };
	delta.RecordUpserts.push_back(std::move(material));
	store.Commit(std::move(delta));

	const CRegistryView& view = store.Live();
	const SRecordId rockRecord = FindRecord(view, "/Project/T/Rock.png");
	bool bRedirected = false;
	EXPECT_EQ(view.Find(SAssetId { Guid("pebble"), 0u }, &bRedirected), std::optional<SRecordId>(rockRecord));
	EXPECT_TRUE(bRedirected);
	EXPECT_EQ(view.Find(SAssetId { Guid("rock"), 0u }, &bRedirected), std::optional<SRecordId>(rockRecord));
	EXPECT_FALSE(bRedirected);
	std::vector<SDependencyView> edges = GetDependencies(view, FindRecord(view, "/Project/M/m.frtmat.yml"));
	ASSERT_EQ(edges.size(), 1u);
	EXPECT_EQ(edges[0].To, rockRecord);
	EXPECT_TRUE(edges[0].bRedirected);
	EXPECT_EQ(edges[0].TargetId, (SAssetId { Guid("pebble"), 0u })) << "a Guid edge keeps its id as declared";
	EXPECT_EQ(CountRef006(view, "/Project/M/m.frtmat.yml"), 1u);
	EXPECT_EQ(Query(view, "is:redirected"), std::vector<FString> { "/Project/M/m.frtmat.yml" });
	EXPECT_EQ(GetReferencers(view, rockRecord).size(), 1u);

	// A record that holds the GUID itself wins: the canonical index first.
	SRegistryDelta pebble;
	pebble.RecordUpserts.push_back(MakeTexture(pebble, "/Project/T/Pebble.png", "pebble"));
	store.Commit(std::move(pebble));
	edges = GetDependencies(store.Live(), FindRecord(store.Live(), "/Project/M/m.frtmat.yml"));
	EXPECT_EQ(edges[0].To, FindRecord(store.Live(), "/Project/T/Pebble.png"));
	EXPECT_FALSE(edges[0].bRedirected);
	EXPECT_EQ(CountRef006(store.Live(), "/Project/M/m.frtmat.yml"), 0u);
	EXPECT_TRUE(Query(store.Live(), "is:redirected").empty());

	// Gone again, and the alias dropped from the meta: nothing resolves the id.
	SRegistryDelta drop;
	drop.FileRemoves = { "/Project/T/Pebble.png" };
	SRecordUpsert again = MakeTexture(drop, "/Project/T/Rock.png", "rock");
	drop.RecordUpserts.push_back(std::move(again));
	store.Commit(std::move(drop));
	edges = GetDependencies(store.Live(), FindRecord(store.Live(), "/Project/M/m.frtmat.yml"));
	EXPECT_TRUE(HasAnyFlags(edges[0].Flags, EDepFlags::Unresolved));
	EXPECT_FALSE(store.Live().Find(SAssetId { Guid("pebble"), 0u }).has_value());
}

TEST(RegistryIdentityTest, ARenamedSubAssetsNewLabelResolvesToTheSubEntryThatKeptTheOldId)
{
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	delta.FileUpserts.push_back(MakeFile("/Project/Box.gltf"));
	SRecordUpsert model = MakeRecord("/Project/Box.gltf", reflect::core_types::Get().Model, "Model.Gltf");
	model.Guid = Guid("box");
	model.SubEntries.push_back(SSubEntryDecl {
		"mesh:Torso", MakeSubId("mesh:Body"), reflect::core_types::Get().Mesh, ERecordFlags::None, {}
	});
	AppendRenamedSubAliases(model.Guid, model.SubEntries, model.Aliases);
	ASSERT_EQ(model.Aliases, (std::vector<SAssetId> { SAssetId { Guid("box"), MakeSubId("mesh:Torso") } }));
	delta.RecordUpserts.push_back(std::move(model));
	delta.FileUpserts.push_back(MakeFile("/Project/M/m.frtmat.yml"));
	SRecordUpsert material =
		MakeRecord("/Project/M/m.frtmat.yml", reflect::core_types::Get().Material, "Material.Legacy");
	material.Edges = {
		MakeIdEdge(SAssetId { Guid("box"), MakeSubId("mesh:Torso") }),
		MakeIdEdge(SAssetId { Guid("box"), MakeSubId("mesh:Body") }), MakePathEdge("/Project/Box.gltf#mesh:Torso")
	};
	delta.RecordUpserts.push_back(std::move(material));
	store.Commit(std::move(delta));

	const CRegistryView& view = store.Live();
	const SRecordId torso = FindRecord(view, "/Project/Box.gltf#mesh:Torso");
	ASSERT_TRUE(torso.IsValid());
	bool bRedirected = false;
	EXPECT_EQ(
		view.Find(SAssetId { Guid("box"), MakeSubId("mesh:Torso") }, &bRedirected), std::optional<SRecordId>(torso));
	EXPECT_TRUE(bRedirected);
	EXPECT_EQ(
		view.Find(SAssetId { Guid("box"), MakeSubId("mesh:Body") }, &bRedirected), std::optional<SRecordId>(torso));
	EXPECT_FALSE(bRedirected) << "the id it kept is its own";
	const std::vector<SDependencyView> edges = GetDependencies(view, FindRecord(view, "/Project/M/m.frtmat.yml"));
	ASSERT_EQ(edges.size(), 3u);
	uint32 redirected = 0u;
	for (const SDependencyView& edge : edges)
	{
		EXPECT_EQ(edge.To, torso) << FString(edge.TargetPath).CStr();
		EXPECT_EQ(edge.TargetSub, MakeSubId("mesh:Body"));
		redirected += edge.bRedirected ? 1u : 0u;
	}
	EXPECT_EQ(redirected, 1u) << "a path names the label it has, and the kept id is the sub-entry's own";
	EXPECT_EQ(GetReferencers(view, torso).size(), 3u);
	EXPECT_EQ(CountRef006(view, "/Project/M/m.frtmat.yml"), 1u);

	// A dump pins the alias line and the redirected edge.
	const FString dump = Dump(view);
	EXPECT_TRUE(dump.View().Contains(
		FString::Format("    alias {{{}}}#{:016x}\n", Guid("box").ToString(), MakeSubId("mesh:Torso")).View()))
		<< dump.CStr();
	EXPECT_TRUE(dump.View().Contains(FStringView(" flags=Declared Resolved redirected\n"))) << dump.CStr();
}

// ---------------- Labels in another case ----------------

// "file#label" means one sub-asset, whoever reads it: an edge's target follows FindByPath through every change of the file's
// sub-assets. Seen failing with an edge's label compared byte for byte (every row but the exact ones led to the file's own
// record), and, for a label renamed in place, with only a rewritten list of sub-assets resolving the edges again.
TEST(RegistryIdentityTest, APathEdgesLabelLeadsWhereFindByPathLeadsWhateverComesOrGoes)
{
	const std::vector<FString> paths = Texts({
		"/Project/Hero.gltf#material:Oak", "/Project/Hero.gltf#material:oak", "/project/HERO.gltf#MATERIAL:OAK",
		"/Project/Old/Hero.gltf#material:oak", "/Project/Hero.gltf#material:pine",
		"/Project/Hero.gltf#material:Pine", "/Project/Hero.gltf#material:кора", "/Project/Hero.gltf#material:Elm",
		"/Project/Hero.gltf"
	});
	CRegistryStore store;
	store.Commit(MakeMountsDelta());
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(MakeFile(UserPath));
		SRecordUpsert& user = delta.RecordUpserts.emplace_back(
			MakeRecord(UserPath, reflect::core_types::Get().Material, "Material.Legacy"));
		for (const FString& path : paths)
		{
			user.Edges.push_back(MakePathEdge(path));
		}
		store.Commit(std::move(delta));
	}
	EXPECT_EQ(GetLabelTargets(store, paths), Texts({ "?", "?", "?", "?", "?", "?", "?", "?", "?" }))
		<< "no such file yet";

	// The file comes after the references.
	CommitHero(store, { { "material:Oak" }, { "material:Pine" }, { "material:PINE" }, { "material:Кора" } });
	EXPECT_EQ(
		GetLabelTargets(store, paths),
		Texts({
			"material:Oak", "material:Oak", "material:Oak", "material:Oak", "-", "material:Pine", "material:Кора", "-",
			"-"
		}))
		<< "pine is two of them but for the case, and none is called Elm";
	const SRecordId oak = FindRecord(store.Live(), "/Project/Hero.gltf#material:Oak");
	EXPECT_EQ(GetReferencers(store.Live(), oak).size(), 4u);
	EXPECT_EQ(
		Query(store.Live(), "ref:\"/Project/Hero.gltf#material:Oak\""), std::vector<FString> { FString(UserPath) });

	// Oak goes, and one of the two Pines: the edges by the fold let go of the one and find the other.
	CommitHero(store, { { "material:PINE" }, { "material:Кора" } });
	EXPECT_EQ(
		GetLabelTargets(store, paths),
		Texts({ "-", "-", "-", "-", "material:PINE", "material:PINE", "material:Кора", "-", "-" }));

	// Кора and PINE are renamed in place: the same ids in the same order under other labels.
	CommitHero(store, { { "material:elm", "material:PINE" }, { "material:Oak", "material:Кора" } });
	EXPECT_EQ(
		GetLabelTargets(store, paths),
		Texts({ "material:Oak", "material:Oak", "material:Oak", "material:Oak", "-", "-", "-", "material:elm", "-" }))
		<< "the new labels in any case; the old one in its own case is the id's, which no text here has";

	// And back, in place too.
	CommitHero(store, { { "material:PINE" }, { "material:Кора" } });
	EXPECT_EQ(
		GetLabelTargets(store, paths),
		Texts({ "-", "-", "-", "-", "material:PINE", "material:PINE", "material:Кора", "-", "-" }));

	// A twin of the one the fold found comes: neither is meant any more.
	CommitHero(
		store,
		{ { "material:PINE" }, { "material:Кора" }, { "material:pInE" }, { "material:OAK" }, { "material:oaK" } });
	EXPECT_EQ(GetLabelTargets(store, paths), Texts({ "-", "-", "-", "-", "-", "-", "material:Кора", "-", "-" }));

	// The same file, committed before the references.
	CRegistryStore other;
	other.Commit(MakeMountsDelta());
	CommitHero(other, { { "material:Oak" }, { "material:Bark", "material:Pine" } });
	SRegistryDelta delta;
	AddMaterial(
		delta, UserPath,
		{
			"/Project/Hero.gltf#material:OAK", "/Project/Hero.gltf#material:bark", "/Project/Hero.gltf#material:Pine",
			"/Project/Hero.gltf#material:pine"
		});
	other.Commit(std::move(delta));
	EXPECT_EQ(
		GetLabelTargets(
			other,
			Texts({
				"/Project/Hero.gltf#material:OAK", "/Project/Hero.gltf#material:bark",
				"/Project/Hero.gltf#material:Pine", "/Project/Hero.gltf#material:pine"
			})),
		Texts({ "material:Oak", "material:Bark", "material:Bark", "-" }))
		<< "the label it had before leads to it by its id, so in its own case alone";
}

// A table's row by path: its key byte for byte, or the key it had before where its id is that key's. Its key changed in place
// (a row pinned by its $id) resolves the edges again as a label's does. Seen failing with only a rewritten list of sub-entries
// resolving them: the edge of the old key went on leading to the row, and the new key's to the table.
TEST(RegistryIdentityTest, APathEdgeToARowFollowsTheRowsKeyChangedInPlace)
{
	const std::vector<FString> paths =
		Texts({ "/Project/T.frt#Sword", "/Project/T.frt#sword", "/Project/T.frt#Blade", "/Project/T.frt#Bow" });
	CRegistryStore store;
	store.Commit(MakeMountsDelta());
	const auto commitTable = [&store] (FStringView Pinned, FStringView Renamed)
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(MakeFile("/Project/T.frt"));
		SRecordUpsert table = MakeRecord("/Project/T.frt", reflect::core_types::Get().DataTable, "Document");
		table.SubEntries.push_back(
			SSubEntryDecl { FString(Pinned), 1000u, reflect::core_types::Get().Material, ERecordFlags::None, {} });
		table.SubEntries.push_back(SSubEntryDecl {
			FString(Renamed), MakeRowId("Bow"), reflect::core_types::Get().Material, ERecordFlags::None, {}
		});
		AppendRenamedSubAliases(table.Guid, table.SubEntries, table.Aliases);
		delta.RecordUpserts.push_back(std::move(table));
		store.Commit(std::move(delta));
	};
	commitTable("Sword", "Bow");
	SRegistryDelta delta;
	AddMaterial(
		delta, UserPath,
		{ "/Project/T.frt#Sword", "/Project/T.frt#sword", "/Project/T.frt#Blade", "/Project/T.frt#Bow" });
	store.Commit(std::move(delta));
	EXPECT_EQ(GetLabelTargets(store, paths), Texts({ "Sword", "-", "-", "Bow" }));
	commitTable("Blade", "Longbow");
	EXPECT_EQ(GetLabelTargets(store, paths), Texts({ "-", "-", "Blade", "Longbow" }))
		<< "the pin of the first is no key's id, that of the second is Bow's";
}

// A label in another case is said as a file's path in another case is: REF006 on the record that has the reference, and the
// notice of a lookup. Seen failing with only the file's part compared (no REF006), and with the message of a reference that
// still leads to the same sub-asset kept as it was (a rename from Oak to OAK left "material:Oak" in it).
TEST(RegistryIdentityTest, ALabelInAnotherCaseIsReportedAsAPathInAnotherCaseIs)
{
	CRegistryStore store;
	store.Commit(MakeMountsDelta());
	CommitHero(store, { { "material:Oak" }, { "material:Pine" } });
	const auto messages = [&store] (FStringView Text)
	{
		SRegistryDelta delta;
		AddMaterial(delta, UserPath, { Text });
		store.Commit(std::move(delta));
		std::vector<FString> texts;
		for (const SDiagnostic& diagnostic : GetDiagnostics(store.Live(), FindRecord(store.Live(), UserPath), Ref006))
		{
			EXPECT_EQ(diagnostic.Severity, ESeverity::Info);
			EXPECT_EQ(diagnostic.FieldPath, "albedo.texture");
			texts.push_back(diagnostic.Message);
		}
		SDiagnostic notice;
		EXPECT_TRUE(store.Live().FindByPath(Text, nullptr, &notice).has_value()) << FString(Text).CStr();
		EXPECT_EQ(notice.Code, texts.empty() ? 0u : Ref006)
			<< FString(Text).CStr() << ": the lookup says it when the edge does";
		EXPECT_EQ(notice.Subject, texts.empty() ? FStringView() : FStringView(HeroPath)) << FString(Text).CStr();
		return texts;
	};
	EXPECT_TRUE(messages("/Project/Hero.gltf#material:Oak").empty());
	EXPECT_EQ(
		messages("/Project/hero.gltf"),
		std::vector<FString> {
			"reference '/Project/hero.gltf' resolves to '/Project/Hero.gltf', which is spelled "
			"differently on disk"
		});
	EXPECT_EQ(
		messages("/Project/hero.gltf#material:Oak"),
		std::vector<FString> {
			"reference '/Project/hero.gltf#material:Oak' resolves to "
			"'/Project/Hero.gltf#material:Oak', which is spelled differently on disk"
		});
	EXPECT_EQ(
		messages("/Project/Hero.gltf#material:oak"),
		std::vector<FString> {
			"reference '/Project/Hero.gltf#material:oak' resolves to "
			"'/Project/Hero.gltf#material:Oak', which is spelled differently on disk"
		});
	EXPECT_TRUE(Query(store.Live(), "is:redirected").empty())
		<< "no redirect, so nothing for 'resave --redirected' to write";
	SDiagnostic notice;
	(void)store.Live().FindByPath("/Project/Hero.gltf#material:oak", nullptr, &notice);
	EXPECT_EQ(notice.Message, "'material:oak' is spelled 'material:Oak' in the file");

	// The same sub-asset under another spelling of its label: the message follows it.
	CommitHero(store, { { "material:OAK", "material:Oak" }, { "material:Pine" } });
	const std::vector<SDiagnostic> now = GetDiagnostics(store.Live(), FindRecord(store.Live(), UserPath), Ref006);
	ASSERT_EQ(now.size(), 1u);
	EXPECT_EQ(
		now[0].Message,
		"reference '/Project/Hero.gltf#material:oak' resolves to '/Project/Hero.gltf#material:OAK', which is spelled "
		"differently on disk");
	EXPECT_EQ(GetLabelTargets(store, Texts({ "/Project/Hero.gltf#material:oak" })), Texts({ "material:OAK" }));
	EXPECT_EQ(messages("/Project/Hero.gltf#material:Oak").size(), 1u)
		<< "the label it had before, which is its label in another case";
	CommitHero(store, { { "material:oak", "material:Oak" }, { "material:Pine" } });
	EXPECT_TRUE(messages("/Project/Hero.gltf#material:oak").empty());
	CommitHero(store, { { "material:Elm", "material:Oak" }, { "material:Pine" } });
	EXPECT_TRUE(messages("/Project/Hero.gltf#material:Oak").empty())
		<< "the label a renamed one had before is no spelling of its label";
}

// The notice of a redirect names the entry it leads to by the label that one has now, whichever way it goes: through the file's
// former path, the GUID of a model this one absorbed, a row's former key. Each target stays the same (the entry keeps its id), so
// only the referencing record's problems can follow. Seen failing with only targets that resolve anew looked at: all three
// went on naming Oak and Blade.
TEST(RegistryIdentityTest, TheNoticeOfARedirectNamesTheEntryItLeadsToAsItIsCalledNow)
{
	constexpr FStringLiteral ByPath = "/Project/M/ByPath.frtmat.yml";
	constexpr FStringLiteral ById = "/Project/M/ById.frtmat.yml";
	constexpr FStringLiteral ByName = "/Project/M/ByName.frtmat.yml";
	CRegistryStore store;
	store.Commit(MakeMountsDelta());
	const auto commitTable = [&store] (FStringView Key)
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(MakeFile("/Project/T.frt"));
		SRecordUpsert table = MakeRecord("/Project/T.frt", reflect::core_types::Get().DataTable, "Document");
		table.SubEntries.push_back(SSubEntryDecl {
			FString(Key), MakeRowId("Sword"), reflect::core_types::Get().Material, ERecordFlags::PinnedId, {}
		});
		AppendRenamedSubAliases(table.Guid, table.SubEntries, table.Aliases);
		delta.RecordUpserts.push_back(std::move(table));
		store.Commit(std::move(delta));
	};
	const SAssetId absorbed { Guid("absorbed hero"), MakeSubId("material:Oak") };
	CommitHero(store, { { "material:Oak" }, { "material:Pine" } });
	commitTable("Blade");
	{
		// Each in a record of its own: one that is looked at again takes every notice of its record along.
		SEdgeDecl byName;
		byName.TargetName = "DataTable:T#Sword";
		byName.Flags = EDepFlags::Declared | EDepFlags::Row;
		SRegistryDelta delta;
		for (const auto& [path, edge] : {
			std::pair<FStringView, SEdgeDecl>(ByPath, MakePathEdge("/Project/Old/Hero.gltf#material:Oak")),
			std::pair<FStringView, SEdgeDecl>(ById, MakeIdEdge(absorbed)),
			std::pair<FStringView, SEdgeDecl>(ByName, byName)
		})
		{
			delta.FileUpserts.push_back(MakeFile(path));
			delta.RecordUpserts.emplace_back(MakeRecord(path, reflect::core_types::Get().Material, "Material.Legacy"))
				.Edges.push_back(edge);
		}
		store.Commit(std::move(delta));
	}
	const auto read = [&] (const CRegistryView& View)
	{
		std::vector<FString> notices;
		for (const FStringView path : { FStringView(ByPath), FStringView(ById), FStringView(ByName) })
		{
			for (const FString& notice : GetNotices(View, path))
			{
				notices.push_back(notice);
			}
		}
		return notices;
	};
	const auto expectNotices = [&] (FStringView Label, FStringView Key, const char* What)
	{
		const std::vector<FString> expected = {
			FString::Format(
				"reference '/Project/Old/Hero.gltf' resolves to '/Project/Hero.gltf#{}' through its former path (FormerPaths)",
				Label),
			FString::Format(
				"reference '{{{}}}#{:016x}' resolves to '/Project/Hero.gltf#{}' through a consolidated GUID (Aliases)",
				absorbed.Guid.ToString(), absorbed.SubId, Label),
			FString::Format(
				"reference 'DataTable:T#Sword' resolves to '/Project/T.frt#{}' through the row's $id pin (a renamed row keeps its old id)",
				Key)
		};
		EXPECT_EQ(read(store.Live()), expected) << What;
		CRegistryStore adopted;
		adopted.AdoptImage(store.Live().ExportImage({}), 5u);
		EXPECT_FALSE(adopted.GetLastCommitStats().bReplayedImage);
		EXPECT_EQ(read(adopted.Live()), expected) << What << ", a start from the snapshot";
	};
	expectNotices("material:Oak", "Blade", "as they were committed");
	CommitHero(store, { { "material:Elm", "material:Oak" }, { "material:Pine" } });
	commitTable("Dagger");
	expectNotices("material:Elm", "Dagger", "renamed in place: the same ids in the same order");
	CommitHero(store, { { "material:Ash", "material:Oak" } });
	expectNotices("material:Ash", "Dagger", "renamed in a list that lost another");
}

// ---------------- Former paths ----------------

TEST(RegistryIdentityTest, AFormerPathResolvesPathEdgesAndFindByPathUntilAFileTakesThePathOver)
{
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	AddMaterial(delta, "/Project/M/m.frtmat.yml", { "/Project/T/old.png", "/Project/T/Old.png#mip:0" });
	SRecordUpsert moved = MakeTexture(delta, "/Project/T/Moved.png", "moved");
	moved.FormerPaths = { "/Project/T/Old.png", "/Project/T/OLD.png", "/Project/T/Moved.png" };
	delta.RecordUpserts.push_back(std::move(moved));
	store.Commit(std::move(delta));

	const CRegistryView& view = store.Live();
	const SRecordId record = FindRecord(view, "/Project/T/Moved.png");
	std::vector<FString> formerPaths;
	view.ForEachFormerPath(record, [&] (FStringView Path) { formerPaths.emplace_back(Path); });
	EXPECT_EQ(formerPaths, std::vector<FString> { "/Project/T/Old.png" })
		<< "one per path under the fold, never its own";
	SDiagnostic notice;
	EXPECT_EQ(view.FindByPath("/Project/t/old.png", nullptr, &notice), std::optional<SRecordId>(record));
	EXPECT_EQ(notice.Code, Ref006);
	EXPECT_EQ(notice.Severity, ESeverity::Info);
	EXPECT_EQ(notice.Subject, "/Project/T/Moved.png");
	EXPECT_EQ(view.FindByPath("/Project/T/Moved.png", nullptr, &notice), std::optional<SRecordId>(record));
	EXPECT_EQ(notice.Code, 0u);
	EXPECT_EQ(view.FindByPath("/Project/T/moved.png", nullptr, &notice), std::optional<SRecordId>(record));
	EXPECT_EQ(notice.Code, Ref006) << "another spelling of a current path";

	const std::vector<SDependencyView> edges = GetDependencies(view, FindRecord(view, "/Project/M/m.frtmat.yml"));
	ASSERT_EQ(edges.size(), 2u);
	for (const SDependencyView& edge : edges)
	{
		EXPECT_EQ(edge.To, record) << FString(edge.TargetPath).CStr();
		EXPECT_TRUE(edge.bRedirected);
	}
	const std::vector<SDiagnostic> notices = GetDiagnostics(view, FindRecord(view, "/Project/M/m.frtmat.yml"), Ref006);
	ASSERT_EQ(notices.size(), 2u);
	EXPECT_TRUE(notices[0].Message.View().Contains(FStringView("FormerPaths"))) << notices[0].Message.CStr();
	EXPECT_EQ(Query(view, "is:redirected"), std::vector<FString> { "/Project/M/m.frtmat.yml" });

	// A file now at the old path takes the references over; when it goes, the former path answers again.
	SRegistryDelta takeOver;
	AddTexture(takeOver, "/Project/T/Old.png");
	store.Commit(std::move(takeOver));
	EXPECT_EQ(
		GetDependencies(store.Live(), FindRecord(store.Live(), "/Project/M/m.frtmat.yml"))[0].To,
		FindRecord(store.Live(), "/Project/T/Old.png"));
	EXPECT_EQ(CountRef006(store.Live(), "/Project/M/m.frtmat.yml"), 1u) << "only the spelling differs now";
	EXPECT_TRUE(Query(store.Live(), "is:redirected").empty());
	SRegistryDelta remove;
	remove.FileRemoves = { "/Project/T/Old.png" };
	store.Commit(std::move(remove));
	EXPECT_EQ(
		GetDependencies(store.Live(), FindRecord(store.Live(), "/Project/M/m.frtmat.yml"))[0].To,
		FindRecord(store.Live(), "/Project/T/Moved.png"));

	// The meta forgets the path: the references are unresolved.
	SRegistryDelta forget;
	forget.RecordUpserts.push_back(MakeTexture(forget, "/Project/T/Moved.png", "moved"));
	store.Commit(std::move(forget));
	EXPECT_TRUE(HasAnyFlags(
		GetDependencies(store.Live(), FindRecord(store.Live(), "/Project/M/m.frtmat.yml"))[0].Flags,
		EDepFlags::Unresolved));
	EXPECT_FALSE(store.Live().FindByPath("/Project/T/Old.png").has_value());
}

TEST(RegistryIdentityTest, RedirectsResolveAlikeInAnyCommitOrder)
{
	std::vector<SRegistryDelta> content;
	{
		SRegistryDelta& moved = content.emplace_back();
		SRecordUpsert record = MakeTexture(moved, "/Project/T/Moved.png", "moved");
		record.Aliases = { SAssetId { Guid("absorbed"), 0u } };
		record.FormerPaths = { "/Project/T/Old.png" };
		moved.RecordUpserts.push_back(std::move(record));
	}
	{
		SRegistryDelta& material = content.emplace_back();
		AddMaterial(material, "/Project/M/m.frtmat.yml", { "/Project/T/OLD.png" });
		material.RecordUpserts.back().Edges.push_back(MakeIdEdge(SAssetId { Guid("absorbed"), 0u }));
	}
	content.emplace_back().FolderUpserts.push_back(SFolderUpsert { "/Project/Empty" });
	{
		SRegistryDelta& other = content.emplace_back();
		AddTexture(other, "/Project/T/Other.png");
	}
	const auto dumpOf = [&] (std::span<const uint32> Order)
	{
		CRegistryStore store;
		store.Commit(MakeMountsDelta());
		for (const uint32 index : Order)
		{
			store.Commit(SRegistryDelta(content[index]));
		}
		return Dump(store.Live());
	};
	std::vector<uint32> order(content.size());
	for (uint32 i = 0u; i < order.size(); ++i)
	{
		order[i] = i;
	}
	const FString reference = dumpOf(order);
	EXPECT_TRUE(reference.View().Contains(FStringView("Resolved redirected"))) << reference.CStr();
	EXPECT_TRUE(reference.View().Contains(FStringView("    formerpath /Project/T/Old.png\n"))) << reference.CStr();
	std::mt19937 random(4321u);
	for (uint32 attempt = 0u; attempt < 6u; ++attempt)
	{
		std::shuffle(order.begin(), order.end(), random);
		EXPECT_EQ(dumpOf(order), reference);
	}
}

// ---------------- Meta copies and tombstones ----------------

TEST(RegistryIdentityTest, MetaCopiesAndTombstonesAreKeptOnePerGuidAndARegisteredGuidDropsItsTombstone)
{
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	delta.MetaCopies.push_back(MakeMetaCopy(Guid("rock"), "/Project/T/Rock.png"));
	SMetaCopy forged = MakeMetaCopy(Guid("forged"), "/Project/T/Forged.png");
	forged.Hash ^= 1u;
	delta.MetaCopies.push_back(forged);
	delta.Tombstones.push_back(
		STombstone { Guid("rock"), "/Project/T/Rock.png", hash::HashContent(FStringView("a").AsBytes()), {}, 100 });
	delta.Tombstones.push_back(STombstone { Guid("gone"), "/Project/T/Gone.png", {}, {}, 200 });
	store.Commit(std::move(delta));
	const CRegistryView& view = store.Live();
	EXPECT_EQ(view.GetMetaCopyCount(), 1u);
	ASSERT_TRUE(view.FindMetaCopy(Guid("rock")).has_value());
	EXPECT_EQ(view.FindMetaCopy(Guid("rock"))->SourcePath, "/Project/T/Rock.png");
	EXPECT_FALSE(view.FindMetaCopy(Guid("forged")).has_value()) << "a copy is verified against its hash";
	EXPECT_EQ(view.GetTombstoneCount(), 2u);

	// A later copy or tombstone of a GUID replaces it.
	SRegistryDelta later;
	SMetaCopy moved = MakeMetaCopy(Guid("rock"), "/Project/Moved/Rock.png");
	later.MetaCopies.push_back(moved);
	later.Tombstones.push_back(STombstone { Guid("gone"), "/Project/T/Gone again.png", {}, {}, 300 });
	store.Commit(std::move(later));
	EXPECT_EQ(store.Live().GetMetaCopyCount(), 1u);
	EXPECT_EQ(store.Live().FindMetaCopy(Guid("rock"))->SourcePath, "/Project/Moved/Rock.png");
	EXPECT_EQ(store.Live().GetTombstoneCount(), 2u);
	EXPECT_EQ(store.Live().FindTombstone(Guid("gone"))->LastPath, "/Project/T/Gone again.png");
	EXPECT_EQ(store.Live().FindTombstone(Guid("gone"))->RemovedFileTime, 300);

	// A record of the GUID: its tombstone goes; a removal and an add of one GUID in one delta (a move) leaves none.
	SRegistryDelta back;
	back.RecordUpserts.push_back(MakeTexture(back, "/Project/T/Rock.png", "rock"));
	store.Commit(std::move(back));
	EXPECT_FALSE(store.Live().FindTombstone(Guid("rock")).has_value());
	SRegistryDelta move;
	move.FileRemoves = { "/Project/T/Rock.png" };
	move.Tombstones.push_back(STombstone { Guid("rock"), "/Project/T/Rock.png", {}, {}, 400 });
	move.RecordUpserts.push_back(MakeTexture(move, "/Project/U/Rock.png", "rock"));
	store.Commit(std::move(move));
	EXPECT_FALSE(store.Live().FindTombstone(Guid("rock")).has_value());

	// The copy of a GUID a live record holds is not removed; once no record holds it, it is.
	SRegistryDelta removes;
	removes.MetaCopyRemoves = { Guid("rock"), Guid("never") };
	removes.TombstoneRemoves = { Guid("gone") };
	store.Commit(std::move(removes));
	EXPECT_EQ(store.Live().GetMetaCopyCount(), 1u) << "/Project/U/Rock.png holds the GUID";
	EXPECT_EQ(store.Live().GetTombstoneCount(), 0u);
	EXPECT_TRUE(Dump(store.Live()).View().Contains(FStringView("/Project/U/Rock.png")))
		<< "tombstones and copies never reach a dump";
	EXPECT_FALSE(Dump(store.Live()).View().Contains(FStringView("Gone"))) << Dump(store.Live()).CStr();
	SRegistryDelta gone;
	gone.FileRemoves = { "/Project/U/Rock.png" };
	gone.MetaCopyRemoves = { Guid("rock") };
	store.Commit(std::move(gone));
	EXPECT_EQ(store.Live().GetMetaCopyCount(), 0u);
}

// An asset moved with its meta from /Project to a plugin while the editor was closed: the two mounts' passes commit in
// either order (each from the view it began with), and a journal replays another file's part of the removal (its
// GUID-only removes) last. Every order gives one dump, no tombstone and the plugin's copy, as an adoption of it does.
TEST(RegistryIdentityTest, AMoveAcrossMountsKeepsOneIdentityStateInAnyCommitOrder)
{
	const auto base = []
	{
		SRegistryDelta delta = MakeMountsDelta();
		delta.Mounts.push_back(MakeMount("Plugin.Trees", FirstPluginMountId, true));
		delta.RecordUpserts.push_back(MakeTexture(delta, "/Project/T/Rock.png", "rock"));
		delta.MetaCopies.push_back(MakeMetaCopy(Guid("rock"), "/Project/T/Rock.png"));
		return delta;
	};
	std::vector<SRegistryDelta> content;
	{
		SRegistryDelta& added = content.emplace_back();
		added.RecordUpserts.push_back(MakeTexture(added, "/Plugin.Trees/Rock.png", "rock"));
		added.MetaCopies.push_back(MakeMetaCopy(Guid("rock"), "/Plugin.Trees/Rock.png"));
	}
	{
		SRegistryDelta& removed = content.emplace_back();
		removed.FileRemoves = { "/Project/T/Rock.png" };
		removed.Tombstones.push_back(STombstone { Guid("rock"), "/Project/T/Rock.png", {}, {}, 500 });
		removed.MetaCopyRemoves = { Guid("rock") };
	}
	{
		SRegistryDelta& part = content.emplace_back();   // the removal's part in the plugin's journal
		part.MetaCopyRemoves = { Guid("rock") };
	}
	std::vector<FString> dumps;
	for (const std::vector<uint32>& order : std::vector<std::vector<uint32>> {
		{ 0u, 1u, 2u },
		{ 1u, 0u, 2u },
		{ 1u, 2u, 0u },
		{ 2u, 1u, 0u },
		{ 0u, 2u, 1u }
	})
	{
		CRegistryStore store;
		store.Commit(base());
		for (const uint32 index : order)
		{
			store.Commit(SRegistryDelta(content[index]));
		}
		const CRegistryView& view = store.Live();
		EXPECT_EQ(view.GetTombstoneCount(), 0u) << order[0] << order[1] << order[2];
		ASSERT_TRUE(view.FindMetaCopy(Guid("rock")).has_value()) << order[0] << order[1] << order[2];
		EXPECT_EQ(view.FindMetaCopy(Guid("rock"))->SourcePath, "/Plugin.Trees/Rock.png");
		dumps.push_back(Dump(view));
		EXPECT_EQ(dumps.back(), dumps.front());

		CRegistryStore adopted;
		adopted.AdoptImage(view.ExportImage({}), 9u);
		ExpectSameContent(view, adopted.Live());
	}
}

// ---------------- Compaction ----------------

// Replaced alias and former-path lists, replaced and removed copies and removed tombstones are garbage that a table
// compaction drops; what is live resolves as before, in the compacted store and in a view held across it.
TEST(RegistryIdentityTest, ACompactionDropsReplacedRedirectsAndDeadCopiesAndTombstones)
{
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	AddMaterial(delta, "/Project/M/m.frtmat.yml", { "/Project/T/Old0.png" });
	delta.RecordUpserts.back().Edges.push_back(MakeIdEdge(SAssetId { Guid("absorbed"), 0u }));
	for (const FStringView label : { FStringView("a"), FStringView("b"), FStringView("c") })
	{
		delta.MetaCopies.push_back(MakeMetaCopy(Guid(label), FString::Format("/Project/T/{}.png", label)));
		delta.Tombstones.push_back(STombstone {
			Guid(FString::Format("gone {}", label)), FString::Format("/Project/T/Gone {}.png", label), {}, {}, 10
		});
	}
	store.Commit(std::move(delta));
	for (uint32 round = 0u; round < 8u; ++round)
	{
		SRegistryDelta change;
		SRecordUpsert record = MakeTexture(change, "/Project/T/Moved.png", "moved");
		record.Aliases = {
			SAssetId { Guid("absorbed"), 0u },
			SAssetId { Guid(FString::Format("round {}", round)), 0u }
		};
		record.FormerPaths = { FString::Format("/Project/T/Old{}.png", round % 2u), "/Project/T/Older.png" };
		change.RecordUpserts.push_back(std::move(record));
		SMetaCopy copy = MakeMetaCopy(Guid("a"), "/Project/T/a.png");
		copy.Bytes.push_back(static_cast<uint8>('#'));
		copy.Bytes.push_back(static_cast<uint8>('0' + round));
		copy.Hash = hash::Xxh3_64(copy.Bytes);
		change.MetaCopies.push_back(std::move(copy));
		store.Commit(std::move(change));
	}
	SRegistryDelta removes;
	removes.MetaCopyRemoves = { Guid("b") };
	removes.TombstoneRemoves = { Guid("gone a"), Guid("gone b") };
	store.Commit(std::move(removes));
	EXPECT_GT(GetTables(store.Live()).GarbagePoolItems, 0u);
	EXPECT_GT(GetTables(store.Live()).GarbageMetaBytes, 0u);

	const std::shared_ptr<const CRegistryView> held = store.Acquire();
	const FString before = Dump(*held);
	EXPECT_TRUE(before.View().Contains(FStringView("Resolved redirected"))) << before.CStr();
	store.CompactTables();
	const CRegistryView& view = store.Live();
	EXPECT_EQ(Dump(view), before);
	EXPECT_EQ(Dump(*held), before);
	ExpectSameIdentity(*held, view);
	const SRegistryTables& tables = GetTables(view);
	EXPECT_EQ(tables.AliasEntries.Size(), 2u);
	EXPECT_EQ(tables.FormerPaths.Size(), 2u);
	EXPECT_EQ(tables.Redirects.Aliases.Size(), 1u);
	EXPECT_EQ(tables.MetaCopies.Guid.Size(), 2u);
	EXPECT_EQ(tables.MetaBlocks.size(), 1u);   // the live copies packed into one block
	EXPECT_EQ(tables.Tombstones.Guid.Size(), 1u);
	EXPECT_EQ(tables.GarbagePoolItems, 0u);
	EXPECT_EQ(tables.GarbageMetaBytes, 0u);
	bool bRedirected = false;
	EXPECT_EQ(view.Find(SAssetId { Guid("round 7"), 0u }, &bRedirected), FindRecord(view, "/Project/T/Moved.png"));
	EXPECT_TRUE(bRedirected);
	EXPECT_FALSE(view.Find(SAssetId { Guid("round 6"), 0u }).has_value());
	EXPECT_EQ(view.FindByPath("/Project/T/Old1.png"), FindRecord(view, "/Project/T/Moved.png"));
	EXPECT_EQ(ReadCopyBytes(view, *view.FindMetaCopy(Guid("a"))).back(), static_cast<uint8>('7'));
	EXPECT_FALSE(view.FindMetaCopy(Guid("b")).has_value());
	EXPECT_TRUE(view.FindTombstone(Guid("gone c")).has_value());

	// Commits after it append behind the compacted rows.
	SRegistryDelta later;
	SRecordUpsert record = MakeTexture(later, "/Project/T/Moved.png", "moved");
	record.Aliases = { SAssetId { Guid("absorbed"), 0u } };
	later.RecordUpserts.push_back(std::move(record));
	later.MetaCopyRemoves = { Guid("c") };
	later.Tombstones.push_back(STombstone { Guid("gone d"), "/Project/T/Gone d.png", {}, {}, 20 });
	store.Commit(std::move(later));
	EXPECT_FALSE(store.Live().FindByPath("/Project/T/Old1.png").has_value());
	EXPECT_TRUE(store.Live().Find(SAssetId { Guid("absorbed"), 0u }).has_value());
	EXPECT_FALSE(store.Live().Find(SAssetId { Guid("round 7"), 0u }).has_value());
	EXPECT_EQ(store.Live().GetMetaCopyCount(), 1u);
	EXPECT_EQ(store.Live().GetTombstoneCount(), 2u);
}

// A megabyte of removed copies' bytes makes a compaction due (Commit never runs it), and the compaction reclaims it.
TEST(RegistryIdentityTest, EnoughGarbageMetaBytesMakeACompactionDue)
{
	CRegistryStore store;
	store.Commit(MakeMountsDelta());
	SRegistryDelta copies;
	std::vector<SGuid> guids;
	for (uint32 i = 0u; i < 300u; ++i)
	{
		guids.push_back(Guid(FString::Format("big {}", i)));
		SMetaCopy copy = MakeMetaCopy(guids.back(), FString::Format("/Project/Big/{}.png", i));
		copy.Bytes.resize(copy.Bytes.size() + 4000u, static_cast<uint8>('x'));
		copy.Hash = hash::Xxh3_64(copy.Bytes);
		copies.MetaCopies.push_back(std::move(copy));
	}
	store.Commit(std::move(copies));
	EXPECT_FALSE(store.NeedsCompaction());
	SRegistryDelta removes;
	removes.MetaCopyRemoves.assign(guids.begin(), guids.end() - 10);
	store.Commit(std::move(removes));
	EXPECT_FALSE(store.GetLastCommitStats().bCompactedTables);
	ASSERT_TRUE(store.NeedsCompaction());
	const uint64 raw = GetTables(store.Live()).MetaRawBytes;
	store.Compact();
	EXPECT_TRUE(store.GetLastCommitStats().bCompactedTables);
	EXPECT_FALSE(store.NeedsCompaction());
	EXPECT_EQ(store.Live().GetMetaCopyCount(), 10u);
	EXPECT_LT(GetTables(store.Live()).MetaRawBytes * 4u, raw);
	EXPECT_TRUE(store.Live().FindMetaCopy(guids.back()).has_value());
}

// ---------------- Images, snapshots, journals ----------------

TEST(RegistryIdentityTest, ABulkAdoptionAndAReplayOfAnImageGiveTheSameIdentity)
{
	CRegistryStore original;
	original.Commit(MakeContent());
	ASSERT_EQ(original.Live().GetMetaCopyCount(), 2u);
	ASSERT_EQ(original.Live().GetTombstoneCount(), 2u);

	CRegistryStore bulk;
	bulk.AdoptImage(original.Live().ExportImage({}), 9u);
	EXPECT_FALSE(bulk.GetLastCommitStats().bReplayedImage);
	CRegistryStore replayed;
	SRegistryDelta mounts = MakeMountsDelta();
	mounts.Mounts.push_back(MakeMount("Plugin.Trees", FirstPluginMountId, true));
	replayed.Commit(std::move(mounts));
	replayed.AdoptImage(original.Live().ExportImage({}), 9u);
	EXPECT_TRUE(replayed.GetLastCommitStats().bReplayedImage);
	ExpectSameContent(original.Live(), bulk.Live());
	ExpectSameContent(original.Live(), replayed.Live());
	EXPECT_EQ(Query(bulk.Live(), "is:redirected"), Query(original.Live(), "is:redirected"));
	EXPECT_EQ(Query(original.Live(), "is:redirected"), std::vector<FString> { "/Project/M/old.frtmat.yml" });

	// A tombstone of a GUID the image's records hold is dropped by both (the record's upsert clears it).
	SRegistryImage image = original.Live().ExportImage({});
	image.Tombstones.push_back(SImageTombstone { Guid("moved"), image.Tombstones[0].LastPath, {}, {}, 1 });
	CRegistryStore bulkWithLive;
	bulkWithLive.AdoptImage(SRegistryImage(image), 9u);
	EXPECT_FALSE(bulkWithLive.Live().FindTombstone(Guid("moved")).has_value());
	CRegistryStore replayedWithLive;
	SRegistryDelta withMounts = MakeMountsDelta();
	withMounts.Mounts.push_back(MakeMount("Plugin.Trees", FirstPluginMountId, true));
	replayedWithLive.Commit(std::move(withMounts));
	replayedWithLive.AdoptImage(std::move(image), 9u);
	EXPECT_TRUE(replayedWithLive.GetLastCommitStats().bReplayedImage);
	EXPECT_FALSE(replayedWithLive.Live().FindTombstone(Guid("moved")).has_value());
	EXPECT_EQ(replayedWithLive.Live().GetTombstoneCount(), bulkWithLive.Live().GetTombstoneCount());
}

TEST_F(SnapshotTest, ASnapshotOfLayoutOneIsNotUsedAndTombstonesOlderThanThirtyDaysArePruned)
{
	CRegistryStore original;
	SRegistryDelta content = MakeContent();
	const int64 now = GetFileTimeNow();
	content.Tombstones.push_back(STombstone {
		Guid("ancient"), "/Project/T/Ancient.png", {}, {}, now - TombstoneLifetimeFileTicks - 10000000ll
	});
	original.Commit(std::move(content));
	ASSERT_EQ(original.Live().GetTombstoneCount(), 3u);

	const std::filesystem::path path = Dir / "AssetRegistry.snapshot";
	const SGuid projectId = SGuid::NewRandom();
	SSnapshotWriteStats stats;
	ASSERT_TRUE(WriteSnapshot(original.Live(), {}, path, projectId, 0u, nullptr, &stats));
	EXPECT_EQ(stats.PrunedTombstones, 1u);
	const SSnapshotSource sources[] = { SSnapshotSource { path, projectId } };
	{
		CRegistryStore loaded;
		const SSnapshotLoadResult result = LoadSnapshots(loaded, sources);
		ASSERT_TRUE(result.AnyLoaded());
		EXPECT_TRUE(result.Files[0].DroppedSections.empty()) << result.Files[0].Message.CStr();
		EXPECT_EQ(loaded.Live().GetTombstoneCount(), 2u);
		EXPECT_FALSE(loaded.Live().FindTombstone(Guid("ancient")).has_value());
		EXPECT_TRUE(loaded.Live().FindTombstone(Guid("deleted")).has_value());
		EXPECT_EQ(loaded.Live().GetMetaCopyCount(), 2u);
		EXPECT_EQ(Dump(loaded.Live()), Dump(original.Live()));
	}

	// The same file with every section marked layout 1 (as M3 wrote it): rejected whole, a cold start.
	std::vector<uint8> bytes = ReadBytes(path);
	const uint64 count = binary::ReadLittleEndianAt(bytes, 12u, 4u);
	for (uint64 i = 0u; i < count; ++i)
	{
		binary::WriteLittleEndianAt(
			bytes, SnapshotHeaderBytes + static_cast<size_t>(i) * SnapshotSectionEntryBytes + 4u, 1u, 4u);
	}
	WriteBytes(path, bytes);
	CRegistryStore loaded;
	const SSnapshotLoadResult result = LoadSnapshots(loaded, sources);
	ASSERT_EQ(result.Files.size(), 1u);
	EXPECT_EQ(result.Files[0].State, ESnapshotFileState::Rejected);
	EXPECT_FALSE(result.AnyLoaded());
	EXPECT_EQ(loaded.Live().GetRecordCount(), 0u);
}

TEST_F(SnapshotTest, AMetaCopyThatDoesNotMatchItsHashIsDroppedAloneAtLoad)
{
	CRegistryStore original;
	original.Commit(MakeContent());
	SRegistryImage image = original.Live().ExportImage({});
	ASSERT_EQ(image.Metas.size(), 2u);
	image.Metas[0].Bytes.back() ^= 1u;   // the copy on disk is not what its hash says
	const std::filesystem::path path = Dir / "AssetRegistry.snapshot";
	const SGuid projectId = SGuid::NewRandom();
	WriteBytes(path, EncodeSnapshot(image, projectId, original.GetRevision(), 0u));
	CRegistryStore loaded;
	const SSnapshotSource sources[] = { SSnapshotSource { path, projectId } };
	const SSnapshotLoadResult result = LoadSnapshots(loaded, sources);
	ASSERT_TRUE(result.AnyLoaded());
	EXPECT_TRUE(result.Files[0].DroppedSections.empty()) << result.Files[0].Message.CStr();
	EXPECT_EQ(loaded.Live().GetMetaCopyCount(), 1u);
	EXPECT_FALSE(loaded.Live().FindMetaCopy(image.Metas[0].Guid).has_value());
	EXPECT_TRUE(loaded.Live().FindMetaCopy(image.Metas[1].Guid).has_value());
}


// ---------------- Meta rows ----------------


// A meta whose path is its source's + ".meta" shares the source's bytes and interns no name (RegistryTables.h
// SFilesTable); every other meta stores its own. Either way a reader sees an ordinary path: the lookups, GetFile, an
// export, a bulk adoption, a replay, a snapshot and a source that goes away all keep it.
namespace
{
SFileUpsert MakeMetaFile (FStringView Path, EMetaState State = EMetaState::Paired)
{
	SFileUpsert file = MakeFile(Path, 60u, EFileClass::Meta);
	file.Meta = SFileMetaState { State, 0x77u };
	return file;
}


struct SMetaRow
{
	FStringLiteral Path;
	FStringLiteral Source;   // the row whose bytes it shares; empty: none
};


constexpr SMetaRow SharedRows[] = {
	{ "/Project/T/Rock.png.meta", "/Project/T/Rock.png" },
	{ "/Project/T/Камінь Ω.png.meta", "/Project/T/Камінь Ω.png" },
	{ "/Engine/T/White.png.meta", "/Engine/T/White.png" },
	{ "/Project/T/Gone.png.meta", "" },          // an orphan
	{ "/Project/T/Case.PNG.meta", "" },          // its source is spelled Case.png
};

// Every kind of meta row: one listed before its source in the delta, one of a non-ASCII name, one in /Engine, an orphan,
// one whose case differs from its source's.
SRegistryDelta MakeMetaRows ()
{
	SRegistryDelta delta = MakeMountsDelta();
	delta.FileUpserts.push_back(MakeMetaFile("/Project/T/Rock.png.meta"));
	delta.FileUpserts.push_back(MakeFile("/Project/T/Rock.png"));
	delta.FileUpserts.push_back(MakeFile("/Project/T/Камінь Ω.png"));
	delta.FileUpserts.push_back(MakeMetaFile("/Project/T/Камінь Ω.png.meta"));
	delta.FileUpserts.push_back(MakeFile("/Engine/T/White.png"));
	delta.FileUpserts.push_back(MakeMetaFile("/Engine/T/White.png.meta"));
	delta.FileUpserts.push_back(MakeMetaFile("/Project/T/Gone.png.meta", EMetaState::Orphan));
	delta.FileUpserts.push_back(MakeFile("/Project/T/Case.png"));
	delta.FileUpserts.push_back(MakeMetaFile("/Project/T/Case.PNG.meta"));
	return delta;
}

// Each meta row of SharedRows is found by its path and has it, its leaf name and its class, and shares its source's
// bytes exactly when it has a source.
void ExpectMetaRows (const CRegistryView& View)
{
	const SRegistryTables& tables = GetTables(View);
	for (const SMetaRow& meta : SharedRows)
	{
		const std::optional<uint32> row = View.FindFileExact(meta.Path);
		ASSERT_TRUE(row.has_value()) << meta.Path.GetData();
		EXPECT_EQ(View.FindFile(meta.Path), row);
		SFileData data;
		ASSERT_TRUE(View.GetFile(*row, data));
		EXPECT_EQ(data.MountPath, FStringView(meta.Path));
		EXPECT_EQ(data.Class, EFileClass::Meta);
		EXPECT_EQ(GetFileLeafName(tables, *row), GetMountPathLeaf(meta.Path));
		EXPECT_EQ(GetFoldedFilePath(tables, *row), FString(FStringView(meta.Path)).FoldCase().View());
		const uint32 shared = GetSharedMetaSource(tables, *row);
		if (meta.Source.Len() == 0u)
		{
			EXPECT_EQ(shared, InvalidRow) << meta.Path.GetData();
			continue;
		}
		EXPECT_EQ(shared, View.FindFileExact(meta.Source).value_or(InvalidRow)) << meta.Path.GetData();
		EXPECT_EQ(View.FindMetaOfSource(meta.Source), row);
		EXPECT_EQ(View.FindSourceOfMeta(meta.Path), View.FindFileExact(meta.Source));
		EXPECT_FALSE(tables.Names.Find(GetMountPathLeaf(meta.Path)).has_value()) << "a shared meta interns no name";
	}
	EXPECT_EQ(View.GetMetaFileCount(), static_cast<uint32>(std::size(SharedRows)));
}

const SImageFile* FindImageFile (const SRegistryImage& Image, FStringView Leaf)
{
	for (const SImageFile& file : Image.Files)
	{
		if (file.LeafName < Image.Names.size() && Image.Names[file.LeafName] == Leaf)
		{
			return &file;
		}
	}
	return nullptr;
}
}


TEST(RegistryIdentityTest, AMetaSharesItsSourcesBytesAndNameInEveryStoreItsImageReaches)
{
	CRegistryStore original;
	original.Commit(MakeMetaRows());
	ExpectMetaRows(original.Live());

	// The image names a shared meta's source; an orphan and a meta of another spelling carry their own names.
	const SRegistryImage image = original.Live().ExportImage({});
	uint32 named = 0u;
	for (uint32 i = 0u; i < image.Files.size(); ++i)
	{
		const SImageFile& file = image.Files[i];
		if (file.MetaSource != ~0u)
		{
			++named;
			EXPECT_LT(file.MetaSource, i);
			EXPECT_EQ(file.LeafName, ~0u);
			EXPECT_EQ(file.Folder, image.Files[file.MetaSource].Folder);
		}
	}
	EXPECT_EQ(named, 3u);
	EXPECT_NE(FindImageFile(image, "Gone.png.meta"), nullptr);
	EXPECT_NE(FindImageFile(image, "Case.PNG.meta"), nullptr);

	CRegistryStore bulk;
	bulk.AdoptImage(SRegistryImage(image), 9u);
	EXPECT_FALSE(bulk.GetLastCommitStats().bReplayedImage);
	ExpectMetaRows(bulk.Live());
	ExpectSameContent(original.Live(), bulk.Live());

	CRegistryStore replayed;
	replayed.Commit(MakeMountsDelta());
	replayed.AdoptImage(SRegistryImage(image), 9u);
	EXPECT_TRUE(replayed.GetLastCommitStats().bReplayedImage);
	ExpectMetaRows(replayed.Live());
	ExpectSameContent(original.Live(), replayed.Live());
}

TEST(RegistryIdentityTest, AMetaKeepsItsPathWhenItsSourceGoesAndSharesAgainOnceTheSourceIsBack)
{
	CRegistryStore store;
	store.Commit(MakeMetaRows());
	SRegistryDelta removal;
	removal.FileRemoves.push_back("/Project/T/Rock.png");
	store.Commit(std::move(removal));
	const std::optional<uint32> meta = store.Live().FindFileExact("/Project/T/Rock.png.meta");
	ASSERT_TRUE(meta.has_value());
	SFileData data;
	ASSERT_TRUE(store.Live().GetFile(*meta, data));
	EXPECT_EQ(data.MountPath, "/Project/T/Rock.png.meta");
	EXPECT_EQ(GetFileLeafName(GetTables(store.Live()), *meta), "Rock.png.meta");

	// Without its source the image names it (the store never interned its name), and a load stores its path.
	{
		const SRegistryImage image = store.Live().ExportImage({});
		EXPECT_NE(FindImageFile(image, "Rock.png.meta"), nullptr);
		CRegistryStore bulk;
		bulk.AdoptImage(SRegistryImage(image), 9u);
		EXPECT_FALSE(bulk.GetLastCommitStats().bReplayedImage);
		ExpectSameContent(store.Live(), bulk.Live());
		const std::optional<uint32> row = bulk.Live().FindFileExact("/Project/T/Rock.png.meta");
		ASSERT_TRUE(row.has_value());
		EXPECT_EQ(GetSharedMetaSource(GetTables(bulk.Live()), *row), InvalidRow);
	}

	// The source back (a new row): the image finds it by the meta's path, and a load shares its bytes again.
	SRegistryDelta back;
	back.FileUpserts.push_back(MakeFile("/Project/T/Rock.png"));
	store.Commit(std::move(back));
	const SRegistryImage image = store.Live().ExportImage({});
	EXPECT_EQ(FindImageFile(image, "Rock.png.meta"), nullptr);
	CRegistryStore bulk;
	bulk.AdoptImage(SRegistryImage(image), 9u);
	ExpectMetaRows(bulk.Live());
	ExpectSameContent(store.Live(), bulk.Live());
}

TEST(RegistryIdentityTest, AMetaRowThatTurnsIntoAnotherClassTakesANameAndLendsItsBytesToItsOwnMeta)
{
	CRegistryStore store;
	store.Commit(MakeMetaRows());
	SRegistryDelta turned;
	turned.FileUpserts.push_back(MakeFile("/Project/T/Rock.png.meta", 60u, EFileClass::Raw));
	turned.FileUpserts.push_back(MakeMetaFile("/Project/T/Rock.png.meta.meta"));
	store.Commit(std::move(turned));
	const SRegistryTables& tables = GetTables(store.Live());
	const std::optional<uint32> raw = store.Live().FindFileExact("/Project/T/Rock.png.meta");
	const std::optional<uint32> meta = store.Live().FindFileExact("/Project/T/Rock.png.meta.meta");
	ASSERT_TRUE(raw.has_value() && meta.has_value());
	EXPECT_EQ(GetSharedMetaSource(tables, *raw), InvalidRow);
	EXPECT_TRUE(tables.Names.Find("Rock.png.meta").has_value());
	EXPECT_EQ(GetFileLeafName(tables, *raw), "Rock.png.meta");
	EXPECT_EQ(GetSharedMetaSource(tables, *meta), *raw);
	SFileData data;
	ASSERT_TRUE(store.Live().GetFile(*meta, data));
	EXPECT_EQ(data.MountPath, "/Project/T/Rock.png.meta.meta");
	EXPECT_EQ(store.Live().GetMetaFileCount(), static_cast<uint32>(std::size(SharedRows)));

	CRegistryStore bulk;
	bulk.AdoptImage(store.Live().ExportImage({}), 9u);
	EXPECT_FALSE(bulk.GetLastCommitStats().bReplayedImage);
	ExpectSameContent(store.Live(), bulk.Live());
}

TEST_F(SnapshotTest, ASnapshotKeepsEveryMetasPathAndRefusesAMetaThatNamesNoEarlierFile)
{
	CRegistryStore original;
	original.Commit(MakeMetaRows());
	const SGuid projectId = SGuid::NewRandom();
	const std::filesystem::path path = Dir / "AssetRegistry.snapshot";
	const std::filesystem::path enginePath = Dir / "Engine.snapshot";
	const MountId projectMounts[] = { ProjectMountId };
	const MountId engineMounts[] = { EngineMountId };
	ASSERT_TRUE(WriteSnapshot(original.Live(), projectMounts, path, projectId, 0u));
	ASSERT_TRUE(WriteSnapshot(original.Live(), engineMounts, enginePath, projectId, 0u));
	{
		// Both files merged into one image (the second one's files after the first's), in either order.
		const SSnapshotSource engineFirst[] = {
			SSnapshotSource { enginePath, projectId },
			SSnapshotSource { path, projectId }
		};
		const SSnapshotSource projectFirst[] = {
			SSnapshotSource { path, projectId },
			SSnapshotSource { enginePath, projectId }
		};
		for (const std::span<const SSnapshotSource> order :
			{ std::span<const SSnapshotSource>(engineFirst), std::span<const SSnapshotSource>(projectFirst) })
		{
			CRegistryStore loaded;
			const SSnapshotLoadResult result = LoadSnapshots(loaded, order);
			ASSERT_TRUE(result.AnyLoaded());
			EXPECT_TRUE(result.bAdoptedInBulk);
			ExpectMetaRows(loaded.Live());
			ExpectSameContent(original.Live(), loaded.Live());
		}
	}

	// A meta naming itself as its source: FILES is refused, and with it the file.
	SRegistryImage image = original.Live().ExportImage(projectMounts);
	bool bTampered = false;
	for (uint32 i = 0u; i < image.Files.size() && !bTampered; ++i)
	{
		if (image.Files[i].MetaSource != ~0u)
		{
			image.Files[i].MetaSource = i;
			bTampered = true;
		}
	}
	ASSERT_TRUE(bTampered);
	WriteBytes(path, EncodeSnapshot(image, projectId, original.GetRevision(), 0u));
	CRegistryStore loaded;
	const SSnapshotSource sources[] = { SSnapshotSource { path, projectId } };
	const SSnapshotLoadResult result = LoadSnapshots(loaded, sources);
	EXPECT_FALSE(result.AnyLoaded());
	EXPECT_EQ(loaded.Live().GetMetaFileCount(), 0u);
}


// ---------------- METAS blocks ----------------


// Copies fill blocks of about 64 KiB that a commit compresses once full (RegistryTables.h SMetaBlock): every copy reads
// back byte for byte, from a compressed block or the open one, in the store, in a view held across the compression, in
// a bulk adoption (which shares the blocks), a replay and a snapshot (which keeps them as they are); a damaged block's
// copy is dropped alone at load, and a compaction packs the live copies of sparse blocks anew.
namespace
{
constexpr uint32 BlockTestCopies = 3000u;   // about 330 KiB of copies: five blocks and an open one

FString BlockTestPath (uint32 I)
{
	return FString::Format("/Project/Blocks/F{}/Copy {}.png", I / 100u, I);
}

// A meta of about 110 bytes, each its own.
SMetaCopy MakeBlockTestCopy (uint32 I)
{
	SMetaCopy copy = MakeMetaCopy(Guid(FString::Format("block {}", I)), BlockTestPath(I));
	const FString more =
		FString::Format("Labels:\n  - Rock{}\n  - Set{}\nCook: Always\nChunk: {}\n", I % 7u, I / 50u, I % 13u);
	copy.Bytes.insert(copy.Bytes.end(), more.AsBytes().begin(), more.AsBytes().end());
	copy.Hash = hash::Xxh3_64(copy.Bytes);
	return copy;
}

SRegistryDelta MakeBlockTestCopies (uint32 Begin, uint32 End)
{
	SRegistryDelta delta;
	for (uint32 i = Begin; i < End; ++i)
	{
		delta.FileUpserts.push_back(MakeFile(BlockTestPath(i)));
		delta.MetaCopies.push_back(MakeBlockTestCopy(i));
	}
	return delta;
}

// Copies [Begin, End) of the test read back as they were made, from View.
void ExpectBlockTestCopies (const CRegistryView& View, uint32 Begin, uint32 End)
{
	for (uint32 i = Begin; i < End; ++i)
	{
		const SMetaCopy expected = MakeBlockTestCopy(i);
		const std::optional<SMetaCopyView> copy = View.FindMetaCopy(expected.Guid);
		ASSERT_TRUE(copy.has_value()) << i;
		EXPECT_EQ(copy->Hash, expected.Hash);
		EXPECT_EQ(copy->Size, expected.Bytes.size());
		EXPECT_EQ(copy->SourcePath, expected.SourcePath);
		std::vector<uint8> bytes;
		ASSERT_TRUE(View.ReadMetaCopyBytes(*copy, bytes)) << i;
		EXPECT_EQ(bytes, expected.Bytes) << i;
	}
}

uint32 CountCompressedBlocks (const CRegistryView& View)
{
	uint32 count = 0u;
	for (const std::shared_ptr<const SMetaBlock>& block : GetTables(View).MetaBlocks)
	{
		count += block->bCompressed ? 1u : 0u;
	}
	return count;
}
}


TEST(RegistryIdentityTest, MetaCopiesFillCompressedBlocksThatEveryReaderKeeps)
{
	CRegistryStore store;
	store.Commit(MakeMountsDelta());
	store.Commit(MakeBlockTestCopies(0u, 100u));
	const std::shared_ptr<const CRegistryView> early = store.Acquire();
	ASSERT_EQ(GetTables(*early).MetaBlocks.size(), 1u);
	EXPECT_FALSE(GetTables(*early).MetaBlocks[0]->bCompressed) << "a hundred copies stay in the open block";

	store.Commit(MakeBlockTestCopies(100u, BlockTestCopies));
	const SRegistryTables& tables = GetTables(store.Live());
	ASSERT_GE(tables.MetaBlocks.size(), 4u);
	EXPECT_EQ(CountCompressedBlocks(store.Live()), tables.MetaBlocks.size() - 1u)
		<< "every block but the last is compressed";
	EXPECT_LT(ComputeMemoryStats(tables).Identity, tables.MetaRawBytes)
		<< "the blocks keep far less than the copies' bytes";
	ExpectBlockTestCopies(store.Live(), 0u, BlockTestCopies);
	ExpectBlockTestCopies(*early, 0u, 100u);   // the view held across the compression reads the open block it knew

	// A bulk adoption shares the compressed blocks; the open one's copies go into an open block of its own.
	const SRegistryImage image = store.Live().ExportImage({});
	EXPECT_EQ(image.MetaBlocks.size(), CountCompressedBlocks(store.Live()));
	uint32 inBlocks = 0u;
	for (const SImageMetaCopy& copy : image.Metas)
	{
		EXPECT_NE(copy.SourceFile, ~0u) << "a copy names its file";
		inBlocks += copy.Block != ~0u ? 1u : 0u;
	}
	EXPECT_GT(inBlocks, BlockTestCopies / 2u);
	CRegistryStore bulk;
	bulk.AdoptImage(SRegistryImage(image), 9u);
	EXPECT_FALSE(bulk.GetLastCommitStats().bReplayedImage);
	EXPECT_EQ(GetTables(bulk.Live()).MetaBlocks[0].get(), image.MetaBlocks[0].get());
	ExpectSameContent(store.Live(), bulk.Live());
	ExpectBlockTestCopies(bulk.Live(), 0u, BlockTestCopies);
	CRegistryStore replayed;
	replayed.Commit(MakeMountsDelta());
	replayed.AdoptImage(SRegistryImage(image), 9u);
	EXPECT_TRUE(replayed.GetLastCommitStats().bReplayedImage);
	ExpectSameContent(store.Live(), replayed.Live());

	// A GUID met twice in one image (two snapshot files merged) keeps its later copy, in bulk as in a replay.
	SRegistryImage twice = image;
	const auto first = std::find_if(
		twice.Metas.begin(), twice.Metas.end(), [] (const SImageMetaCopy& Copy) { return Copy.Block != ~0u; });
	ASSERT_NE(first, twice.Metas.end());
	SImageMetaCopy later =
		*std::find_if(first + 1, twice.Metas.end(), [] (const SImageMetaCopy& Copy) { return Copy.Block != ~0u; });
	const SGuid guid = first->Guid;
	const uint64 laterHash = later.Hash;
	later.Guid = guid;
	twice.Metas.push_back(later);
	for (const bool bBulk : { true, false })
	{
		CRegistryStore adopted;
		if (!bBulk)
		{
			adopted.Commit(MakeMountsDelta());
		}
		adopted.AdoptImage(SRegistryImage(twice), 9u);
		EXPECT_EQ(adopted.GetLastCommitStats().bReplayedImage, !bBulk);
		const std::optional<SMetaCopyView> copy = adopted.Live().FindMetaCopy(guid);
		ASSERT_TRUE(copy.has_value());
		EXPECT_EQ(copy->Hash, laterHash) << (bBulk ? "bulk" : "replay");
		EXPECT_EQ(adopted.Live().GetMetaCopyCount(), BlockTestCopies);
		std::vector<uint8> bytes;
		EXPECT_TRUE(adopted.Live().ReadMetaCopyBytes(*copy, bytes));
	}
}

TEST(RegistryIdentityTest, ACompactionPacksTheLiveCopiesOfSparseBlocksAnew)
{
	CRegistryStore store;
	store.Commit(MakeMountsDelta());
	store.Commit(MakeBlockTestCopies(0u, BlockTestCopies));
	const std::shared_ptr<const CRegistryView> before = store.Acquire();
	SRegistryDelta removes;
	for (uint32 i = 0u; i < BlockTestCopies; ++i)
	{
		if (i % 3u != 0u)
		{
			removes.MetaCopyRemoves.push_back(Guid(FString::Format("block {}", i)));
		}
	}
	store.Commit(std::move(removes));
	const uint64 rawBefore = GetTables(store.Live()).MetaRawBytes;
	store.CompactTables();
	const SRegistryTables& tables = GetTables(store.Live());
	EXPECT_EQ(store.Live().GetMetaCopyCount(), BlockTestCopies / 3u);
	EXPECT_LT(tables.MetaRawBytes * 2u, rawBefore);
	EXPECT_EQ(tables.GarbageMetaBytes, 0u) << "no block was kept: each held a third of live copies";
	EXPECT_EQ(CountCompressedBlocks(store.Live()), tables.MetaBlocks.size());
	for (uint32 i = 0u; i < BlockTestCopies; i += 3u)
	{
		ExpectBlockTestCopies(store.Live(), i, i + 1u);
	}
	ExpectBlockTestCopies(*before, 0u, BlockTestCopies);   // a view held across it keeps the old blocks
	store.Commit(MakeBlockTestCopies(BlockTestCopies, BlockTestCopies + 10u));
	ExpectBlockTestCopies(store.Live(), BlockTestCopies, BlockTestCopies + 10u);
}

TEST_F(SnapshotTest, ASnapshotKeepsTheBlocksAsTheyAreAndDropsADamagedBlocksCopyAlone)
{
	CRegistryStore original;
	original.Commit(MakeMountsDelta());
	original.Commit(MakeBlockTestCopies(0u, BlockTestCopies));
	const SGuid projectId = SGuid::NewRandom();
	const std::filesystem::path path = Dir / "AssetRegistry.snapshot";
	ASSERT_TRUE(WriteSnapshot(original.Live(), {}, path, projectId, 0u));
	const SSnapshotSource sources[] = { SSnapshotSource { path, projectId } };
	{
		CRegistryStore loaded;
		const SSnapshotLoadResult result = LoadSnapshots(loaded, sources);
		ASSERT_TRUE(result.AnyLoaded());
		EXPECT_TRUE(result.Files[0].DroppedSections.empty()) << result.Files[0].Message.CStr();
		ExpectSameContent(original.Live(), loaded.Live());
		ExpectBlockTestCopies(loaded.Live(), 0u, BlockTestCopies);
		EXPECT_EQ(CountCompressedBlocks(loaded.Live()), GetTables(loaded.Live()).MetaBlocks.size())
			<< "a load opens no block";
		// Written again, the loaded store's blocks go out unchanged.
		const std::filesystem::path again = Dir / "Again.snapshot";
		ASSERT_TRUE(WriteSnapshot(loaded.Live(), {}, again, projectId, 0u));
		EXPECT_EQ(ReadBytes(again), ReadBytes(path));
	}

	// One copy's bytes damaged inside a compressed block (the section's checksum made to match): only it is dropped.
	SRegistryImage image = original.Live().ExportImage({});
	const auto damaged = std::find_if(
		image.Metas.begin(), image.Metas.end(), [] (const SImageMetaCopy& Copy) { return Copy.Block != ~0u; });
	ASSERT_NE(damaged, image.Metas.end());
	std::vector<uint8> raw;
	ASSERT_TRUE(ReadMetaBlock(*image.MetaBlocks[damaged->Block], 0u, raw));
	raw[damaged->Offset + damaged->Size - 2u] ^= 1u;
	image.MetaBlocks[damaged->Block] = MakeMetaBlock(raw);
	WriteBytes(path, EncodeSnapshot(image, projectId, original.GetRevision(), 0u));
	CRegistryStore loaded;
	const SSnapshotLoadResult result = LoadSnapshots(loaded, sources);
	ASSERT_TRUE(result.AnyLoaded());
	EXPECT_TRUE(result.Files[0].DroppedSections.empty()) << result.Files[0].Message.CStr();
	EXPECT_EQ(loaded.Live().GetMetaCopyCount(), BlockTestCopies - 1u);
	EXPECT_FALSE(loaded.Live().FindMetaCopy(damaged->Guid).has_value());
}
