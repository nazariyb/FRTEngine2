// The registry journal (Assets/Registry/Journal.h, design §5.3). Every member of a delta survives its encoding;
// a snapshot plus its journal loads the latest committed state; a journal keeps only its snapshot's mounts; a
// torn tail is dropped at load and cut off before the next append, and so is a commit whose delta does not decode;
// a journal that continues another snapshot is ignored; after a full write, Restart - or the restart a worker
// prepares - keeps exactly the commits the snapshot's view did not hold, and the prepared one hands the replaced journal's
// handle back for its caller to close; a failed append breaks the journal until a full write, and loses no commit; a delta
// larger than one frame is split and joined again; the commits of several processes in one journal are told apart, so a delta is
// judged in the view its own process had, or in none, as is one of a process that had other mounts; types are stored by name, and
// a name this build does not know waits Schemaless; a snapshot that lost its rule outputs replays no rule hashes.
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/RecordFrames.h"
#include "Assets/Documents/DocumentTestTypes.h"
#include "JournalTestAccess.h"
#include "Reflect/ScopedTestTypes.h"
#include "Reflect/TypeRegistry.h"
#include "SnapshotTestUtils.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::snapshot_test;


namespace
{
// A delta that sets every member, removes and clears included.
SRegistryDelta MakeEveryMember ()
{
	SRegistryDelta delta = MakeContent();
	delta.Sequence = 77u;
	delta.FolderRemoves = { "/Project/Old" };
	delta.FileRemoves = { "/Project/T/old.png" };
	delta.RecordRemoves = { "/Project/T/older.png" };
	delta.RuleFileRemoves = { SRuleFileUpsert { "Project", "/Project/Old", 5u } };
	delta.ProblemClears = {
		SProblemsClear { "/Project/T", EProblemSource::Rules },
		SProblemsClear { "/Project/U", EProblemSource::Unclaimed }
	};
	delta.FileUpserts[0].ContentHash.reset();
	delta.FileUpserts[1].MTime = -42;
	SDiagnostic full = MakeWarning("/Project/T/Rock.png", "every field", DiagnosticCode("REF007"));
	full.File = "Content/T/Assets.yml";
	full.Line = 3u;
	full.Column = 9u;
	full.FieldPath = "Rules[0].Match";
	delta.Problems.push_back(SProblemsSet { "/Project/T/Rock.png", EProblemSource::Analyze, { full } });
	delta.Problems.push_back(SProblemsSet {
		"/Project/T", EProblemSource::Unclaimed, { MakeWarning("/Project/T", "unclaimed", DiagnosticCode("RULE002")) }
	});
	delta.RecordUpserts[0].Tags.push_back(STagDecl { "Channels", STagValue::FromInt64(-3) });
	delta.MetaCopyRemoves = { MakeTestGuid("gone copy") };
	delta.TombstoneRemoves = { MakeTestGuid("gone tombstone"), MakeTestGuid("another") };
	return delta;
}

std::vector<uint8> Encode (const SRegistryDelta& Delta)
{
	std::vector<uint8> bytes;
	EncodeRegistryDelta(Delta, bytes);
	return bytes;
}

// A material edit as F3 would commit it after a re-analyze.
SRegistryDelta MakeEdit (uint32 I)
{
	SRegistryDelta delta;
	delta.Sequence = I;
	AddMaterial(delta, "/Project/M/m.frtmat.yml", { "/Project/T/Rock.png" });
	AddTexture(delta, FString::Format("/Project/T/New{}.png", I), 8 + I, 8);
	return delta;
}

// Commits a delta the way F3 does: journal first, at the revision the commit will get.
void CommitJournaled (CRegistryStore& Store, CRegistryJournal& Journal, SRegistryDelta&& Delta)
{
	FString error;
	ASSERT_TRUE(Journal.Append(Delta, Store.GetRevision() + 1u, &error)) << error.CStr();
	Store.Commit(std::move(Delta));
}


class JournalTest : public SnapshotTest
{
protected:
	virtual void SetUp () override
	{
		SnapshotTest::SetUp();
		Snapshot = Dir / "AssetRegistry.snapshot";
		Journal = GetJournalPath(Snapshot);
		Store.Commit(MakeContent());
		ASSERT_TRUE(WriteSnapshot(Store.Live(), {}, Snapshot, ProjectId, 0u));
	}

	SSnapshotLoadResult Load (CRegistryStore& Into)
	{
		const SSnapshotSource sources[] = { SSnapshotSource { Snapshot, ProjectId } };
		return LoadSnapshots(Into, sources);
	}

	std::filesystem::path Snapshot;
	std::filesystem::path Journal;
	SGuid ProjectId = SGuid::NewRandom();
	CRegistryStore Store;
};
}


// ---------------- Encoding ----------------

// The readers bound a stored enum by its last value: a value appended for M4 must not read as a corrupt frame.
TEST(JournalEncodingTest, TheLastValuesOfTheStoredEnumsSurviveEncoding)
{
	SRegistryDelta delta;
	delta.FileUpserts.push_back(MakeStatFile("/Project/T/Rock.png.meta", 90u, 1u, EFileClass::Meta));
	delta.FileUpserts[0].Meta = SFileMetaState { EMetaState::MissingMeta, 0x5EEDu };
	delta.ProblemClears = { SProblemsClear { "/Project/T", EProblemSource::Lifecycle } };
	delta.Problems.push_back(SProblemsSet {
		"/Project/T/Rock.png", EProblemSource::Lifecycle, { MakeWarning("/Project/T/Rock.png", "no meta", Meta001) }
	});

	const std::optional<SRegistryDelta> decoded = DecodeRegistryDelta(Encode(delta));
	ASSERT_TRUE(decoded.has_value());
	ASSERT_EQ(decoded->FileUpserts.size(), 1u);
	EXPECT_EQ(decoded->FileUpserts[0].Class, EFileClass::Meta);
	ASSERT_TRUE(decoded->FileUpserts[0].Meta.has_value());
	EXPECT_EQ(*decoded->FileUpserts[0].Meta, (SFileMetaState { EMetaState::MissingMeta, 0x5EEDu }));
	ASSERT_EQ(decoded->ProblemClears.size(), 1u);
	EXPECT_EQ(decoded->ProblemClears[0].Source, EProblemSource::Lifecycle);
	ASSERT_EQ(decoded->Problems.size(), 1u);
	EXPECT_EQ(decoded->Problems[0].Source, EProblemSource::Lifecycle);
}

// And one past them still does: the bound moved, it did not go away.
TEST(JournalEncodingTest, AValuePastTheLastOfAStoredEnumIsACorruptFrame)
{
	SRegistryDelta delta;
	delta.ProblemClears = { SProblemsClear { "/Project/T", EProblemSource::Lifecycle } };
	std::vector<uint8> bytes = Encode(delta);
	// Only empty lists follow the clear: its source is the last byte that holds this value.
	const auto source = std::find(bytes.rbegin(), bytes.rend(), static_cast<uint8>(EProblemSource::Lifecycle));
	ASSERT_NE(source, bytes.rend());
	EXPECT_TRUE(DecodeRegistryDelta(bytes).has_value());
	*source = static_cast<uint8>(EProblemSource::Lifecycle) + 1u;
	EXPECT_FALSE(DecodeRegistryDelta(bytes).has_value());
}

TEST(JournalEncodingTest, EveryMemberOfADeltaSurvivesItsEncoding)
{
	const SRegistryDelta delta = MakeEveryMember();
	const std::vector<uint8> bytes = Encode(delta);
	const std::optional<SRegistryDelta> decoded = DecodeRegistryDelta(bytes);
	ASSERT_TRUE(decoded.has_value());
	EXPECT_EQ(Encode(*decoded), bytes);
	EXPECT_EQ(decoded->Sequence, 77u);
	EXPECT_EQ(decoded->Mounts.size(), delta.Mounts.size());
	EXPECT_TRUE(decoded->Mounts[2].bCaseSensitive);
	EXPECT_FALSE(decoded->FileUpserts[0].ContentHash.has_value());
	EXPECT_EQ(decoded->FileUpserts[1].MTime, -42);
	EXPECT_EQ(decoded->FileUpserts[1].Identity, delta.FileUpserts[1].Identity);
	EXPECT_EQ(decoded->FileUpserts[1].ContentHash, delta.FileUpserts[1].ContentHash);
	EXPECT_EQ(decoded->Problems.back().Diagnostics, delta.Problems.back().Diagnostics);
	EXPECT_EQ(decoded->RecordUpserts[0].Tags.back().Value, STagValue::FromInt64(-3));
	// M4's identity members (journal format 4).
	const SRecordUpsert& moved = *std::find_if(
		decoded->RecordUpserts.begin(), decoded->RecordUpserts.end(),
		[] (const SRecordUpsert& Record) { return Record.FileMountPath == "/Project/T/Moved.png"; });
	EXPECT_EQ(moved.Aliases, (std::vector<SAssetId> { SAssetId { MakeTestGuid("absorbed"), 0u } }));
	EXPECT_EQ(moved.FormerPaths, std::vector<FString> { "/Project/T/Stone.png" });
	ASSERT_EQ(decoded->MetaCopies.size(), delta.MetaCopies.size());
	EXPECT_EQ(decoded->MetaCopies[0].Bytes, delta.MetaCopies[0].Bytes);
	EXPECT_EQ(decoded->MetaCopies[0].Hash, delta.MetaCopies[0].Hash);
	EXPECT_EQ(decoded->MetaCopies[0].SourcePath, delta.MetaCopies[0].SourcePath);
	ASSERT_EQ(decoded->Tombstones.size(), delta.Tombstones.size());
	EXPECT_EQ(decoded->Tombstones[0].LastPath, delta.Tombstones[0].LastPath);
	EXPECT_EQ(decoded->Tombstones[0].Identity, delta.Tombstones[0].Identity);
	EXPECT_EQ(decoded->Tombstones[0].Hash, delta.Tombstones[0].Hash);
	EXPECT_EQ(decoded->Tombstones[0].RemovedFileTime, delta.Tombstones[0].RemovedFileTime);
	EXPECT_EQ(decoded->MetaCopyRemoves, delta.MetaCopyRemoves);
	EXPECT_EQ(decoded->TombstoneRemoves, delta.TombstoneRemoves);

	// Both stores answer alike.
	CRegistryStore a;
	CRegistryStore b;
	a.Commit(MakeEveryMember());
	b.Commit(SRegistryDelta(*decoded));
	EXPECT_EQ(Dump(a.Live()), Dump(b.Live()));

	// Cut short or followed by anything, it is refused.
	EXPECT_FALSE(DecodeRegistryDelta(std::span<const uint8>(bytes).first(bytes.size() - 1u)).has_value());
	std::vector<uint8> longer = bytes;
	longer.push_back(0u);
	EXPECT_FALSE(DecodeRegistryDelta(longer).has_value());
	for (size_t cut = 0u; cut < bytes.size(); cut += 97u)
	{
		EXPECT_FALSE(DecodeRegistryDelta(std::span<const uint8>(bytes).first(cut)).has_value()) << cut;
	}
}


namespace
{
// Replaces a length-prefixed text in encoded bytes by another of the same length.
void ReplaceText (std::vector<uint8>& Bytes, FStringView From, FStringView To)
{
	ASSERT_EQ(From.Len(), To.Len());
	std::vector<uint8> needle { static_cast<uint8>(From.Len()) };
	needle.insert(needle.end(), From.AsBytes().begin(), From.AsBytes().end());
	const auto found = std::search(Bytes.begin(), Bytes.end(), needle.begin(), needle.end());
	ASSERT_NE(found, Bytes.end());
	std::copy(To.AsBytes().begin(), To.AsBytes().end(), found + 1);
	EXPECT_EQ(std::search(found + 1, Bytes.end(), needle.begin(), needle.end()), Bytes.end())
		<< "stored once per delta";
}

const SRecordUpsert& FindUpsert (const SRegistryDelta& Delta, FStringView Path)
{
	const auto found = std::find_if(
		Delta.RecordUpserts.begin(), Delta.RecordUpserts.end(),
		[&] (const SRecordUpsert& Record) { return Record.FileMountPath.View() == Path; });
	EXPECT_NE(found, Delta.RecordUpserts.end());
	return found != Delta.RecordUpserts.end() ? *found : Delta.RecordUpserts.front();
}
}


TEST(JournalEncodingTest, TypesAreStoredByNameAndAnUnknownNameWaitsSchemalessWithItsTags)
{
	// The bytes name the types (never a TypeId, which another process numbers differently). Another module's names:
	// the action's type and the model's mesh sub-entry type are unknown here, so they wait as pending (M5) with their
	// tags and the TagSchemaHash they were gathered under, for the type to register.
	std::vector<uint8> bytes = Encode(MakeContent());
	ReplaceText(bytes, "frt.InputAction", "Game.WeaponType");
	ReplaceText(bytes, "frt.Mesh", "Game.Gun");
	const std::optional<SRegistryDelta> decoded = DecodeRegistryDelta(bytes);
	ASSERT_TRUE(decoded.has_value());

	const SRecordUpsert& action = FindUpsert(*decoded, "/Project/Input/Jump.frtinputaction");
	EXPECT_EQ(action.Type, reflect::InvalidTypeId);
	EXPECT_EQ(action.Pending.Name, "Game.WeaponType");
	EXPECT_EQ(action.Pending.TagSchemaHash, ComputeTagSchemaHash(reflect::core_types::Get().InputAction));
	EXPECT_EQ(action.AssetType, EAssetTypeIndex::Unknown);   // the asset-type name went too
	// Its flags as stored: Schemaless | StaleTags are the store's marks of a pending entry, added (and known) by the store.
	EXPECT_FALSE(HasAnyFlags(action.Flags, ERecordFlags::Schemaless | ERecordFlags::StaleTags));
	EXPECT_EQ(action.Tags.size(), 1u);
	const SRecordUpsert& map = FindUpsert(*decoded, "/Project/Input/Map.frtinputmap");
	EXPECT_EQ(map.Type, reflect::core_types::Get().InputActionMap);
	EXPECT_FALSE(HasAnyFlags(map.Flags, ERecordFlags::Schemaless | ERecordFlags::StaleTags));
	EXPECT_EQ(map.Tags.size(), 2u);

	// A sub-entry of an unknown type waits too (its owner StaleTags in the store); its other sub-entries keep theirs.
	const SRecordUpsert& model = FindUpsert(*decoded, "/Project/Hero.gltf");
	EXPECT_EQ(model.Type, reflect::core_types::Get().Model);
	EXPECT_FALSE(HasAnyFlags(model.Flags, ERecordFlags::Schemaless | ERecordFlags::StaleTags));
	EXPECT_EQ(model.Tags.size(), 2u);
	ASSERT_EQ(model.SubEntries.size(), 3u);
	EXPECT_EQ(model.SubEntries[0].Type, reflect::InvalidTypeId);
	EXPECT_EQ(model.SubEntries[0].Pending.Name, "Game.Gun");
	EXPECT_FALSE(HasAnyFlags(model.SubEntries[0].Flags, ERecordFlags::Schemaless | ERecordFlags::StaleTags));
	EXPECT_EQ(model.SubEntries[0].Tags.size(), 1u);
	EXPECT_EQ(model.AssetType, EAssetTypeIndex::Model);
	EXPECT_EQ(model.SubEntries[2].Type, reflect::core_types::Get().Texture);
	EXPECT_EQ(model.SubEntries[2].Tags.size(), 1u);

	// The store takes the decoded delta: the action waits for its type.
	CRegistryStore store;
	store.Commit(SRegistryDelta(*decoded));
	const SAssetData data = GetData(store.Live(), "/Project/Input/Jump.frtinputaction");
	EXPECT_EQ(data.Type, reflect::core_types::Get().Unknown);
	EXPECT_TRUE(HasAllFlags(data.Flags, ERecordFlags::Schemaless | ERecordFlags::StaleTags));
	EXPECT_EQ(store.GetPendingCount(), 2u);   // the action and the mesh sub-entry, tags kept
	const SAssetData hero = GetData(store.Live(), "/Project/Hero.gltf");
	EXPECT_TRUE(HasAnyFlags(hero.Flags, ERecordFlags::StaleTags)) << "a pending sub-entry's record";
	EXPECT_FALSE(HasAnyFlags(hero.Flags, ERecordFlags::Schemaless));
}

TEST(JournalEncodingTest, ADeltaSplitByMountKeepsEachPartWhole)
{
	const SRegistryDelta delta = MakeEveryMember();
	const SRegistryDelta project = FilterDeltaByMount(delta, [] (FStringView Mount) { return Mount == "Project"; });
	const SRegistryDelta others = FilterDeltaByMount(delta, [] (FStringView Mount) { return Mount != "Project"; });
	EXPECT_EQ(project.Sequence, delta.Sequence);
	EXPECT_EQ(project.Mounts.size(), 1u);
	EXPECT_EQ(project.FileUpserts.size() + others.FileUpserts.size(), delta.FileUpserts.size());
	EXPECT_EQ(project.RecordUpserts.size() + others.RecordUpserts.size(), delta.RecordUpserts.size());
	EXPECT_EQ(project.Problems.size() + others.Problems.size(), delta.Problems.size());
	EXPECT_EQ(project.RuleFileUpserts.size() + others.RuleFileUpserts.size(), delta.RuleFileUpserts.size());
	EXPECT_EQ(project.ProblemClears.size(), 2u);
	// Meta copies by their source, tombstones by their last path; a removal by GUID goes to every part.
	EXPECT_EQ(project.MetaCopies.size(), 1u);
	EXPECT_EQ(others.MetaCopies.size(), 1u);
	EXPECT_EQ(project.Tombstones.size(), 1u);
	EXPECT_EQ(others.Tombstones.size(), 1u);
	EXPECT_EQ(project.MetaCopyRemoves, delta.MetaCopyRemoves);
	EXPECT_EQ(others.TombstoneRemoves, delta.TombstoneRemoves);
	for (const SRecordUpsert& record : others.RecordUpserts)
	{
		EXPECT_FALSE(record.FileMountPath.StartsWith("/Project/")) << record.FileMountPath.CStr();
	}
	// A part keeps its records whole: the model's edge into another mount stays with it.
	const auto model = std::find_if(
		project.RecordUpserts.begin(), project.RecordUpserts.end(),
		[] (const SRecordUpsert& Record) { return Record.FileMountPath == "/Project/Hero.gltf"; });
	ASSERT_NE(model, project.RecordUpserts.end());
	EXPECT_EQ(model->Edges.size(), 4u);
}


// ---------------- Load = snapshot + journal ----------------

TEST_F(JournalTest, ASnapshotPlusItsJournalLoadsTheLatestState)
{
	CRegistryJournal journal;
	FString error;
	ASSERT_TRUE(journal.Open(Journal, ProjectId, Store.GetRevision(), {}, &error)) << error.CStr();
	for (uint32 i = 0u; i < 3u; ++i)
	{
		CommitJournaled(Store, journal, MakeEdit(i));
	}
	SRegistryDelta removal;
	removal.FileRemoves.push_back("/Project/notes.txt");
	removal.FolderRemoves.push_back("/Project/Empty");
	CommitJournaled(Store, journal, std::move(removal));
	CommitJournaled(Store, journal, SRegistryDelta {});   // nothing to write
	EXPECT_EQ(journal.GetStats().Commits, 4u);
	journal.Close();

	CRegistryStore loaded;
	const SSnapshotLoadResult result = Load(loaded);
	const SSnapshotFileReport& report = result.Files[0];
	EXPECT_TRUE(report.bJournalFound);
	EXPECT_TRUE(report.bJournalUsed) << report.JournalMessage.CStr();
	EXPECT_FALSE(report.bJournalTornTail);
	EXPECT_EQ(report.JournalCommits, 4u);
	ExpectSameContent(Store.Live(), loaded.Live());
}

/**
 * A validator's view behind its commit survives the journal (M5 open item 14, review finding): a material whose DATA007
 * was found against a view before a commit that changed the texture it references is flagged StaleTags when it commits
 * (the change ring names the texture). A replay cannot read the journaling process's ring or revisions, so the journal
 * keeps the delta's ValidatedAtRevision, and ReadJournal says "some commit came between" and which commits that view held:
 * the replay makes the view again and flags the material too, and the loaded store agrees with the live one on what the
 * next start analyzes.
 */
TEST_F(JournalTest, AReplayFlagsTheRecordAValidatorCheckedAgainstAViewBeforeAnEarlierCommit)
{
	CRegistryJournal journal;
	FString error;
	ASSERT_TRUE(journal.Open(Journal, ProjectId, Store.GetRevision(), {}, &error)) << error.CStr();
	const uint64 viewRevision = Store.GetRevision();   // the material's Analyze took this view
	SRegistryDelta texture;
	AddTexture(texture, "/Project/T/Rock.png", 128, 128);   // commits while the material's job runs
	CommitJournaled(Store, journal, std::move(texture));
	SRegistryDelta material;
	AddMaterial(material, "/Project/M/v.frtmat.yml", { "/Project/T/Rock.png" });
	material.Problems.push_back(SProblemsSet {
		"/Project/M/v.frtmat.yml",
		EProblemSource::Analyze,
		{ MakeWarning("/Project/M/v.frtmat.yml", "a validator failed", Data007) }
	});
	material.ValidatedAtRevision = viewRevision;
	CommitJournaled(Store, journal, std::move(material));
	ASSERT_TRUE(HasAnyFlags(GetData(Store.Live(), "/Project/M/v.frtmat.yml").Flags, ERecordFlags::StaleTags))
		<< "live: the ring names the texture";
	journal.Close();

	const SJournalContents contents = ReadJournal(Journal);
	ASSERT_EQ(contents.Deltas.size(), 2u);
	EXPECT_EQ(contents.Deltas[0].ValidatedAtRevision, 0u);
	EXPECT_EQ(contents.Deltas[1].ValidatedAtRevision, ValidatedBeforeAnEarlierCommit);
	EXPECT_EQ(contents.ValidatedAfter, (std::vector<uint32> { 0u, 0u }))
		<< "neither the texture nor, in the material's view, its commit";
	CRegistryStore loaded;
	const SSnapshotLoadResult result = Load(loaded);
	ASSERT_TRUE(result.Files[0].bJournalUsed) << result.Files[0].JournalMessage.CStr();
	EXPECT_TRUE(HasAnyFlags(GetData(loaded.Live(), "/Project/M/v.frtmat.yml").Flags, ERecordFlags::StaleTags))
		<< "replayed: analyzed again at the next start, as live";
	ExpectSameContent(Store.Live(), loaded.Live());
}


namespace
{
constexpr FStringLiteral AmmoPath = "/Project/Data/Ammo.frt";

// A table whose rows have these keys, each with the id of the key after it (the key itself: a row that was never renamed).
SRegistryDelta MakeAmmo (std::initializer_list<std::pair<FStringView, FStringView>> Rows, FStringView Path = AmmoPath)
{
	SRecordUpsert table = MakeRecord(Path, reflect::core_types::Get().DataTable, "Document");
	for (const auto& [key, idOf] : Rows)
	{
		table.SubEntries.push_back(SSubEntryDecl {
			FString(key), MakeRowId(idOf), test::CScopedTestTypes::Find<test::documents::SAmmoRow>(),
			key == idOf ? ERecordFlags::None : ERecordFlags::PinnedId, {}
		});
	}
	AppendRenamedSubAliases(table.Guid, table.SubEntries, table.Aliases);
	SRegistryDelta delta;
	delta.FileUpserts.push_back(MakeFile(Path));
	delta.RecordUpserts.push_back(std::move(table));
	return delta;
}

// A weapon at Path whose validators passed in View, with a reference to the row of that key in Table.
void AddWeapon (
	SRegistryDelta& Delta,
	FStringView Path,
	FStringView Key,
	const std::shared_ptr<const CRegistryView>& View,
	FStringView Table = AmmoPath)
{
	SEdgeDecl edge;
	edge.Target = SAssetId { MakeProvisionalGuid(Table), MakeRowId(Key) };
	edge.TargetPath = FString(Table);
	edge.Flags = EDepFlags::Declared | EDepFlags::Row;
	edge.FieldPath = "Ammo";
	SRecordUpsert weapon = MakeRecord(Path, test::CScopedTestTypes::Find<test::documents::SWeaponData>(), "Document");
	weapon.Edges.push_back(std::move(edge));
	Delta.FileUpserts.push_back(MakeFile(Path));
	Delta.RecordUpserts.push_back(std::move(weapon));
	Delta.ValidatedAtRevision = View->GetRevision();
	Delta.ValidatedIn = View;
}

bool IsStale (const CRegistryStore& Store, FStringView Path)
{
	return HasAnyFlags(GetData(Store.Live(), Path).Flags, ERecordFlags::StaleTags);
}
}


// Several files analyzed under one view commit one after another, and the next start replays them in that order: it analyzes
// again what the process that wrote them would have, no more (a reference that leads nowhere yet, or for good, is nothing a
// passed validator missed) and no less (one that leads to another row than in that view, though it leads somewhere).
TEST_F(JournalTest, AReplayAnalyzesAgainTheRecordsThatPassedAsTheirProcessDid)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<test::documents::SAmmoRow>(), test::TypeDescOf<test::documents::SWeaponData>()
	};
	ASSERT_TRUE(types.IsRegistered());
	Store.Commit(MakeAmmo({ { "Money", "Money" }, { "Tin", "Tin" } }));
	ASSERT_TRUE(WriteSnapshot(Store.Live(), {}, Snapshot, ProjectId, 0u));
	CRegistryJournal journal;
	ASSERT_TRUE(journal.Open(Journal, ProjectId, Store.GetRevision(), {}));

	const std::shared_ptr<const CRegistryView> view = Store.Acquire();
	CommitJournaled(Store, journal, MakeAmmo({ { "Money", "Gold" }, { "Tin", "Tin" } }));   // the id of the key Money is an alias's now
	for (const auto& [path, key] : {
		std::pair<FStringView, FStringView>("/Project/ByMoney.frt", "Money"),
		std::pair<FStringView, FStringView>("/Project/ByTin.frt", "Tin"),
		std::pair<FStringView, FStringView>("/Project/ByCoin.frt", "Coin"),
		std::pair<FStringView, FStringView>("/Project/ByGhost.frt", "Ghost")
	})
	{
		SRegistryDelta weapon;
		AddWeapon(weapon, path, key, view);
		CommitJournaled(Store, journal, std::move(weapon));
	}
	CommitJournaled(Store, journal, MakeAmmo({ { "Money", "Gold" }, { "Tin", "Tin" }, { "Coin", "Coin" } }));
	journal.Close();
	EXPECT_TRUE(IsStale(Store, "/Project/ByMoney.frt"));
	EXPECT_FALSE(
		IsStale(Store, "/Project/ByTin.frt") || IsStale(Store, "/Project/ByCoin.frt")
		|| IsStale(Store, "/Project/ByGhost.frt"));

	CRegistryStore loaded;
	ASSERT_TRUE(Load(loaded).Files[0].bJournalUsed);
	for (const FStringView path : {
		FStringView("/Project/ByMoney.frt"), FStringView("/Project/ByTin.frt"), FStringView("/Project/ByCoin.frt"),
		FStringView("/Project/ByGhost.frt")
	})
	{
		EXPECT_EQ(IsStale(loaded, path), IsStale(Store, path)) << path.ToStdString();
	}
	ExpectSameContent(Store.Live(), loaded.Live());
}

// A full write between a file's Analyze and its commit: the snapshot is of a commit its validators did not see, and nothing
// tells what that one changed. The record is analyzed once more.
TEST_F(JournalTest, AReplayAnalyzesAgainTheRecordWhoseViewIsOlderThanTheSnapshot)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<test::documents::SAmmoRow>(), test::TypeDescOf<test::documents::SWeaponData>()
	};
	ASSERT_TRUE(types.IsRegistered());
	Store.Commit(MakeAmmo({ { "Money", "Money" } }));
	const std::shared_ptr<const CRegistryView> view = Store.Acquire();
	Store.Commit(MakeAmmo({ { "Money", "Gold" } }));
	ASSERT_TRUE(WriteSnapshot(Store.Live(), {}, Snapshot, ProjectId, 0u));
	CRegistryJournal journal;
	ASSERT_TRUE(journal.Open(Journal, ProjectId, Store.GetRevision(), {}));
	SRegistryDelta weapon;
	AddWeapon(weapon, "/Project/ByMoney.frt", "Money", view);
	CommitJournaled(Store, journal, std::move(weapon));
	journal.Close();
	EXPECT_TRUE(IsStale(Store, "/Project/ByMoney.frt"))
		<< "it passed on a row that its reference does not lead to any more";

	CRegistryStore loaded;
	ASSERT_TRUE(Load(loaded).Files[0].bJournalUsed);
	EXPECT_TRUE(IsStale(loaded, "/Project/ByMoney.frt"));
}

/**
 * Three processes and one journal. The first commits once without a frame (a compaction, as a delta of another snapshot's
 * mounts does), and its mounts are not replayed: the second starts from a lower revision than the first reached. A weapon is
 * analyzed there while its table still stands, and commits after the table has gone; the process ends before the weapon's next
 * Analyze. The third finds the view the weapon was analyzed in among the second's commits, not among the first's of those numbers.
 */
TEST_F(JournalTest, AReplayLooksForAViewAmongTheCommitsOfTheProcessThatHadIt)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<test::documents::SAmmoRow>(), test::TypeDescOf<test::documents::SWeaponData>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const uint64 base = Store.GetRevision();
	const auto start = [&] (CRegistryStore& Process, CRegistryJournal& Of)   // as CAssetRegistry does
	{
		ASSERT_TRUE(Load(Process).AnyLoaded());
		ASSERT_TRUE(Of.Open(Journal, ProjectId, base, {}));
		SRegistryDelta mounts = MakeMountsDelta();
		mounts.Mounts.push_back(MakeMount("Plugin.Trees", FirstPluginMountId, true));   // as in the snapshot
		CommitJournaled(Process, Of, std::move(mounts));
	};
	{
		CRegistryStore first;
		CRegistryJournal journal;
		start(first, journal);
		CommitJournaled(first, journal, MakeEdit(1u));
		first.CompactTables();
		CommitJournaled(first, journal, MakeEdit(2u));
		CommitJournaled(first, journal, MakeAmmo({ { "Money", "Money" } }));
		ASSERT_EQ(first.GetRevision(), base + 5u);
	}
	CRegistryStore second;
	{
		CRegistryJournal journal;
		start(second, journal);
		ASSERT_EQ(second.GetRevision(), base + 4u) << "three commits replayed, and the mounts";
		const std::shared_ptr<const CRegistryView> view = second.Acquire();
		SRegistryDelta removal;
		removal.FileRemoves.push_back(FString(AmmoPath));
		CommitJournaled(second, journal, std::move(removal));
		SRegistryDelta weapon;
		AddWeapon(weapon, "/Project/ByMoney.frt", "Money", view);
		CommitJournaled(second, journal, std::move(weapon));
	}
	EXPECT_TRUE(IsStale(second, "/Project/ByMoney.frt")) << "it passed on a row that went before its commit";

	const SJournalContents contents = ReadJournal(Journal);
	EXPECT_EQ(
		contents.Revisions,
		(std::vector<uint64> { base + 1u, base + 2u, base + 4u, base + 5u, base + 4u, base + 5u, base + 6u }));
	EXPECT_EQ(contents.ValidatedAfter, (std::vector<uint32> { 0u, 1u, 2u, 3u, 4u, 5u, 5u }));
	CRegistryStore third;
	ASSERT_TRUE(Load(third).Files[0].bJournalUsed);
	EXPECT_TRUE(IsStale(third, "/Project/ByMoney.frt"));
	ExpectSameContent(second.Live(), third.Live());
}

// Where one process's commits end and the next one's begin: where the revisions do not rise, and at the mounts each start commits
// first. A view from before a run is what its process loaded, all the commits before the run; but where the revisions rise into
// the mounts, a view older than them might be of the same process, and none is named.
TEST_F(JournalTest, AViewIsSoughtAmongTheCommitsOfItsOwnProcessAndNotNamedWhereThoseCannotBeTold)
{
	struct SCommit
	{
		uint64 Revision;
		uint64 ValidatedAt;
		bool bStart;
		uint32 After;   // wanted
	};
	const SCommit commits[] = {
		{ 101u, 0u, true, 0u }, { 102u, 0u, false, 1u }, { 104u, 0u, false, 2u },
		{ 105u, 102u, false, 2u }, { 106u, 100u, false, 0u },
		{ 104u, 0u, true, 5u }, { 105u, 0u, false, 6u }, { 107u, 104u, false, 6u },
		{ 108u, 103u, false, 5u }, { 109u, 105u, false, 7u },
		{ 200u, 0u, true, 10u }, { 201u, 0u, false, 11u }, { 203u, 200u, false, 11u }, { 204u, 150u, false, 10u },
		{ 205u, 105u, false, ViewBeforeJournal }, { 206u, 99u, false, ViewBeforeJournal },
		{ 150u, 0u, false, 16u }, { 152u, 150u, false, 17u }, { 153u, 149u, false, 16u },
		{ 153u, 0u, true, 19u }, { 155u, 153u, false, 20u }, { 156u, 152u, false, 19u }
	};
	CRegistryJournal journal;
	ASSERT_TRUE(journal.Open(Journal, ProjectId, 100u, {}));
	std::vector<uint32> wanted;
	for (const SCommit& commit : commits)
	{
		SRegistryDelta delta = commit.bStart ? MakeMountsDelta() : MakeEdit(static_cast<uint32>(wanted.size()));
		delta.ValidatedAtRevision = commit.ValidatedAt;
		ASSERT_TRUE(journal.Append(delta, commit.Revision));
		wanted.push_back(commit.After);
	}
	journal.Close();
	EXPECT_EQ(ReadJournal(Journal).ValidatedAfter, wanted);
}

/**
 * A plugin that is away for a while (a branch without it), or is new since the snapshot. A process that took other mounts from the
 * snapshot than are taken here went on with the journal, and no view that the replay makes is one its validators looked in. A record
 * it brought is analyzed again when it has a reference, also when its last delta is an evaluation without validators. What a process
 * with the same mounts brought is judged as ever, in the same journal too.
 */
TEST_F(JournalTest, AReplayAnalyzesAgainWhatAProcessWithOtherMountsBrought)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<test::documents::SAmmoRow>(), test::TypeDescOf<test::documents::SWeaponData>()
	};
	ASSERT_TRUE(types.IsRegistered());
	constexpr FStringLiteral treesAmmo = "/Plugin.Trees/Ammo.frt";
	constexpr FStringLiteral rocksAmmo = "/Plugin.Rocks/Ammo.frt";
	Store.Commit(MakeAmmo({ { "Money", "Money" } }, treesAmmo));
	ASSERT_TRUE(WriteSnapshot(Store.Live(), {}, Snapshot, ProjectId, 0u));
	const SSnapshotSource sources[] = { SSnapshotSource { Snapshot, ProjectId } };

	const std::vector<SMountUpsert> bare = MakeMountsDelta().Mounts;
	std::vector<SMountUpsert> trees = bare;
	trees.push_back(MakeMount("Plugin.Trees", FirstPluginMountId, true));
	std::vector<SMountUpsert> folded = bare;
	folded.push_back(MakeMount("Plugin.Trees", FirstPluginMountId));
	std::vector<SMountUpsert> rocks = trees;
	rocks.push_back(MakeMount("Plugin.Rocks", FirstPluginMountId + 1u));
	// A process with these mounts, which ends without a full write: a weapon's Analyze, and its evaluation again by the rules alone.
	// bWriter: the one that wrote the snapshot, whose start is not in the journal.
	const auto run = [&] (
		const std::vector<SMountUpsert>& Mounts,
		FStringView Path,
		FStringView Table,
		bool bFailed,
		bool bWriter = false)
	{
		CRegistryStore process;
		ASSERT_TRUE(LoadSnapshots(process, sources, Mounts).AnyLoaded());
		CRegistryJournal journal;
		ASSERT_TRUE(journal.Open(Journal, ProjectId, Store.GetRevision(), {}));
		if (!bWriter)
		{
			SRegistryDelta start;
			start.Mounts = Mounts;
			CommitJournaled(process, journal, std::move(start));
		}
		if (Table == rocksAmmo)
		{
			CommitJournaled(process, journal, MakeAmmo({ { "Money", "Money" } }, rocksAmmo));
		}
		SRegistryDelta weapon;
		AddWeapon(weapon, Path, "Money", process.Acquire(), Table);
		if (bFailed)
		{
			weapon.Problems.push_back(SProblemsSet {
				FString(Path), EProblemSource::Analyze, { MakeWarning(Path, "no such ammo", Data007) }
			});
		}
		SRegistryDelta again = weapon;
		again.ValidatedAtRevision = 0u;
		again.ValidatedIn = nullptr;
		again.RecordUpserts[0].RuleLabels = { "Weapons" };
		CommitJournaled(process, journal, std::move(weapon));
		CommitJournaled(process, journal, std::move(again));
		EXPECT_FALSE(IsStale(process, Path)) << "its validators saw what it has";
	};

	struct SCase
	{
		FStringView Name;
		const std::vector<SMountUpsert>& Then;
		const std::vector<SMountUpsert>& Now;
		FStringView Table;
		bool bFailed;
		bool bAgain;   // wanted
		bool bWriter = false;
	};
	const SCase cases[] = {
		{ "failed while the plugin was away", bare, trees, treesAmmo, true, true },
		{
			"failed while the plugin's volume had another case rule, so that nothing of the snapshot's was taken",
			folded, trees, treesAmmo, true, true
		},
		{ "passed before the plugin went", trees, bare, treesAmmo, false, true },
		{
			"passed in the process that wrote the snapshot, before the plugin went", trees, bare, treesAmmo, false,
			true, true
		},
		{ "passed on a plugin the snapshot does not hold", rocks, rocks, rocksAmmo, false, true },
		{ "passed, the plugin there then and now", trees, trees, treesAmmo, false, false },
		{ "passed in the process that wrote the snapshot", trees, trees, treesAmmo, false, false, true },
		{ "failed, the plugin away then and now", bare, bare, treesAmmo, true, false }
	};
	for (const SCase& test : cases)
	{
		SCOPED_TRACE(test.Name.ToStdString());
		ASSERT_TRUE(platform::RemoveFile(Journal));
		run(test.Then, "/Project/First.frt", test.Table, test.bFailed, test.bWriter);
		run(trees, "/Project/Second.frt", treesAmmo, false);
		CRegistryStore next;
		const SSnapshotFileReport report = LoadSnapshots(next, sources, test.Now).Files[0];
		ASSERT_TRUE(report.bJournalUsed) << report.JournalMessage.CStr();
		EXPECT_EQ(IsStale(next, "/Project/First.frt"), test.bAgain);
		EXPECT_EQ(IsStale(next, "/Project/Second.frt"), &test.Now == &bare)
			<< "of a process that had Plugin.Trees, as the snapshot has";
	}
}

// The views a replay makes again hold the pages that later commits copied: each goes with the last delta that names it.
TEST_F(JournalTest, AReplayedDeltaIsGoneWithItsViewOnceItIsCommitted)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<test::documents::SAmmoRow>(), test::TypeDescOf<test::documents::SWeaponData>()
	};
	ASSERT_TRUE(types.IsRegistered());
	CRegistryJournal journal;
	ASSERT_TRUE(journal.Open(Journal, ProjectId, Store.GetRevision(), {}));
	const std::shared_ptr<const CRegistryView> view = Store.Acquire();
	CommitJournaled(Store, journal, MakeAmmo({ { "Money", "Money" } }));
	SRegistryDelta weapon;
	AddWeapon(weapon, "/Project/ByMoney.frt", "Money", view);
	CommitJournaled(Store, journal, std::move(weapon));
	journal.Close();

	const SSnapshotSource sources[] = { SSnapshotSource { Snapshot, ProjectId } };
	SLoadedSnapshots loaded = ReadSnapshots(sources);
	ASSERT_EQ(loaded.JournalDeltas.size(), 2u);
	ASSERT_EQ(loaded.JournalDeltas[1].ValidatedAtRevision, ValidatedBeforeAnEarlierCommit);
	CRegistryStore next;
	AdoptSnapshots(next, std::move(loaded));
	ExpectSameContent(Store.Live(), next.Live());
	for (const SRegistryDelta& delta : loaded.JournalDeltas)
	{
		EXPECT_TRUE(delta.IsEmpty() && delta.ValidatedIn == nullptr);
	}
}

TEST_F(JournalTest, AJournalKeepsOnlyItsSnapshotsMounts)
{
	// The project's snapshot and journal: /Engine's part of a commit is not written there.
	const MountId projectMounts[] = { ProjectMountId, FirstPluginMountId };
	ASSERT_TRUE(WriteSnapshot(Store.Live(), projectMounts, Snapshot, ProjectId, 0u));
	CRegistryJournal journal;
	ASSERT_TRUE(journal.Open(Journal, ProjectId, Store.GetRevision(), { "Project", "Plugin.Trees" }));
	SRegistryDelta both = MakeEdit(1u);
	AddTexture(both, "/Engine/Textures/Black.png");
	CommitJournaled(Store, journal, std::move(both));
	SRegistryDelta engineOnly;
	AddTexture(engineOnly, "/Engine/Textures/Grey.png");
	CommitJournaled(Store, journal, std::move(engineOnly));
	EXPECT_EQ(journal.GetStats().Commits, 1u);
	journal.Close();

	const SJournalContents contents = ReadJournal(Journal);
	ASSERT_EQ(contents.Deltas.size(), 1u);
	for (const SRecordUpsert& record : contents.Deltas[0].RecordUpserts)
	{
		EXPECT_FALSE(record.FileMountPath.StartsWith("/Engine/")) << record.FileMountPath.CStr();
	}

	CRegistryStore loaded;
	ASSERT_TRUE(Load(loaded).AnyLoaded());
	EXPECT_TRUE(FindRecord(loaded.Live(), "/Project/T/New1.png").IsValid());
	EXPECT_FALSE(loaded.Live().FindMount("Engine").has_value());
}

TEST_F(JournalTest, ATornTailIsDroppedAndCutOffBeforeTheNextAppend)
{
	CRegistryJournal journal;
	ASSERT_TRUE(journal.Open(Journal, ProjectId, Store.GetRevision(), {}));
	CommitJournaled(Store, journal, MakeEdit(1u));
	CommitJournaled(Store, journal, MakeEdit(2u));
	const FString afterTwo = Dump(Store.Live());
	CommitJournaled(Store, journal, MakeEdit(3u));
	journal.Close();

	// The process died in the middle of the third append.
	std::vector<uint8> bytes = ReadBytes(Journal);
	bytes.resize(bytes.size() - 5u);
	WriteBytes(Journal, bytes);
	{
		CRegistryStore loaded;
		const SSnapshotFileReport report = Load(loaded).Files[0];
		EXPECT_TRUE(report.bJournalUsed);
		EXPECT_TRUE(report.bJournalTornTail);
		EXPECT_EQ(report.JournalCommits, 2u);
		EXPECT_EQ(Dump(loaded.Live()), afterTwo);
	}

	// Garbage after the whole commits is a torn tail too.
	const SJournalContents whole = ReadJournal(Journal);
	std::vector<uint8> garbage = ReadBytes(Journal);
	garbage.resize(static_cast<size_t>(whole.ValidBytes));
	garbage.insert(garbage.end(), { 0xFEu, 0x42u, 0x53u, 0xA7u, 0x01u });
	WriteBytes(Journal, garbage);
	const SJournalContents torn = ReadJournal(Journal);
	EXPECT_TRUE(torn.bTornTail);
	EXPECT_EQ(torn.Deltas.size(), 2u);
	EXPECT_EQ(torn.ValidBytes, whole.ValidBytes);

	// The next process continues the journal: the tail is cut off first, so its own commit is read back.
	CRegistryStore next;
	const SSnapshotLoadResult result = Load(next);
	CRegistryJournal continued;
	ASSERT_TRUE(continued.Open(Journal, ProjectId, result.Files[0].JournalBase, {}));
	EXPECT_FALSE(ReadJournal(Journal).bTornTail);
	CommitJournaled(next, continued, MakeEdit(4u));
	continued.Close();
	CRegistryStore loaded;
	const SSnapshotFileReport report = Load(loaded).Files[0];
	EXPECT_FALSE(report.bJournalTornTail);
	EXPECT_EQ(report.JournalCommits, 3u);
	ExpectSameContent(next.Live(), loaded.Live());
}

TEST_F(JournalTest, AJournalOfAnotherSnapshotIsIgnored)
{
	CRegistryJournal journal;
	ASSERT_TRUE(journal.Open(Journal, ProjectId, Store.GetRevision(), {}));
	CommitJournaled(Store, journal, MakeEdit(1u));
	journal.Close();
	// A full write that was never followed by Restart (the process died in between).
	ASSERT_TRUE(WriteSnapshot(Store.Live(), {}, Snapshot, ProjectId, 0u));
	CRegistryStore loaded;
	const SSnapshotFileReport report = Load(loaded).Files[0];
	EXPECT_TRUE(report.bJournalFound);
	EXPECT_FALSE(report.bJournalUsed);
	EXPECT_FALSE(report.JournalMessage.IsEmpty());
	ExpectSameContent(Store.Live(), loaded.Live());

	// Another project's journal, or a mismatched base, starts anew when opened.
	CRegistryJournal other;
	ASSERT_TRUE(other.Open(Journal, SGuid::NewRandom(), Store.GetRevision(), {}));
	other.Close();
	EXPECT_TRUE(ReadJournal(Journal).Deltas.empty());
	CRegistryJournal fresh;
	ASSERT_TRUE(fresh.Open(Journal, ProjectId, std::nullopt, {}));
	EXPECT_EQ(fresh.GetJournalBase(), 0u);
}

TEST_F(JournalTest, RestartKeepsExactlyTheCommitsTheSnapshotDoesNotHold)
{
	// An earlier process appended two commits after the snapshot; this one loads them, commits more, and writes.
	{
		CRegistryJournal earlier;
		ASSERT_TRUE(earlier.Open(Journal, ProjectId, Store.GetRevision(), {}));
		CommitJournaled(Store, earlier, MakeEdit(1u));
		CommitJournaled(Store, earlier, MakeEdit(2u));
	}
	CRegistryStore store;
	const SSnapshotLoadResult result = Load(store);
	ASSERT_EQ(result.Files[0].JournalCommits, 2u);
	CRegistryJournal journal;
	ASSERT_TRUE(journal.Open(Journal, ProjectId, result.Files[0].JournalBase, {}));
	CommitJournaled(store, journal, MakeEdit(3u));

	// The worker writes a view while the owner commits once more.
	const std::shared_ptr<const CRegistryView> view = store.Acquire();
	CommitJournaled(store, journal, MakeEdit(4u));
	ASSERT_TRUE(WriteSnapshot(*view, {}, Snapshot, ProjectId, 0u));
	FString error;
	ASSERT_TRUE(journal.Restart(view->GetRevision(), &error)) << error.CStr();
	EXPECT_EQ(journal.GetJournalBase(), view->GetRevision());
	const SJournalContents contents = ReadJournal(Journal);
	ASSERT_EQ(contents.Deltas.size(), 1u);   // only the commit after the view
	EXPECT_EQ(contents.Revisions[0], view->GetRevision() + 1u);
	CommitJournaled(store, journal, MakeEdit(5u));
	journal.Close();

	CRegistryStore loaded;
	const SSnapshotFileReport report = Load(loaded).Files[0];
	EXPECT_TRUE(report.bJournalUsed) << report.JournalMessage.CStr();
	EXPECT_EQ(report.JournalCommits, 2u);
	ExpectSameContent(store.Live(), loaded.Live());
}

TEST_F(JournalTest, ACommitWhoseDeltaDoesNotDecodeIsCutOffBeforeTheNextAppend)
{
	{
		CRegistryJournal journal;
		ASSERT_TRUE(journal.Open(Journal, ProjectId, Store.GetRevision(), {}));
		CommitJournaled(Store, journal, MakeEdit(1u));
	}
	// A commit whose frame passes its check but whose delta does not decode: the load stops before it.
	std::vector<uint8> bytes = ReadBytes(Journal);
	std::vector<uint8> payload;
	binary::AppendLittleEndian(payload, Store.GetRevision() + 1u, 8u);
	binary::AppendVarint(payload, 0u);
	binary::AppendVarint(payload, 1u);
	payload.insert(payload.end(), { uint8(0x05u), uint8(0xFFu), uint8(0xFFu), uint8(0xFFu) });
	record_frames::AppendFrame(bytes, 1u, payload);
	WriteBytes(Journal, bytes);
	const SJournalContents contents = ReadJournal(Journal);
	EXPECT_EQ(contents.Deltas.size(), 1u);
	EXPECT_TRUE(contents.bTornTail);
	EXPECT_FALSE(contents.Message.IsEmpty());

	// The next process continues the journal: that commit is cut off first, so its own commit is read back.
	CRegistryStore next;
	const SSnapshotLoadResult result = Load(next);
	ASSERT_EQ(result.Files[0].JournalCommits, 1u);
	CRegistryJournal continued;
	ASSERT_TRUE(continued.Open(Journal, ProjectId, result.Files[0].JournalBase, {}));
	CommitJournaled(next, continued, MakeEdit(2u));
	continued.Close();
	CRegistryStore loaded;
	const SSnapshotFileReport report = Load(loaded).Files[0];
	EXPECT_FALSE(report.bJournalTornTail) << report.JournalMessage.CStr();
	EXPECT_EQ(report.JournalCommits, 2u);
	ExpectSameContent(next.Live(), loaded.Live());
}

TEST_F(JournalTest, AFailedAppendBreaksTheJournalUntilAFullWriteAndLosesNoCommit)
{
	CRegistryJournal journal;
	ASSERT_TRUE(journal.Open(Journal, ProjectId, Store.GetRevision(), {}));
	CommitJournaled(Store, journal, MakeEdit(1u));
	const FString afterOne = Dump(Store.Live());

	// The disk fills in the middle of the second append: part of its frame reaches the file. The commit goes ahead.
	SRegistryJournalTestAccess::FailNextAppendAfter(journal, 20u);
	FString error;
	SRegistryDelta second = MakeEdit(2u);
	EXPECT_FALSE(journal.Append(second, Store.GetRevision() + 1u, &error));
	EXPECT_FALSE(error.IsEmpty());
	Store.Commit(std::move(second));
	EXPECT_TRUE(journal.IsBroken());
	EXPECT_FALSE(journal.IsOpen());
	EXPECT_EQ(journal.GetStats().FailedAppends, 1u);

	// Nothing is written after the torn bytes: a later append fails too and the file is unchanged.
	const uintmax_t tornSize = std::filesystem::file_size(Journal);
	SRegistryDelta third = MakeEdit(3u);
	FString refused;
	EXPECT_FALSE(journal.Append(third, Store.GetRevision() + 1u, &refused));
	EXPECT_FALSE(refused.IsEmpty());
	Store.Commit(std::move(third));
	EXPECT_EQ(std::filesystem::file_size(Journal), tornSize);
	{
		// A crash now: the load replays the commit before the tear (the scan finds the rest).
		CRegistryStore loaded;
		const SSnapshotFileReport report = Load(loaded).Files[0];
		EXPECT_TRUE(report.bJournalUsed);
		EXPECT_TRUE(report.bJournalTornTail);
		EXPECT_EQ(report.JournalCommits, 1u);
		EXPECT_EQ(Dump(loaded.Live()), afterOne);
	}

	// The full write F3 schedules: a view on the worker while the owner commits once more (still refused).
	const std::shared_ptr<const CRegistryView> view = Store.Acquire();
	SRegistryDelta fourth = MakeEdit(4u);
	EXPECT_FALSE(journal.Append(fourth, Store.GetRevision() + 1u));
	Store.Commit(std::move(fourth));
	ASSERT_TRUE(WriteSnapshot(*view, {}, Snapshot, ProjectId, 0u));
	ASSERT_TRUE(journal.Restart(view->GetRevision(), &error)) << error.CStr();
	EXPECT_FALSE(journal.IsBroken());
	EXPECT_TRUE(journal.IsOpen());
	// The commit after the view never reached the file; Restart wrote it from memory.
	const SJournalContents contents = ReadJournal(Journal);
	ASSERT_EQ(contents.Deltas.size(), 1u);
	EXPECT_EQ(contents.Revisions[0], view->GetRevision() + 1u);
	EXPECT_FALSE(contents.bTornTail);
	CommitJournaled(Store, journal, MakeEdit(5u));
	journal.Close();

	CRegistryStore loaded;
	const SSnapshotFileReport report = Load(loaded).Files[0];
	EXPECT_TRUE(report.bJournalUsed) << report.JournalMessage.CStr();
	EXPECT_FALSE(report.bJournalTornTail);
	EXPECT_EQ(report.JournalCommits, 2u);
	ExpectSameContent(Store.Live(), loaded.Live());
}

TEST_F(JournalTest, ARestartPreparedOnTheWorkerKeepsTheCommitsTheSnapshotDoesNotHold)
{
	// Protocol step 3 as F3 runs it: BeginRestart where the view is taken, the snapshot written and the new
	// journal prepared (written, renamed over the old one, opened) on the worker, FinishRestart in the job's
	// completion. The owner commits throughout: before the rename (into the old file, which the new one already
	// holds or not), after it (into the old file, unlinked: FinishRestart writes them again).
	CRegistryJournal journal;
	ASSERT_TRUE(journal.Open(Journal, ProjectId, Store.GetRevision(), {}));
	CommitJournaled(Store, journal, MakeEdit(1u));
	const std::shared_ptr<const CRegistryView> view = Store.Acquire();
	CJournalRestart restart = journal.BeginRestart(view->GetRevision());
	EXPECT_EQ(restart.GetJournalBase(), view->GetRevision());
	CommitJournaled(Store, journal, MakeEdit(2u));
	ASSERT_TRUE(WriteSnapshot(*view, {}, Snapshot, ProjectId, 0u));
	FString error;
	ASSERT_TRUE(restart.Prepare(&error)) << error.CStr();
	EXPECT_TRUE(restart.IsPrepared());
	EXPECT_FALSE(std::filesystem::exists(GetJournalPath(Snapshot).concat(".next")));
	// The renamed journal holds the header only (the view was the current revision at BeginRestart).
	EXPECT_TRUE(ReadJournal(Journal).Deltas.empty());
	CommitJournaled(Store, journal, MakeEdit(3u));
	ASSERT_TRUE(journal.FinishRestart(std::move(restart), &error)) << error.CStr();
	// The replaced journal's handle comes back still open, for the caller to close off the owner's frame.
	EXPECT_TRUE(restart.HoldsFile());
	restart = CJournalRestart();
	EXPECT_EQ(journal.GetJournalBase(), view->GetRevision());
	EXPECT_FALSE(journal.IsBroken());
	EXPECT_EQ(journal.GetStats().Restarts, 1u);
	EXPECT_GT(journal.GetStats().LastRestartWorkerMs, 0.0);
	const SJournalContents contents = ReadJournal(Journal);
	ASSERT_EQ(contents.Deltas.size(), 2u);   // the two commits after the view
	EXPECT_EQ(contents.Revisions[0], view->GetRevision() + 1u);
	EXPECT_EQ(contents.Revisions[1], view->GetRevision() + 2u);
	CommitJournaled(Store, journal, MakeEdit(4u));
	journal.Close();

	CRegistryStore loaded;
	const SSnapshotFileReport report = Load(loaded).Files[0];
	EXPECT_TRUE(report.bJournalUsed) << report.JournalMessage.CStr();
	EXPECT_EQ(report.JournalCommits, 3u);
	ExpectSameContent(Store.Live(), loaded.Live());

	// A view older than the current revision: BeginRestart takes the commits after it along to the worker.
	CRegistryJournal again;
	ASSERT_TRUE(again.Open(Journal, ProjectId, report.JournalBase, {}));
	const std::shared_ptr<const CRegistryView> older = loaded.Acquire();
	CommitJournaled(loaded, again, MakeEdit(5u));
	CJournalRestart late = again.BeginRestart(older->GetRevision());
	ASSERT_TRUE(WriteSnapshot(*older, {}, Snapshot, ProjectId, 0u));
	ASSERT_TRUE(late.Prepare(&error)) << error.CStr();
	EXPECT_EQ(ReadJournal(Journal).Deltas.size(), 1u);
	ASSERT_TRUE(again.FinishRestart(std::move(late), &error)) << error.CStr();
	again.Close();
	CRegistryStore reloaded;
	EXPECT_EQ(Load(reloaded).Files[0].JournalCommits, 1u);
	ExpectSameContent(loaded.Live(), reloaded.Live());
}

TEST_F(JournalTest, ARestartTheWorkerCouldNotPrepareIsDoneOnTheOwnerThreadAndAStaleOneChangesNothing)
{
	CRegistryJournal journal;
	ASSERT_TRUE(journal.Open(Journal, ProjectId, Store.GetRevision(), {}));
	CommitJournaled(Store, journal, MakeEdit(1u));

	// The side file cannot be written (a directory holds its name): Prepare fails, the old journal stays, and
	// FinishRestart restarts on the owner thread.
	std::filesystem::path side = Journal;
	side += ".next";
	ASSERT_TRUE(std::filesystem::create_directory(side));
	const std::shared_ptr<const CRegistryView> view = Store.Acquire();
	CJournalRestart restart = journal.BeginRestart(view->GetRevision());
	ASSERT_TRUE(WriteSnapshot(*view, {}, Snapshot, ProjectId, 0u));
	FString error;
	EXPECT_FALSE(restart.Prepare(&error));
	EXPECT_FALSE(error.IsEmpty());
	EXPECT_FALSE(restart.IsPrepared());
	EXPECT_EQ(ReadJournal(Journal).Deltas.size(), 1u);
	CommitJournaled(Store, journal, MakeEdit(2u));
	ASSERT_TRUE(journal.FinishRestart(std::move(restart), &error)) << error.CStr();
	EXPECT_EQ(journal.GetJournalBase(), view->GetRevision());
	EXPECT_EQ(ReadJournal(Journal).Deltas.size(), 1u);   // the commit after the view
	std::filesystem::remove(side);

	// A restart begun before the journal was reopened is stale: FinishRestart changes nothing.
	const std::shared_ptr<const CRegistryView> next = Store.Acquire();
	CJournalRestart stale = journal.BeginRestart(next->GetRevision());
	journal.Close();
	ASSERT_TRUE(journal.Open(Journal, ProjectId, view->GetRevision(), {}));
	CommitJournaled(Store, journal, MakeEdit(3u));
	EXPECT_FALSE(journal.FinishRestart(std::move(stale), &error));
	EXPECT_FALSE(error.IsEmpty());
	EXPECT_EQ(journal.GetJournalBase(), view->GetRevision());
	EXPECT_EQ(ReadJournal(Journal).Deltas.size(), 2u);
	journal.Close();
	CRegistryStore loaded;
	EXPECT_EQ(Load(loaded).Files[0].JournalCommits, 2u);
	ExpectSameContent(Store.Live(), loaded.Live());
}

TEST_F(JournalTest, APreparedRestartMendsABrokenJournalAndLosesNoCommit)
{
	CRegistryJournal journal;
	ASSERT_TRUE(journal.Open(Journal, ProjectId, Store.GetRevision(), {}));
	CommitJournaled(Store, journal, MakeEdit(1u));
	SRegistryJournalTestAccess::FailNextAppendAfter(journal, 20u);
	SRegistryDelta second = MakeEdit(2u);
	EXPECT_FALSE(journal.Append(second, Store.GetRevision() + 1u));
	Store.Commit(std::move(second));
	ASSERT_TRUE(journal.IsBroken());

	const std::shared_ptr<const CRegistryView> view = Store.Acquire();
	CJournalRestart restart = journal.BeginRestart(view->GetRevision());
	SRegistryDelta third = MakeEdit(3u);
	EXPECT_FALSE(journal.Append(third, Store.GetRevision() + 1u));   // still broken: kept in memory
	Store.Commit(std::move(third));
	ASSERT_TRUE(WriteSnapshot(*view, {}, Snapshot, ProjectId, 0u));
	FString error;
	ASSERT_TRUE(restart.Prepare(&error)) << error.CStr();
	ASSERT_TRUE(journal.FinishRestart(std::move(restart), &error)) << error.CStr();
	EXPECT_FALSE(journal.IsBroken());
	EXPECT_TRUE(journal.IsOpen());
	const SJournalContents contents = ReadJournal(Journal);
	ASSERT_EQ(contents.Deltas.size(), 1u);
	EXPECT_FALSE(contents.bTornTail);
	CommitJournaled(Store, journal, MakeEdit(4u));
	journal.Close();
	CRegistryStore loaded;
	const SSnapshotFileReport report = Load(loaded).Files[0];
	EXPECT_EQ(report.JournalCommits, 2u);
	ExpectSameContent(Store.Live(), loaded.Live());
}

TEST_F(JournalTest, ASnapshotThatLostItsRuleOutputsReplaysNoRuleHashes)
{
	// The journal holds rule-file hashes written after the snapshot, and an edit.
	CRegistryJournal journal;
	ASSERT_TRUE(journal.Open(Journal, ProjectId, Store.GetRevision(), {}));
	SRegistryDelta rules;
	rules.RuleFileUpserts.push_back(SRuleFileUpsert { "Project", "/Project/T", 99u });
	rules.RuleFileUpserts.push_back(SRuleFileUpsert { "Project", "", 98u });
	CommitJournaled(Store, journal, std::move(rules));
	CommitJournaled(Store, journal, MakeEdit(1u));
	journal.Close();

	// LABELS is lost: the rule labels of records the journal never touched are gone, so no folder may look current.
	DamageSection(Snapshot, ESnapshotSection::Labels);
	CRegistryStore loaded;
	const SSnapshotFileReport report = Load(loaded).Files[0];
	EXPECT_TRUE(report.bRuleFilesDropped);
	EXPECT_TRUE(report.bJournalUsed) << report.JournalMessage.CStr();
	EXPECT_EQ(report.JournalCommits, 2u);
	EXPECT_FALSE(loaded.Live().FindRuleFile("Project", "/Project/T").has_value());
	EXPECT_FALSE(loaded.Live().FindRuleFile("Project", "").has_value());
	EXPECT_TRUE(FindRecord(loaded.Live(), "/Project/T/New1.png").IsValid());   // the rest of the journal is replayed

	// An intact snapshot keeps the journal's hashes.
	ASSERT_TRUE(WriteSnapshot(Store.Live(), {}, Snapshot, ProjectId, 0u));
	CRegistryJournal fresh;
	ASSERT_TRUE(fresh.Open(Journal, ProjectId, Store.GetRevision(), {}));
	SRegistryDelta again;
	again.RuleFileUpserts.push_back(SRuleFileUpsert { "Project", "/Project/T", 97u });
	CommitJournaled(Store, fresh, std::move(again));
	fresh.Close();
	CRegistryStore intact;
	ASSERT_TRUE(Load(intact).AnyLoaded());
	const std::optional<uint32> row = intact.Live().FindRuleFile("Project", "/Project/T");
	ASSERT_TRUE(row.has_value());
	SRuleFileData ruleFile;
	ASSERT_TRUE(intact.Live().GetRuleFile(*row, ruleFile));
	EXPECT_EQ(ruleFile.RulesHash, 97u);
}

TEST_F(JournalTest, ASnapshotOfAnotherRulesBasisLoadsWithoutItsRuleHashes)
{
	// The header's RulesBasis: what the records were evaluated against besides the file's own RULEFILES rows (the
	// rules semantics, the engine fallback file). A file that stored another basis than this process has - or none
	// (0, a file written before the field) - loads as if RULEFILES were lost, journaled rule hashes included.
	constexpr uint64 Basis = 0x5eed5eed5eed5eedull;
	ASSERT_TRUE(WriteSnapshot(Store.Live(), {}, Snapshot, ProjectId, Basis));
	CRegistryJournal journal;
	ASSERT_TRUE(journal.Open(Journal, ProjectId, Store.GetRevision(), {}));
	SRegistryDelta rules;
	rules.RuleFileUpserts.push_back(SRuleFileUpsert { "Project", "/Project/T", 99u });
	CommitJournaled(Store, journal, std::move(rules));
	journal.Close();

	const auto load = [&] (uint64 LiveBasis, CRegistryStore& Into)
	{
		const SSnapshotSource sources[] = { SSnapshotSource { Snapshot, ProjectId, false, LiveBasis } };
		return LoadSnapshots(Into, sources).Files[0];
	};
	for (const uint64 live : { Basis, uint64 { 0u } })
	{
		CRegistryStore same;
		const SSnapshotFileReport report = load(live, same);
		EXPECT_EQ(report.RulesBasis, Basis);
		EXPECT_FALSE(report.bRuleFilesDropped) << "live basis " << live;
		EXPECT_FALSE(report.bRulesBasisChanged);
		EXPECT_TRUE(same.Live().FindRuleFile("Project", "").has_value());
		EXPECT_TRUE(same.Live().FindRuleFile("Project", "/Project/T").has_value());
	}

	CRegistryStore other;
	const SSnapshotFileReport report = load(Basis + 1u, other);
	EXPECT_EQ(report.State, ESnapshotFileState::Loaded);
	EXPECT_TRUE(report.bRuleFilesDropped);
	EXPECT_TRUE(report.bRulesBasisChanged);
	EXPECT_NE(
		std::find(report.DroppedSections.begin(), report.DroppedSections.end(), ESnapshotSection::RuleFiles),
		report.DroppedSections.end());
	EXPECT_TRUE(report.bJournalUsed);
	uint32 ruleFiles = 0u;
	other.Live().ForEachRuleFile([&] (uint32) { ++ruleFiles; });
	EXPECT_EQ(ruleFiles, 0u);
	EXPECT_EQ(other.Live().GetRecordCount(), Store.Live().GetRecordCount());   // the records stay; only the hashes go

	// A file written with no basis (0, unknown) never matches a live one.
	ASSERT_TRUE(WriteSnapshot(Store.Live(), {}, Snapshot, ProjectId, 0u));
	std::filesystem::remove(Journal);
	CRegistryStore unknown;
	EXPECT_TRUE(load(Basis, unknown).bRulesBasisChanged);
	EXPECT_FALSE(unknown.Live().FindRuleFile("Project", "").has_value());
}

TEST_F(JournalTest, ADeltaLargerThanAFrameIsSplitAndJoined)
{
	CRegistryJournal journal;
	ASSERT_TRUE(journal.Open(Journal, ProjectId, Store.GetRevision(), {}));
	SRegistryDelta big;
	FString message;
	message.Reserve(17u * 1024u * 1024u + 10u);
	for (uint32 i = 0u; i < 17u * 1024u; ++i)
	{
		message += FStringView(
			"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
			"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
			"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
			"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
			"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
			"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
			"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
			"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
			"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
			"0123456789abcdef");
	}
	ASSERT_GT(message.Len(), 16u * 1024u * 1024u);
	big.Problems.push_back(SProblemsSet {
		"/Project/T/Rock.png", EProblemSource::Analyze, { MakeWarning("/Project/T/Rock.png", message) }
	});
	CommitJournaled(Store, journal, std::move(big));
	CommitJournaled(Store, journal, MakeEdit(1u));
	journal.Close();

	const SJournalContents contents = ReadJournal(Journal);
	ASSERT_EQ(contents.Deltas.size(), 2u);
	ASSERT_EQ(contents.Deltas[0].Problems.size(), 1u);
	EXPECT_EQ(contents.Deltas[0].Problems[0].Diagnostics[0].Message, message);

	// A tear inside the second part of the big commit drops it and everything after it.
	std::vector<uint8> bytes = ReadBytes(Journal);
	bytes.resize(JournalHeaderBytes + 16u * 1024u * 1024u + 100u);
	WriteBytes(Journal, bytes);
	const SJournalContents torn = ReadJournal(Journal);
	EXPECT_TRUE(torn.bTornTail);
	EXPECT_TRUE(torn.Deltas.empty());
	EXPECT_EQ(torn.ValidBytes, JournalHeaderBytes);
}
