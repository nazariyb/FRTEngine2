// The problems of the declared references that do not lead where they say (RegistryStore.h's CompleteInitialScan and
// CheckReference): REF001 for one that leads to nothing, REF005 for one to a sub-asset that its file does not have or to an image
// of a model that lives in a file of its own, REF006 for a path that uses a former key of a row. Invariants:
// - none of them before the initial scan is over; its end finds them all at once, with one revision when there are any, in a
//   store that committed them and in one that adopted a snapshot, which holds none of them;
// - from then on the commit that makes one brings it and the commit that repairs it takes it back;
// - nothing is said of what an importer reads itself (Build | Path, a companion), of what only looks like a reference, of a
//   target that comes in the same commit, and of a sub-asset while its file's labels are not known;
// - REF001 names where the target last was and the likeliest asset it may have become, and says it again when that changes.
// RegistryRandomEditsTest compares the same codes with a full recompute over random orders of edits.
#include <gtest/gtest.h>

#include <initializer_list>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../Rules/RulesTestUtils.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "TestCommon.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Registry/ReferenceCandidates.h"
#include "Assets/Registry/RegistryTables.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;


namespace
{
constexpr FStringView kDocumentPath = "/Project/Сцена/Shop.frt";
constexpr FStringView kRockPath = "/Project/Art/Rock.png";
constexpr FStringView kShipPath = "/Project/Art/Ship.gltf";
constexpr FStringView kHullImagePath = "/Project/Art/hull.png";
constexpr FStringView kAmmoPath = "/Project/Data/Ammo.csv";

SGuid GuidOf (FStringView Path)
{
	return MakeProvisionalGuid(Path);
}

SEdgeDecl ById (const SAssetId& Target, FStringView Hint, FStringView Field)
{
	SEdgeDecl edge;
	edge.Target = Target;
	edge.TargetPath = FString(Hint);
	edge.Flags = EDepFlags::Declared;
	edge.FieldPath = FString(Field);
	return edge;
}

SEdgeDecl ByPath (FStringView Target, FStringView Field, EDepFlags Flags = EDepFlags::Declared)
{
	return MakePathEdge(Target, Flags, Field);
}

// A document with these references.
void AddDocument (SRegistryDelta& Delta, std::vector<SEdgeDecl> Edges, FStringView Path = kDocumentPath)
{
	Delta.FileUpserts.push_back(MakeFile(Path));
	SRecordUpsert record = MakeRecord(Path, reflect::core_types::Get().Material, "Document");
	record.Edges = std::move(Edges);
	Delta.RecordUpserts.push_back(std::move(record));
}

SSubEntryDecl MakePart (FStringView Label, reflect::TypeId Type, uint64 SubId = 0u)
{
	SSubEntryDecl part;
	part.Label = FString(Label);
	part.SubId = SubId;
	part.Type = Type;
	return part;
}

// The model with these materials, and an image "hull": in the file at Image, or embedded when that is empty. As its importer
// declares it: the entry's edge to its file and a mesh's own to the entry.
SRecordUpsert MakeShip (std::initializer_list<FStringView> Materials, FStringView Image = {})
{
	const reflect::SCoreTypeIds& types = reflect::core_types::Get();
	SRecordUpsert ship = MakeRecord(kShipPath, types.Model, "Model.Gltf");
	for (const FStringView material : Materials)
	{
		ship.SubEntries.push_back(MakePart(material, types.Material));
	}
	ship.SubEntries.push_back(MakePart("image:hull", types.Texture));
	ship.Edges.push_back(ById(SAssetId { ship.Guid, MakeSubId("image:hull") }, {}, "materials.0"));
	if (!Image.IsEmpty())
	{
		SEdgeDecl file = ByPath(Image, "images.0.uri", EDepFlags::Build | EDepFlags::Path | EDepFlags::Declared);
		file.FromSub = MakeSubId("image:hull");
		ship.Edges.push_back(std::move(file));
	}
	return ship;
}

void AddShip (SRegistryDelta& Delta, SRecordUpsert&& Ship)
{
	Delta.FileUpserts.push_back(MakeFile(kShipPath));
	Delta.RecordUpserts.push_back(std::move(Ship));
}

// "<code> <severity letter> <field>: <message>" of each of a record's problems with one of the three codes, in its edges' order.
std::vector<FString> ProblemsOf (const CRegistryView& View, FStringView Path = kDocumentPath)
{
	std::vector<FString> lines;
	View.ForEachDiagnostic(FindRecord(View, Path), [&] (const SDiagnostic& Problem)
	{
		if (Problem.Code == kRef001 || Problem.Code == kRef005 || Problem.Code == Ref006)
		{
			lines.push_back(FString::Format(
				"{} {} {}: {}", FormatDiagnosticCode(Problem.Code),
				Problem.Severity == ESeverity::Error ? "E" : Problem.Severity == ESeverity::Warning ? "W" : "I",
				Problem.FieldPath, Problem.Message));
		}
	});
	return lines;
}

using Lines_T = std::vector<FString>;

// A store with /Engine and /Project whose initial scan is over.
void Open (CRegistryStore& Store)
{
	Store.Commit(MakeMountsDelta());
	Store.CompleteInitialScan();
}

// What a store that adopts the view's image says once its own initial scan is over, taken in bulk and replayed. Before, it holds
// none of the three problems back from the image: there are none in it.
void ExpectSameAfterAdoption (const CRegistryStore& Store)
{
	const Lines_T expected = ProblemsOf(Store.Live());
	for (const bool bReplay : { false, true })
	{
		SCOPED_TRACE(bReplay ? "replayed" : "in bulk");
		CRegistryStore adopted;
		if (bReplay)
		{
			adopted.Commit(MakeMountsDelta());
		}
		adopted.AdoptImage(Store.Live().ExportImage({}), 9u);
		ASSERT_EQ(adopted.GetLastCommitStats().bReplayedImage, bReplay);
		EXPECT_EQ(ProblemsOf(adopted.Live()), Lines_T {});
		adopted.CompleteInitialScan();
		EXPECT_EQ(ProblemsOf(adopted.Live()), expected);
	}
	// An image adopted after the scan (nothing does it today) has them with the adoption.
	CRegistryStore late;
	Open(late);
	late.AdoptImage(Store.Live().ExportImage({}), 9u);
	EXPECT_EQ(ProblemsOf(late.Live()), expected);
}
}


// ---------------- REF001 ----------------

TEST(MissingReferenceTest, AReferenceToNothingIsHeldBackUntilTheInitialScanIsOver)
{
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	AddDocument(
		delta,
		{
			ById(SAssetId { GuidOf(kRockPath), 0u }, "/Project/Art/Rock.png", "albedo"),
			ByPath("/Project/Art/Moss.png", "normal"), ById(SAssetId { GuidOf("/Project/Gone.png"), 7u }, {}, "icon")
		});
	store.Commit(std::move(delta));
	EXPECT_FALSE(store.IsInitialScanComplete());
	EXPECT_EQ(ProblemsOf(store.Live()), Lines_T {}) << "the next second may bring the files";
	const uint64 before = store.GetRevision();

	store.CompleteInitialScan();
	const FString rock = GuidOf(kRockPath).ToString();
	const FString gone = GuidOf("/Project/Gone.png").ToString();
	const Lines_T expected {
		FString::Format(
			"REF001 W albedo: reference '{{{}}}' resolves to nothing; the reference says it was at '/Project/Art/Rock.png'",
			rock).CStr(),
		"REF001 W normal: reference '/Project/Art/Moss.png' resolves to nothing",
		FString::Format("REF001 W icon: reference '{{{}}}#0000000000000007' resolves to nothing", gone).CStr()
	};
	EXPECT_EQ(ProblemsOf(store.Live()), expected);
	EXPECT_EQ(store.GetRevision(), before + 1u) << "one revision for all of them";
	uint32 changed = 0u;
	EXPECT_TRUE(store.ForEachChangeSince(before, [&] (const SRecordChange&) { ++changed; }));
	EXPECT_EQ(changed, 1u) << "the record is listed: a panel draws it anew";

	store.CompleteInitialScan();
	EXPECT_EQ(store.GetRevision(), before + 1u) << "once in the life of a store";
	ExpectSameAfterAdoption(store);
}

TEST(MissingReferenceTest, AScanThatEndsWithNothingMissingMakesNoRevision)
{
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	AddTexture(delta, kRockPath);
	AddDocument(delta, { ByPath(kRockPath, "albedo") });
	store.Commit(std::move(delta));
	const uint64 before = store.GetRevision();
	store.CompleteInitialScan();
	EXPECT_EQ(store.GetRevision(), before);
	EXPECT_TRUE(store.IsInitialScanComplete());
}

TEST(MissingReferenceTest, ATargetThatGoesIsMissingUntilItIsBack)
{
	CRegistryStore store;
	Open(store);
	SRegistryDelta both;
	AddDocument(both, { ById(SAssetId { GuidOf(kRockPath), 0u }, {}, "albedo"), ByPath(kRockPath, "normal") });
	AddTexture(both, kRockPath);   // after what refers to it, in the same commit
	store.Commit(std::move(both));
	EXPECT_EQ(ProblemsOf(store.Live()), Lines_T {});

	SRegistryDelta gone;
	gone.FileRemoves = { FString(kRockPath) };
	store.Commit(std::move(gone));
	const auto missing = [] (FStringView Last)
	{
		return Lines_T {
			FString::Format(
				"REF001 W albedo: reference '{{{}}}' resolves to nothing{}", GuidOf(kRockPath).ToString(), Last).CStr(),
			"REF001 W normal: reference '/Project/Art/Rock.png' resolves to nothing"
		};
	};
	EXPECT_EQ(ProblemsOf(store.Live()), missing(""));

	SRegistryDelta tombstone;
	tombstone.Tombstones.push_back(STombstone { GuidOf(kRockPath), FString(kRockPath), {}, {}, 1 });
	store.Commit(std::move(tombstone));
	EXPECT_EQ(ProblemsOf(store.Live()), missing("; it was last at '/Project/Art/Rock.png'"))
		<< "the tombstone knows where it was, in a commit of its own too";
	ExpectSameAfterAdoption(store);

	SRegistryDelta forgotten;
	forgotten.TombstoneRemoves = { GuidOf(kRockPath) };
	store.Commit(std::move(forgotten));
	EXPECT_EQ(ProblemsOf(store.Live()), missing(""));

	SRegistryDelta back;
	AddTexture(back, kRockPath);
	store.Commit(std::move(back));
	EXPECT_EQ(ProblemsOf(store.Live()), Lines_T {});
}

// A move rewrites no reference, so the path in one may be from before it. The tombstone knows the last place.
TEST(MissingReferenceTest, TheLastPlaceIsTheTombstonesNotTheOneInTheReference)
{
	CRegistryStore store;
	Open(store);
	const FString guid = GuidOf("rust").ToString();
	SRegistryDelta delta;
	AddDocument(
		delta,
		{
			ById(SAssetId { GuidOf("rust"), 0u }, "/Project/Art/Old.png", "stale"),
			ById(SAssetId { GuidOf(kRockPath), 0u }, "/project/art/ROCK.png", "same")
		});
	delta.Tombstones.push_back(STombstone { GuidOf("rust"), FString("/Project/Art/Rust.png"), {}, {}, 1 });
	delta.Tombstones.push_back(STombstone { GuidOf(kRockPath), FString(kRockPath), {}, {}, 1 });
	store.Commit(std::move(delta));
	EXPECT_EQ(
		ProblemsOf(store.Live()),
		(Lines_T {
			FString::Format(
				"REF001 W stale: reference '{{{}}}' resolves to nothing; it was last at '/Project/Art/Rust.png' (the reference says "
				"'/Project/Art/Old.png')",
				guid),
			FString::Format(
				"REF001 W same: reference '{{{}}}' resolves to nothing; it was last at '/Project/Art/Rock.png'",
				GuidOf(kRockPath).ToString())
		}));
	ExpectSameAfterAdoption(store);
}

TEST(MissingReferenceTest, OnlyADeclaredReferenceThatNoImporterFollowsIsAskedFor)
{
	CRegistryStore store;
	Open(store);
	SRegistryDelta delta;
	delta.FileUpserts.push_back(MakeFile("/Project/Art/Ship.bin", 10u, EFileClass::Companion));
	AddDocument(
		delta,
		{
			ByPath("/Project/a.png", "importer", EDepFlags::Build | EDepFlags::Path | EDepFlags::Declared),
			ByPath("/Project/b.png", "guess", EDepFlags {}), ByPath("/Project/Art/Ship.bin", "companion"),
			ByPath("/Project/c.png", "base", EDepFlags::Build | EDepFlags::Declared)
		});
	store.Commit(std::move(delta));
	EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { "REF001 W base: reference '/Project/c.png' resolves to nothing" }))
		<< "a build that needs the asset by its id does not say so itself";
	ExpectSameAfterAdoption(store);
}

#if FRT_WITH_DEV_TOOLS
TEST(MissingReferenceTest, TheMessageNamesTheLikeliestAssetAndSaysItAgainWhenThatChanges)
{
	CRegistryStore store;
	Open(store);
	const FString missing = "REF001 W albedo: reference '/Project/Art/Rock.png' resolves to nothing";
	SRegistryDelta delta;
	AddDocument(delta, { ByPath(kRockPath, "albedo") });
	AddDocument(delta, { ByPath("/Project/Сцена/Gone/Shop.frt", "base") }, "/Project/Сцена/Shop.frt");
	store.Commit(std::move(delta));
	EXPECT_EQ(
		ProblemsOf(store.Live()),
		(Lines_T { "REF001 W base: reference '/Project/Сцена/Gone/Shop.frt' resolves to nothing" }))
		<< "the later record of the file; the asset that refers is no candidate for what it derives from";

	SRegistryDelta again;
	AddDocument(again, { ByPath(kRockPath, "albedo") });
	store.Commit(std::move(again));
	EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { missing }));

	SRegistryDelta other;
	AddTexture(other, "/Project/Old/rock.PNG");
	store.Commit(std::move(other));
	EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { missing + ": did it become '/Project/Old/rock.PNG'?" }));

	// A better one: the asset that was at the path once.
	SRegistryDelta better;
	better.FileUpserts.push_back(MakeFile("/Project/New/Boulder.png"));
	SRecordUpsert boulder = MakeRecord("/Project/New/Boulder.png");
	boulder.FormerPaths = { FString("/Project/art/ROCK.png") };
	better.RecordUpserts.push_back(std::move(boulder));
	store.Commit(std::move(better));
	EXPECT_EQ(
		ProblemsOf(store.Live()),
		(Lines_T {
			"REF006 I albedo: reference '/Project/Art/Rock.png' resolves to '/Project/New/Boulder.png' through its "
			"former path (FormerPaths)"
		}))
		<< "which the path leads to by itself";

	SRegistryDelta gone;
	gone.FileRemoves = { FString("/Project/New/Boulder.png"), FString("/Project/Old/rock.PNG") };
	store.Commit(std::move(gone));
	EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { missing }));
}

TEST(MissingReferenceTest, OneOfManyAssetsWithTheNameIsNoHint)
{
	CRegistryStore store;
	Open(store);
	const FString missing = "REF001 W albedo: reference '/Project/Art/Rock.png' resolves to nothing";
	SRegistryDelta delta;
	AddDocument(delta, { ByPath(kRockPath, "albedo") });
	for (uint32 i = 0u; i < kMaxAlikeCandidates; ++i)
	{
		AddTexture(delta, FString::Format("/Project/M{}/Rock.png", i));
	}
	store.Commit(std::move(delta));
	const Lines_T named { missing + ": did it become '/Project/M0/Rock.png'?" };
	EXPECT_EQ(ProblemsOf(store.Live()), named);

	SRegistryDelta more;
	AddTexture(more, "/Project/Z/Rock.png");
	store.Commit(std::move(more));
	EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { missing }));
	ExpectSameAfterAdoption(store);

	SRegistryDelta fewer;
	fewer.FileRemoves = { FString("/Project/Z/Rock.png") };
	store.Commit(std::move(fewer));
	EXPECT_EQ(ProblemsOf(store.Live()), named) << "the message follows when one of them goes";

	SRegistryDelta moved;
	moved.FileRemoves = { FString("/Project/M0/Rock.png") };
	AddTexture(moved, "/Project/Z/Rock.png");
	store.Commit(std::move(moved));
	EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { missing + ": did it become '/Project/M1/Rock.png'?" }));
	ExpectSameAfterAdoption(store);
}

// How many files of the name fit changes too when none comes or goes: one takes another type, or gets the wanted part.
TEST(MissingReferenceTest, OneOfManyThatNoLongerFitsMakesTheOthersAHint)
{
	const reflect::SCoreTypeIds& types = reflect::core_types::Get();
	CRegistryStore store;
	Open(store);
	const auto shipOf = [] (uint32 I) { return FString::Format("/Project/S{}/Ship.gltf", I); };
	const auto addShip = [&] (SRegistryDelta& Delta, uint32 I, bool bHull)
	{
		Delta.FileUpserts.push_back(MakeFile(shipOf(I)));
		SRecordUpsert ship = MakeRecord(shipOf(I), types.Model, "Model.Gltf");
		ship.SubEntries.push_back(MakePart(bHull ? "hull" : "sail", types.Material));
		Delta.RecordUpserts.push_back(std::move(ship));
	};
	const auto addRock = [&] (SRegistryDelta& Delta, uint32 I, reflect::TypeId Type)
	{
		const FString path = FString::Format("/Project/M{}/Rock.png", I);
		Delta.FileUpserts.push_back(MakeFile(path));
		Delta.RecordUpserts.push_back(MakeRecord(path, Type));
	};
	SRegistryDelta delta;
	SEdgeDecl rock = ByPath(kRockPath, "albedo");
	rock.ExpectedType = types.Texture;
	AddDocument(delta, { rock, ByPath("/Project/Art/Ship.gltf#hull", "base") });
	for (uint32 i = 0u; i <= kMaxAlikeCandidates; ++i)
	{
		addRock(delta, i, types.Texture);
		addShip(delta, i, true);
	}
	store.Commit(std::move(delta));
	const FString rockMissing = "REF001 W albedo: reference '/Project/Art/Rock.png' resolves to nothing";
	const FString hullMissing = "REF001 W base: reference '/Project/Art/Ship.gltf#hull' resolves to nothing";
	EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { rockMissing, hullMissing }));

	SRegistryDelta fewer;
	addRock(fewer, 0u, types.Material);
	addShip(fewer, 0u, false);
	store.Commit(std::move(fewer));
	EXPECT_EQ(
		ProblemsOf(store.Live()),
		(Lines_T {
			rockMissing + ": did it become '/Project/M1/Rock.png'?",
			hullMissing + ": did it become '/Project/S1/Ship.gltf#hull'?"
		}));

	SRegistryDelta again;
	addRock(again, 0u, types.Texture);
	addShip(again, 0u, true);
	store.Commit(std::move(again));
	EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { rockMissing, hullMissing }));
}

// Above the number of files that are looked at a commit does not ask again, so the one that crosses it, either way, has to.
TEST(MissingReferenceTest, ANameOrBytesOfMoreFilesThanAreLookedAtAreNoHintUntilFewerHaveThem)
{
	const reflect::SCoreTypeIds& types = reflect::core_types::Get();
	const hash::SContentHash bytes = hash::HashContent(FStringView("камінь").AsBytes());
	for (const bool bBytes : { false, true })
	{
		SCOPED_TRACE(bBytes ? "bytes" : "name");
		CRegistryStore store;
		Open(store);
		const auto pathOf = [bBytes] (uint32 I)
		{
			return bBytes ? FString::Format("/Project/M/Copy{}.png", I) : FString::Format("/Project/M{}/Rock.png", I);
		};
		const auto addFile = [&] (SRegistryDelta& Delta, uint32 I, reflect::TypeId Type)
		{
			Delta.FileUpserts.push_back(MakeFile(pathOf(I)));
			if (bBytes)
			{
				Delta.FileUpserts.back().ContentHash = bytes;
			}
			Delta.RecordUpserts.push_back(MakeRecord(pathOf(I), Type));
		};
		SRegistryDelta delta;
		SEdgeDecl rock = ByPath(kRockPath, "albedo");
		rock.ExpectedType = types.Texture;
		AddDocument(delta, { rock });
		if (bBytes)
		{
			delta.Tombstones.push_back(STombstone { GuidOf(kRockPath), FString(kRockPath), bytes, {}, 1 });
		}
		addFile(delta, 0u, types.Texture);
		for (uint32 i = 1u; i < kMaxAlikeFiles; ++i)
		{
			addFile(delta, i, types.Material);
		}
		store.Commit(std::move(delta));
		const FString missing = "REF001 W albedo: reference '/Project/Art/Rock.png' resolves to nothing";
		const Lines_T named { missing + ": did it become '" + pathOf(0u) + "'?" };
		EXPECT_EQ(ProblemsOf(store.Live()), named);

		for (const uint32 more : { 1u, 5u })
		{
			SCOPED_TRACE(more);
			SRegistryDelta came;
			SRegistryDelta went;
			for (uint32 i = 0u; i < more; ++i)
			{
				addFile(came, 1000u + i, types.Material);
				went.FileRemoves.push_back(pathOf(1000u + i));
			}
			store.Commit(std::move(came));
			EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { missing }));
			if (more == 5u)
			{
				SRegistryDelta another;
				addFile(another, 2000u, types.Material);
				store.Commit(std::move(another));
				EXPECT_EQ(store.GetLastCommitStats().RecordsChecked, 1u) << "the record that came, and no reference";
				EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { missing }));
				went.FileRemoves.push_back(pathOf(2000u));
			}
			store.Commit(std::move(went));
			EXPECT_EQ(ProblemsOf(store.Live()), named);
		}
	}
}

// While too many have its name, a reference still follows what is not found by the name.
TEST(MissingReferenceTest, AReferenceWithTooManyFilesOfItsNameFollowsAFormerPathAndTheBytes)
{
	CRegistryStore store;
	Open(store);
	SRegistryDelta delta;
	SEdgeDecl rock = ByPath(kRockPath, "albedo");
	rock.ExpectedType = reflect::core_types::Get().Texture;
	AddDocument(delta, { rock });
	for (uint32 i = 0u; i <= kMaxAlikeFiles; ++i)
	{
		AddTexture(delta, FString::Format("/Project/M{}/Rock.png", i));
	}
	store.Commit(std::move(delta));
	const FString missing = "REF001 W albedo: reference '/Project/Art/Rock.png' resolves to nothing";
	EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { missing }));
	SRegistryDelta former;
	former.FileUpserts.push_back(MakeFile("/Project/Boulder.png"));
	former.RecordUpserts.push_back(MakeRecord("/Project/Boulder.png"));
	former.RecordUpserts.back().FormerPaths = { FString("/Project/art/ROCK.png") };
	store.Commit(std::move(former));
	EXPECT_EQ(
		ProblemsOf(store.Live()),
		(Lines_T {
			"REF006 I albedo: reference '/Project/Art/Rock.png' resolves to '/Project/Boulder.png' through its former path "
			"(FormerPaths)"
		}));
	SRegistryDelta bytes;
	bytes.FileRemoves = { FString("/Project/Boulder.png") };
	bytes.Tombstones.push_back(STombstone {
		GuidOf(kRockPath), FString(kRockPath), hash::HashContent(FStringView("камінь").AsBytes()), {}, 1
	});
	AddTexture(bytes, "/Project/Copy.png");
	bytes.FileUpserts.back().ContentHash = hash::HashContent(FStringView("камінь").AsBytes());
	store.Commit(std::move(bytes));
	EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { missing + ": did it become '/Project/Copy.png'?" }));
}

// An image entry of a model stands for the file that the image lives in, and is as good as that one is.
TEST(MissingReferenceTest, AModelsImageIsAHintWhileItsFileFits)
{
	const reflect::SCoreTypeIds& types = reflect::core_types::Get();
	CRegistryStore store;
	Open(store);
	SRegistryDelta delta;
	SEdgeDecl hull = ByPath("/Project/Gone/Ship.gltf#image:hull", "albedo");
	hull.ExpectedType = types.Texture;
	AddDocument(delta, { hull });
	AddShip(delta, MakeShip({}, kHullImagePath));
	AddTexture(delta, kHullImagePath);
	store.Commit(std::move(delta));
	const FString missing = "REF001 W albedo: reference '/Project/Gone/Ship.gltf#image:hull' resolves to nothing";
	const Lines_T named { missing + ": did it become '/Project/Art/hull.png'?" };
	EXPECT_EQ(ProblemsOf(store.Live()), named);
	for (const reflect::TypeId type : { types.Raw, types.Texture })
	{
		SRegistryDelta other;
		other.FileUpserts.push_back(MakeFile(kHullImagePath));
		other.RecordUpserts.push_back(MakeRecord(kHullImagePath, type));
		store.Commit(std::move(other));
		EXPECT_EQ(ProblemsOf(store.Live()), type == types.Texture ? named : Lines_T { missing });
	}
	// Its type is one that this process learns later: it is bound without a commit that names the file.
	SRegistryDelta waiting;
	waiting.FileUpserts.push_back(MakeFile(kHullImagePath));
	waiting.RecordUpserts.push_back(MakeRecord(kHullImagePath, reflect::InvalidTypeId));
	waiting.RecordUpserts.back().Pending = SPendingType { "frt.Texture", ComputeTagSchemaHash(types.Texture) };
	store.Commit(std::move(waiting));
	EXPECT_EQ(ProblemsOf(store.Live()), Lines_T { missing });
	EXPECT_EQ(store.RefreshAllTypeTables().Bound, 1u);
	EXPECT_EQ(ProblemsOf(store.Live()), named);
	SRegistryDelta gone;
	gone.FileRemoves = { FString(kHullImagePath) };
	store.Commit(std::move(gone));
	EXPECT_EQ(ProblemsOf(store.Live()), Lines_T { missing });
	SRegistryDelta back;
	AddTexture(back, kHullImagePath);
	store.Commit(std::move(back));
	EXPECT_EQ(ProblemsOf(store.Live()), named);
}

// Finding what a reference may have meant takes a walk over the whole registry once, not at every commit that asks.
TEST(MissingReferenceTest, TheRegistryIsWalkedForCandidatesOnceAndOnlyWhenOneIsLookedFor)
{
	CRegistryStore store;
	Open(store);
	const auto walksOf = [&store] (SRegistryDelta Delta)
	{
		store.Commit(std::move(Delta));
		return store.GetLastCommitStats().CandidateWalks;
	};
	SRegistryDelta unknown;
	AddDocument(unknown, { ById(SAssetId { GuidOf("nobody"), 0u }, {}, "a") });
	EXPECT_EQ(walksOf(std::move(unknown)), 0u) << "an id that nothing knows says nothing to look for";
	EXPECT_EQ(ProblemsOf(store.Live()).size(), 1u);

	const FString missing = "REF001 W a: reference '/Project/Art/Rock.png' resolves to nothing";
	SRegistryDelta delta;
	AddDocument(delta, { ByPath(kRockPath, "a") });
	EXPECT_EQ(walksOf(std::move(delta)), 1u);
	EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { missing }));

	const auto becameOf = [&missing] (const char* Path)
	{
		return Lines_T { missing + ": did it become '" + Path + "'?" };
	};
	const hash::SContentHash bytes = hash::HashContent(FStringView("камінь").AsBytes());
	SRegistryDelta named;
	AddTexture(named, "/Project/New/rock.png");
	EXPECT_EQ(walksOf(std::move(named)), 0u);
	EXPECT_EQ(ProblemsOf(store.Live()), becameOf("/Project/New/rock.png")) << "a record that came since";
	SRegistryDelta tombstone;
	tombstone.Tombstones.push_back(STombstone { GuidOf(kRockPath), FString(kRockPath), bytes, {}, 1 });
	AddTexture(tombstone, "/Project/Stone.png");
	EXPECT_EQ(walksOf(std::move(tombstone)), 0u);
	EXPECT_EQ(ProblemsOf(store.Live()), becameOf("/Project/New/rock.png"));
	SRegistryDelta written;
	written.FileUpserts.push_back(MakeFile("/Project/Stone.png"));
	written.FileUpserts.back().ContentHash = bytes;
	EXPECT_EQ(walksOf(std::move(written)), 0u);
	EXPECT_EQ(ProblemsOf(store.Live()), becameOf("/Project/Stone.png")) << "a tombstone, and bytes, that came since";
	SRegistryDelta gone;
	gone.FileRemoves = { FString("/Project/Stone.png"), FString("/Project/New/rock.png") };
	EXPECT_EQ(walksOf(std::move(gone)), 0u);
	EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { missing }));

	// What goes leaves the lists at once, so nothing makes them again but a compaction.
	uint32 walks = 0u;
	for (uint32 i = 0u; i < 2100u; ++i)
	{
		SRegistryDelta edit;
		edit.FileUpserts.push_back(MakeFile("/Project/Edited.png"));
		edit.FileUpserts.back().ContentHash = hash::HashContent(FString::Format("{}", i).View().AsBytes());
		if (i == 0u)
		{
			edit.RecordUpserts.push_back(
				MakeRecord("/Project/Edited.png", reflect::core_types::Get().Texture, "Texture.Image"));
		}
		AddTexture(edit, "/Project/Other/Rock.png");
		walks += walksOf(std::move(edit));
	}
	EXPECT_EQ(walks, 0u);
	EXPECT_EQ(ProblemsOf(store.Live()), becameOf("/Project/Other/Rock.png"));
	store.CompactTables();
	SRegistryDelta last;
	last.FileRemoves = { FString("/Project/Other/Rock.png") };
	EXPECT_EQ(walksOf(std::move(last)), 1u) << "a compaction gives the tombstones other rows";
	EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { missing }));
}

// The .meta of a file was not committed, or was lost: the file has another id where somebody else opens the project.
TEST(MissingReferenceTest, AnotherAssetAtTheVeryPathIsNoAssetThatItBecame)
{
	CRegistryStore store;
	Open(store);
	SRegistryDelta delta;
	AddDocument(delta, { ById(SAssetId { GuidOf("lost meta"), 0u }, kRockPath, "albedo") });
	AddTexture(delta, kRockPath);
	store.Commit(std::move(delta));
	const FString start =
		FString::Format("REF001 W albedo: reference '{{{}}}' resolves to nothing; ", GuidOf("lost meta").ToString());
	EXPECT_EQ(
		ProblemsOf(store.Live()),
		(Lines_T {
			start
			+ "the reference says it was at '/Project/Art/Rock.png': another asset is there now (was its .meta lost or made "
				"anew?)"
		}));
	ExpectSameAfterAdoption(store);

	// The reference's path is older than the last one, and the other asset is there.
	SRegistryDelta moved;
	moved.Tombstones.push_back(STombstone { GuidOf("lost meta"), FString("/Project/Art/Stone.png"), {}, {}, 1 });
	store.Commit(std::move(moved));
	EXPECT_EQ(
		ProblemsOf(store.Live()),
		(Lines_T {
			start
			+ "it was last at '/Project/Art/Stone.png' (the reference says '/Project/Art/Rock.png'): another asset is at "
				"'/Project/Art/Rock.png' now (was its .meta lost or made anew?)"
		}));
}

// A reference by path finds the bytes of what was there through the tombstone: when that says another place, so does the message.
TEST(MissingReferenceTest, ATombstoneThatNamesAnotherPlaceTakesItsBytesFromTheReferencesToTheOldOne)
{
	const hash::SContentHash bytes = hash::HashContent(FStringView("камінь").AsBytes());
	CRegistryStore store;
	Open(store);
	SRegistryDelta delta;
	AddDocument(delta, { ByPath(kRockPath, "albedo") });
	delta.Tombstones.push_back(STombstone { GuidOf(kRockPath), FString(kRockPath), bytes, {}, 1 });
	AddTexture(delta, "/Project/Renamed.png");
	delta.FileUpserts.back().ContentHash = bytes;
	store.Commit(std::move(delta));
	const FString missing = "REF001 W albedo: reference '/Project/Art/Rock.png' resolves to nothing";
	EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { missing + ": did it become '/Project/Renamed.png'?" }));

	SRegistryDelta other;
	other.Tombstones.push_back(STombstone {
		GuidOf(kRockPath), FString("/Project/Art/Moss.png"), hash::HashContent(FStringView("мох").AsBytes()), {}, 2
	});
	store.Commit(std::move(other));
	EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { missing }));
	ExpectSameAfterAdoption(store);
}

TEST(MissingReferenceTest, AFileWithTheBytesOfTheOneThatIsGoneIsNamedBeforeOneWithItsName)
{
	const hash::SContentHash bytes = hash::HashContent(FStringView("камінь").AsBytes());
	CRegistryStore store;
	Open(store);
	SRegistryDelta delta;
	AddDocument(delta, { ById(SAssetId { GuidOf(kRockPath), 0u }, {}, "albedo") });
	delta.Tombstones.push_back(STombstone { GuidOf(kRockPath), FString(kRockPath), bytes, {}, 1 });
	AddTexture(delta, "/Project/Other/Rock.png");
	AddTexture(delta, "/Project/Renamed.png");
	store.Commit(std::move(delta));
	EXPECT_TRUE(ProblemsOf(store.Live()).at(0).EndsWith(": did it become '/Project/Other/Rock.png'?"));

	// Only the bytes of the other file become known: no record changes.
	SRegistryDelta hashed;
	hashed.FileUpserts.push_back(MakeFile("/Project/Renamed.png"));
	hashed.FileUpserts.back().ContentHash = bytes;
	store.Commit(std::move(hashed));
	EXPECT_TRUE(ProblemsOf(store.Live()).at(0).EndsWith(": did it become '/Project/Renamed.png'?"))
		<< ProblemsOf(store.Live()).at(0);
	ExpectSameAfterAdoption(store);
}
#endif


// ---------------- REF005 ----------------

TEST(MissingReferenceTest, ASubAssetWhoseLabelIsGoneIsRef005UntilTheLabelIsBack)
{
	const SAssetId hull { GuidOf(kShipPath), MakeSubId("material:Hull") };
	CRegistryStore store;
	Open(store);
	SRegistryDelta delta;
	AddShip(delta, MakeShip({ "material:Hull", "material:Mast" }));
	AddDocument(
		delta,
		{
			ById(hull, kShipPath, "byId"), ByPath("/Project/Art/Ship.gltf#material:Hull", "byPath"),
			ByPath("/Project/Art/Ship.gltf#material:Ghost", "never"),
			ByPath("/Project/Art/Ship.gltf#material:Mast", "fine"), ByPath(kShipPath, "file")
		});
	store.Commit(std::move(delta));
	const auto line = [] (const char* Field, const char* Label)
	{
		return FString::Format(
			"REF005 E {}: '/Project/Art/Ship.gltf' has no sub-asset '{}' (its label was renamed or removed in the source, "
			"or it never had one)",
			Field, Label);
	};
	EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { line("never", "material:Ghost") }));

	SRegistryDelta renamed;
	AddShip(renamed, MakeShip({ "material:Body", "material:Mast" }));
	store.Commit(std::move(renamed));
	EXPECT_EQ(
		ProblemsOf(store.Live()),
		(Lines_T { line("byId", "material:Hull"), line("byPath", "material:Hull"), line("never", "material:Ghost") }))
		<< "the id's label is remembered from the commit that lost it";
	{
		// Another start, or a validate, has never seen the label, and an id says nothing to anybody.
		CRegistryStore adopted;
		adopted.AdoptImage(store.Live().ExportImage({}), 9u);
		adopted.CompleteInitialScan();
		EXPECT_EQ(
			ProblemsOf(adopted.Live()),
			(Lines_T {
				FString::Format(
					"REF005 E byId: '/Project/Art/Ship.gltf' has no sub-asset of the label that the reference gives (its `sub`; id "
					"${:016x}): it was renamed or removed in the source, or it never had one",
					hull.SubId),
				line("byPath", "material:Hull"), line("never", "material:Ghost")
			}));
	}

	SRegistryDelta back;
	AddShip(back, MakeShip({ "material:Hull", "material:Mast" }));
	store.Commit(std::move(back));
	EXPECT_EQ(ProblemsOf(store.Live()), (Lines_T { line("never", "material:Ghost") }));
	ExpectSameAfterAdoption(store);
}

TEST(MissingReferenceTest, ASubAssetIsNotAskedForWhileItsFilesLabelsAreNotKnown)
{
	CRegistryStore store;
	Open(store);
	SRegistryDelta delta;
	AddDocument(delta, { ByPath("/Project/Art/Ship.gltf#material:Hull", "part") });
	AddShip(delta, MakeShip({ "material:Body" }));
	delta.RecordUpserts.back().Flags = ERecordFlags::LabelsPending;
	store.Commit(std::move(delta));
	EXPECT_EQ(ProblemsOf(store.Live()), Lines_T {}) << "its export has not run";
	ExpectSameAfterAdoption(store);

	for (const EImportStatus status :
		{ EImportStatus::ImporterUnavailable, EImportStatus::AnalyzeFailed, EImportStatus::NotAnalyzed })
	{
		SRegistryDelta blocked;
		AddShip(blocked, MakeShip({ "material:Body" }));
		blocked.RecordUpserts.back().ImportStatus = status;
		store.Commit(std::move(blocked));
		EXPECT_EQ(ProblemsOf(store.Live()), Lines_T {}) << "status " << static_cast<uint32>(status);
	}

	SRegistryDelta known;
	AddShip(known, MakeShip({ "material:Body" }));
	store.Commit(std::move(known));
	EXPECT_EQ(ProblemsOf(store.Live()).size(), 1u) << "the document did not change, the file's labels came";

	SRegistryDelta pending;
	AddShip(pending, MakeShip({ "material:Body" }));
	pending.RecordUpserts.back().Flags = ERecordFlags::LabelsPending;
	store.Commit(std::move(pending));
	EXPECT_EQ(ProblemsOf(store.Live()), Lines_T {}) << "an edit the export has not read";
}

// What a reference leads to is part of what its record says, whatever problems it has: a loader walks the closure of a listed
// record again.
TEST(MissingReferenceTest, ARecordIsListedWhenASubAssetItNamesComesOrGoesThoughItsProblemsStay)
{
	CRegistryStore store;
	Open(store);
	const auto commitShip = [&store] (
		std::initializer_list<FStringView> Materials,
		ERecordFlags Flags,
		EImportStatus Status = EImportStatus::Analyzed)
	{
		const uint64 before = store.GetRevision();
		SRegistryDelta ship;
		AddShip(ship, MakeShip(Materials));
		ship.RecordUpserts.back().Flags = Flags;
		ship.RecordUpserts.back().ImportStatus = Status;
		store.Commit(std::move(ship));
		std::set<FString> listed;
		EXPECT_TRUE(store.ForEachChangeSince(before, [&] (const SRecordChange& Change)
		{
			EXPECT_EQ(ProblemsOf(store.Live(), Change.MountPath), Lines_T {}) << Change.MountPath.CStr();
			listed.insert(FString(Change.MountPath));
		}));
		return listed;
	};
	(void)commitShip({ "material:Mast" }, ERecordFlags::LabelsPending);
	SRegistryDelta delta;
	AddDocument(
		delta, { ById(SAssetId { GuidOf(kShipPath), MakeSubId("material:Hull") }, {}, "a") }, "/Project/Id.frt");
	AddDocument(delta, { ByPath("/Project/Art/Ship.gltf#material:Hull", "a") }, "/Project/Path.frt");
	AddDocument(
		delta,
		{
			ByPath(kShipPath, "a"), ById(SAssetId { GuidOf(kShipPath), 0u }, {}, "b"),
			ByPath("/Project/Art/Ship.gltf#material:Mast", "c")
		},
		"/Project/Other.frt");
	store.Commit(std::move(delta));

	const std::set<FString> alone { FString(kShipPath) };
	std::set<FString> all = alone;
	all.insert({ "/Project/Id.frt", "/Project/Path.frt" });
	EXPECT_EQ(commitShip({ "material:Hull", "material:Mast" }, ERecordFlags::None), all) << "the labels came";
	EXPECT_EQ(commitShip({ "material:Mast", "material:Hull" }, ERecordFlags::None), alone) << "in another order";
	EXPECT_EQ(commitShip({ "material:Mast" }, ERecordFlags::LabelsPending), all) << "the part went";
	EXPECT_EQ(commitShip({ "material:Mast" }, ERecordFlags::LabelsPending), alone);
	EXPECT_EQ(commitShip({ "material:Mast" }, ERecordFlags::None, EImportStatus::ImporterUnavailable), all)
		<< "nobody waits for the part any more";
}

TEST(MissingReferenceTest, AnImageOfAModelThatLivesInItsOwnFileIsRef005NamingTheFile)
{
	const SAssetId entry { GuidOf(kShipPath), MakeSubId("image:hull") };
	CRegistryStore store;
	Open(store);
	SRegistryDelta delta;
	AddDocument(delta, { ById(entry, kShipPath, "byId"), ByPath("/Project/Art/Ship.gltf#image:hull", "byPath") });
	AddShip(delta, MakeShip({}));
	store.Commit(std::move(delta));
	EXPECT_EQ(ProblemsOf(store.Live()), Lines_T {}) << "embedded: the model builds it";

	const auto expected = [] (const char* Where)
	{
		const FString text = FString::Format(
			"'/Project/Art/Ship.gltf#image:hull' refers to an image of the model that lives in its own file{}", Where);
		return Lines_T { "REF005 E byId: " + text, "REF005 E byPath: " + text };
	};
	SRegistryDelta external;
	AddShip(external, MakeShip({}, "/Project/Art/HULL.png"));
	store.Commit(std::move(external));
	EXPECT_EQ(ProblemsOf(store.Live()), expected(", '/Project/Art/HULL.png', which is missing"));
	EXPECT_EQ(ProblemsOf(store.Live(), kShipPath), Lines_T {}) << "its importer follows its own images";

	SRegistryDelta image;
	AddTexture(image, kHullImagePath);
	store.Commit(std::move(image));
	EXPECT_EQ(ProblemsOf(store.Live()), expected(": use '/Project/Art/hull.png'")) << "as the file is spelled";
	ExpectSameAfterAdoption(store);

	// No importer takes it: there is no asset to use.
	SRegistryDelta unclaimed;
	unclaimed.FileRemoves = { FString(kHullImagePath) };
	unclaimed.FileUpserts.push_back(MakeFile("/Project/Art/HULL.png", 10u, EFileClass::Companion));
	store.Commit(std::move(unclaimed));
	EXPECT_EQ(ProblemsOf(store.Live()), expected(", '/Project/Art/HULL.png', which no importer takes"));

	SRegistryDelta embedded;
	AddShip(embedded, MakeShip({}));
	store.Commit(std::move(embedded));
	EXPECT_EQ(ProblemsOf(store.Live()), Lines_T {});
}


// ---------------- REF006 for a row's former key ----------------

TEST(MissingReferenceTest, APathByAFormerKeyOfARowIsRef006OnceTheInitialScanIsOver)
{
	const auto addTable = [] (SRegistryDelta& Delta, bool bRenamed, FStringView Path)
	{
		const reflect::SCoreTypeIds& types = reflect::core_types::Get();
		Delta.FileUpserts.push_back(MakeFile(Path));
		SRecordUpsert table = MakeRecord(Path, types.DataTable, "DataTable.Csv");
		table.Guid = GuidOf(kAmmoPath);
		table.SubEntries.push_back(
			MakePart(bRenamed ? "Rifle556" : "Rifle", types.Texture, bRenamed ? MakeRowId("Rifle") : 0u));
		AppendRenamedSubAliases(table.Guid, table.SubEntries, table.Aliases);
		if (Path != kAmmoPath)
		{
			table.FormerPaths = { FString(kAmmoPath) };
		}
		Delta.RecordUpserts.push_back(std::move(table));
	};
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	addTable(delta, true, kAmmoPath);
	AddDocument(
		delta,
		{ ByPath("/Project/Data/Ammo.csv#Rifle", "former"), ByPath("/Project/Data/Ammo.csv#Rifle556", "current") });
	store.Commit(std::move(delta));
	EXPECT_EQ(ProblemsOf(store.Live()), Lines_T {}) << "the scan may yet bring the table as it is now";
	store.CompleteInitialScan();
	EXPECT_EQ(
		ProblemsOf(store.Live()),
		(Lines_T {
			"REF006 I former: reference '/Project/Data/Ammo.csv#Rifle' resolves to '/Project/Data/Ammo.csv#Rifle556' "
			"through a renamed sub-asset or row (SubAssets.Renamed)"
		}));
	ExpectSameAfterAdoption(store);

	// The file moved as well: one line says both.
	SRegistryDelta moved;
	moved.FileRemoves = { FString(kAmmoPath) };
	addTable(moved, true, "/Project/Ammo.csv");
	store.Commit(std::move(moved));
	const Lines_T both = ProblemsOf(store.Live());
	ASSERT_EQ(both.size(), 2u);
	EXPECT_EQ(
		both[0],
		"REF006 I former: reference '/Project/Data/Ammo.csv#Rifle' resolves to '/Project/Ammo.csv#Rifle556' through its former "
		"path (FormerPaths) and a former key of the row");
	EXPECT_EQ(
		both[1],
		"REF006 I current: reference '/Project/Data/Ammo.csv' resolves to '/Project/Ammo.csv#Rifle556' through its former path "
		"(FormerPaths)");

	SRegistryDelta undone;
	undone.FileRemoves = { FString("/Project/Ammo.csv") };
	addTable(undone, false, kAmmoPath);
	AddDocument(undone, { ByPath("/Project/Data/Ammo.csv#Rifle", "former") });
	store.Commit(std::move(undone));
	EXPECT_EQ(ProblemsOf(store.Live()), Lines_T {});
}

// REF006 is a notice about how a path is written, whoever wrote it: an importer's own, a file without a schema too.
TEST(MissingReferenceTest, AFormerKeyInAnyPathIsSaidWhetherItCameBeforeTheInitialScansEndOrAfter)
{
	const auto fill = [] (CRegistryStore& Store)
	{
		SRegistryDelta delta;
		const reflect::SCoreTypeIds& types = reflect::core_types::Get();
		delta.FileUpserts.push_back(MakeFile(kAmmoPath));
		SRecordUpsert table = MakeRecord(kAmmoPath, types.DataTable, "DataTable.Csv");
		table.SubEntries.push_back(MakePart("Rifle556", types.Texture, MakeRowId("Rifle")));
		AppendRenamedSubAliases(table.Guid, table.SubEntries, table.Aliases);
		delta.RecordUpserts.push_back(std::move(table));
		AddDocument(delta, { ByPath("/Project/Data/Ammo.csv#Rifle", "guess", EDepFlags {}) }, "/Project/Guess.frt");
		AddDocument(
			delta,
			{
				ByPath("/Project/Data/Ammo.csv#Rifle", "read", EDepFlags::Build | EDepFlags::Path | EDepFlags::Declared)
			},
			"/Project/Read.frt");
		Store.Commit(std::move(delta));
	};
	CRegistryStore before;
	before.Commit(MakeMountsDelta());
	fill(before);
	before.CompleteInitialScan();
	CRegistryStore after;
	Open(after);
	fill(after);
	for (const auto& [path, field] :
		{ std::pair("/Project/Guess.frt", "guess"), std::pair("/Project/Read.frt", "read") })
	{
		SCOPED_TRACE(path);
		const Lines_T expected {
			FString::Format(
				"REF006 I {}: reference '/Project/Data/Ammo.csv#Rifle' resolves to '/Project/Data/Ammo.csv#Rifle556' through a "
				"renamed sub-asset or row (SubAssets.Renamed)",
				field)
		};
		EXPECT_EQ(ProblemsOf(after.Live(), path), expected);
		EXPECT_EQ(ProblemsOf(before.Live(), path), expected);
	}
}


// ---------------- Through the registry ----------------

// CAssetRegistry ends the hold with its initial scan, from an empty cache and from its snapshots, and an edit it scans later
// brings and takes the problem back.
TEST(MissingReferenceTest, ARegistryReportsThemOnceItsInitialScanIsOver)
{
	FRT_TEST_MEMORY_POOL();
	const test::rules::CRulesTree tree("Втрачене 参照");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent(
		"Камінь.frt",
		"$type: frt.Material\n$version: 4\nbase: { $asset: 0f8fad5bd9cb469fa165708f7f4c8b1a, path: /Project/Base.frt }\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u, .Name = "FRT Missing References" });
	constexpr FStringView document = "/Project/Камінь.frt";
	for (const bool bWarm : { false, true })
	{
		SCOPED_TRACE(bWarm ? "from the snapshots" : "from nothing");
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
		desc.Pool = &pool;
		desc.bWriter = true;
		CAssetRegistry registry(std::move(desc));
		registry.Start();
		ASSERT_TRUE(registry.WaitForInitialScan(60.0));
		const Lines_T problems = ProblemsOf(registry.Live(), document);
		EXPECT_EQ(
			problems,
			(Lines_T {
				"REF001 W base: reference '{0f8fad5bd9cb469fa165708f7f4c8b1a}' resolves to nothing; the reference says it was "
				"at '/Project/Base.frt'"
			}));
		EXPECT_EQ(ProblemsOf(*registry.Acquire(), document), problems) << "and publishes it";
		if (bWarm)
		{
			tree.WriteProjectContent("Base.frt", "$type: frt.Material\n$version: 4\n");
			tree.WriteProjectContent("Base.frt.meta", "FormatVersion: 1\nGuid: 0f8fad5bd9cb469fa165708f7f4c8b1a\n");
			const FString project[] = { FString("/Project") };
			ASSERT_TRUE(registry.ScanPathsSynchronous(project, 60.0));
			EXPECT_EQ(ProblemsOf(registry.Live(), document), Lines_T {});
		}
		registry.ShutDown();
	}
}
