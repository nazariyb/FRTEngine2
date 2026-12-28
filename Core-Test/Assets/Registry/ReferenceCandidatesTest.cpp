// What a reference that leads to nothing may have meant (Assets/Registry/ReferenceCandidates.h), over a store of a few files:
// - the asset that is at the path or was once, one with the bytes of the file that is gone, one with its file name, in that
//   order, by path within a reason, each asset once and with its best reason; no name that many files have;
// - by an id, by a path, and for an id without a hint through the tombstone;
// - for a sub-asset or a row the one of that id, label or former key, and nothing in a file that has none;
// - only of the type that the place takes, a derived one included, and never what the reference leads to as it is;
// - for a model's image that lives in its own file that file alone.
// Dev builds only.
#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS
#include <gtest/gtest.h>

#include <initializer_list>
#include <string>
#include <vector>

#include "Assets/Registry/RegistryTestFixture.h"

#include "Assets/Archive.h"
#include "Assets/Registry/ReferenceCandidates.h"
#include "Hash/StableHash.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;


namespace
{
constexpr FStringView kRockPath = "/Project/Art/Rock.png";
constexpr FStringView kShipPath = "/Project/Art/Ship.gltf";

SGuid GuidOf (FStringView Path)
{
	return MakeProvisionalGuid(Path);
}

hash::SContentHash BytesOf (FStringView Text)
{
	return hash::HashContent(Text.AsBytes());
}

// A file and its record, with the bytes that Content stands for.
SRecordUpsert& Add (SRegistryDelta& Delta, FStringView Path, reflect::TypeId Type, FStringView Content = {})
{
	Delta.FileUpserts.push_back(MakeFile(Path));
	if (!Content.IsEmpty())
	{
		Delta.FileUpserts.back().ContentHash = BytesOf(Content);
	}
	return Delta.RecordUpserts.emplace_back(MakeRecord(Path, Type));
}

void Remember (SRegistryDelta& Delta, FStringView Path, FStringView Content)
{
	Delta.Tombstones.push_back(STombstone { GuidOf(Path), FString(Path), BytesOf(Content), {}, 1 });
}

SArchiveRef ByPath (FStringView Path)
{
	SArchiveRef reference;
	reference.Path = FString(Path);
	return reference;
}

SArchiveRef ById (const SAssetId& Id, FStringView Hint = {})
{
	SArchiveRef reference;
	reference.Id = Id;
	reference.Path = FString(Hint);
	return reference;
}

const char* NameOf (ReferenceCandidateReason_E Reason)
{
	switch (Reason)
	{
		case ReferenceCandidateReason_E::OwnFile: return "own file";
		case ReferenceCandidateReason_E::AtPath: return "at";
		case ReferenceCandidateReason_E::FormerPath: return "path";
		case ReferenceCandidateReason_E::Content: return "bytes";
		case ReferenceCandidateReason_E::FileName: return "name";
	}
	return "?";
}

using Lines_T = std::vector<FString>;

// "<reason>: <path>" of each; the id is the one that the view finds at the path.
Lines_T Find (const CRegistryStore& Store, const SArchiveRef& Reference, reflect::TypeId Type = reflect::InvalidTypeId)
{
	const CRegistryView& view = Store.Live();
	Lines_T lines;
	for (const ReferenceCandidate_D& candidate : FindReferenceCandidates(view, Reference, Type))
	{
		lines.push_back(FString::Format("{}: {}", NameOf(candidate.Reason), candidate.Path));
		const std::optional<SRecordId> record = view.Find(candidate.Asset);
		SAssetData data;
		EXPECT_TRUE(record.has_value() && view.GetRecord(*record, data)) << lines.back().CStr();
		EXPECT_EQ(data.MountPath, candidate.Path);
	}
	return lines;
}
}


TEST(ReferenceCandidatesTest, TheOneThatWasAtThePathThenItsBytesThenItsNameEachOnce)
{
	const reflect::TypeId texture = reflect::core_types::Get().Texture;
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	Remember(delta, kRockPath, "камінь");
	Add(delta, "/Project/B/rock.PNG", texture);
	Add(delta, "/Project/A/Rock.png", texture);
	Add(delta, "/Project/Copy of it.png", texture, "камінь");
	Add(delta, "/Project/New/Rock.png", texture, "камінь").FormerPaths = { FString("/Project/art/rock.png") };
	Add(delta, "/Project/Rock.png.png", texture);
	Add(delta, "/Project/Other.png", texture, "дерево");
	store.Commit(std::move(delta));

	const Lines_T all {
		"path: /Project/New/Rock.png", "bytes: /Project/Copy of it.png", "name: /Project/A/Rock.png",
		"name: /Project/B/rock.PNG"
	};
	EXPECT_EQ(Find(store, ById(SAssetId { GuidOf(kRockPath), 0u })), all)
		<< "the tombstone says where it was and what it held";
	EXPECT_EQ(Find(store, ById(SAssetId { GuidOf(kRockPath), 0u }, kRockPath)), all)
		<< "each once, whatever leads to it";
	EXPECT_EQ(Find(store, ById(SAssetId { GuidOf("/Project/nobody"), 0u }, kRockPath)), all)
		<< "an id that nothing remembers, by its hint";

	// A path that leads somewhere by itself (REF006) has the others only.
	EXPECT_EQ(Find(store, ByPath(kRockPath)), (Lines_T { all[1], all[2], all[3] }));

	SRegistryDelta moved;
	moved.FileRemoves = { FString("/Project/New/Rock.png") };
	store.Commit(std::move(moved));
	EXPECT_EQ(Find(store, ByPath(kRockPath)), (Lines_T { all[1], all[2], all[3] }))
		<< "the bytes of what was at the path, by its tombstone";
	EXPECT_EQ(
		Find(store, ById(SAssetId { GuidOf("/Project/nobody"), 0u }, "/Project/a/ROCK.png")),
		(Lines_T { "at: /Project/A/Rock.png", "name: /Project/B/rock.PNG" }))
		<< "the file at the path has another id than the one that was there";
	EXPECT_EQ(Find(store, ByPath("/Project/Nothing/like it.png")), Lines_T {});
	EXPECT_EQ(Find(store, SArchiveRef {}), Lines_T {});
}

TEST(ReferenceCandidatesTest, OnlyWhatThePlaceTakes)
{
	const reflect::SCoreTypeIds& types = reflect::core_types::Get();
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	Add(delta, "/Project/A/Rock.png", types.Texture);
	Add(delta, "/Project/B/Rock.png", types.Material);
	store.Commit(std::move(delta));
	EXPECT_EQ(Find(store, ByPath(kRockPath)), (Lines_T { "name: /Project/A/Rock.png", "name: /Project/B/Rock.png" }));
	EXPECT_EQ(Find(store, ByPath(kRockPath), types.Material), (Lines_T { "name: /Project/B/Rock.png" }));
	EXPECT_EQ(Find(store, ByPath(kRockPath), types.Model), Lines_T {});
}

// albedo.png lies in every material's folder.
TEST(ReferenceCandidatesTest, ANameThatManyFilesHaveNamesNone)
{
	const reflect::SCoreTypeIds& types = reflect::core_types::Get();
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	Remember(delta, kRockPath, "камінь");
	Add(delta, "/Project/Copy of it.png", types.Texture, "камінь");
	Lines_T all { "bytes: /Project/Copy of it.png" };
	for (uint32 i = 0u; i < kMaxAlikeCandidates; ++i)
	{
		const FString path = FString::Format("/Project/M{}/Rock.png", i);
		Add(delta, path, types.Texture);
		all.push_back(FString::Format("name: {}", path));
	}
	Add(delta, "/Project/Other/Rock.png", types.Material);
	store.Commit(std::move(delta));
	EXPECT_EQ(Find(store, ByPath(kRockPath), types.Texture), all) << "one of another type does not count";
	EXPECT_EQ(Find(store, ByPath(kRockPath)), (Lines_T { all[0] })) << "where any type fits it does";

	SRegistryDelta more;
	Add(more, "/Project/Z/Rock.png", types.Texture);
	store.Commit(std::move(more));
	EXPECT_EQ(Find(store, ByPath(kRockPath), types.Texture), (Lines_T { all[0] }));

	SRegistryDelta fewer;
	fewer.FileRemoves = { FString("/Project/Z/Rock.png") };
	store.Commit(std::move(fewer));
	EXPECT_EQ(Find(store, ByPath(kRockPath), types.Texture), all);
}

TEST(ReferenceCandidatesTest, BytesThatManyFilesHaveNameNone)
{
	const reflect::SCoreTypeIds& types = reflect::core_types::Get();
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	Remember(delta, kRockPath, "білий");
	Add(delta, "/Project/New/Rock.png", types.Texture);
	Lines_T all;
	for (uint32 i = 0u; i < kMaxAlikeCandidates; ++i)
	{
		const FString path = FString::Format("/Project/White {}.png", i);
		Add(delta, path, types.Texture, "білий");
		all.push_back(FString::Format("bytes: {}", path));
	}
	all.push_back("name: /Project/New/Rock.png");
	store.Commit(std::move(delta));
	EXPECT_EQ(Find(store, ByPath(kRockPath)), all);

	SRegistryDelta more;
	Add(more, "/Project/White.png", types.Texture, "білий");
	store.Commit(std::move(more));
	EXPECT_EQ(Find(store, ByPath(kRockPath)), (Lines_T { all.back() }));
}

TEST(ReferenceCandidatesTest, ANameOfMoreFilesThanAreLookedAtNamesNoneThoughFewFit)
{
	const reflect::SCoreTypeIds& types = reflect::core_types::Get();
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	for (uint32 i = 0u; i + 1u < kMaxAlikeFiles; ++i)
	{
		Add(delta, FString::Format("/Project/M{}/Rock.png", i), types.Material);
	}
	Add(delta, "/Project/New/Rock.png", types.Texture);
	store.Commit(std::move(delta));
	EXPECT_EQ(Find(store, ByPath(kRockPath), types.Texture), (Lines_T { "name: /Project/New/Rock.png" }));

	SRegistryDelta more;
	Add(more, "/Project/Z/Rock.png", types.Material);
	store.Commit(std::move(more));
	EXPECT_EQ(Find(store, ByPath(kRockPath), types.Texture), Lines_T {});
}

// Two files may have one GUID until the lifecycle gives the copy its own; which came first says nothing.
TEST(ReferenceCandidatesTest, OfTwoFilesWithOneGuidTheOneThatItLeadsTo)
{
	const reflect::TypeId texture = reflect::core_types::Get().Texture;
	for (const bool bLaterFirst : { false, true })
	{
		CRegistryStore store;
		store.Commit(MakeMountsDelta());
		for (const FStringView path : {
			bLaterFirst ? "/Project/b/Rock.png" : "/Project/A/Rock.png",
			bLaterFirst ? "/Project/A/Rock.png" : "/Project/b/Rock.png"
		})
		{
			SRegistryDelta delta;
			Add(delta, path, texture).Guid = GuidOf("/Project/One");
			store.Commit(std::move(delta));
		}
		EXPECT_EQ(Find(store, ByPath(kRockPath)), (Lines_T { "name: /Project/A/Rock.png" })) << bLaterFirst;
	}
}

TEST(ReferenceCandidatesTest, ForASubAssetTheOneOfItsLabelOrId)
{
	const reflect::SCoreTypeIds& types = reflect::core_types::Get();
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	const auto addShip = [&] (FStringView Path, std::initializer_list<FStringView> Labels)
	{
		SRecordUpsert& ship = Add(delta, Path, types.Model);
		for (const FStringView label : Labels)
		{
			ship.SubEntries.push_back(SSubEntryDecl { FString(label), 0u, types.Material, ERecordFlags::None, {} });
		}
	};
	addShip("/Project/A/Ship.gltf", { "material:Hull" });
	addShip("/Project/B/Ship.gltf", { "material:Mast" });
	addShip("/Project/C/Ship#2.gltf", { "material:Hull" });
	store.Commit(std::move(delta));

	const Lines_T hull { "name: /Project/A/Ship.gltf#material:Hull" };
	EXPECT_EQ(Find(store, ByPath("/Project/Art/Ship.gltf#material:Hull")), hull);
	EXPECT_EQ(Find(store, ById(SAssetId { GuidOf(kShipPath), MakeSubId("material:Hull") }, kShipPath)), hull);
	SArchiveRef labelled = ByPath(kShipPath);
	labelled.Sub = FString("material:Hull");
	EXPECT_EQ(Find(store, labelled), hull);
	EXPECT_EQ(Find(store, ByPath("/Project/Art/Ship.gltf#material:Hull"), types.Model), Lines_T {})
		<< "the type is the sub-asset's";
	EXPECT_EQ(Find(store, ByPath("/Project/Art/Ship.gltf#material:Keel")), Lines_T {}) << "no file has it";
	EXPECT_EQ(
		Find(store, ByPath("/Project/Art/Ship#2.gltf#material:Hull")),
		(Lines_T { "name: /Project/C/Ship#2.gltf#material:Hull" }))
		<< "a file name may hold the sign";

	// The asset is there and only its label is gone: not itself, but another file that has the label.
	EXPECT_EQ(Find(store, ByPath("/Project/B/Ship.gltf#material:Hull")), hull);
}

TEST(ReferenceCandidatesTest, ForARowTheOneOfItsKeyNowOrBefore)
{
	const reflect::SCoreTypeIds& types = reflect::core_types::Get();
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	SRecordUpsert& table = Add(delta, "/Project/Data/Ammo.csv", types.DataTable);
	table.SubEntries.push_back(
		SSubEntryDecl { FString("Rifle556"), MakeRowId("Rifle"), types.Texture, ERecordFlags::None, {} });
	AppendRenamedSubAliases(table.Guid, table.SubEntries, table.Aliases);
	store.Commit(std::move(delta));
	const Lines_T row { "name: /Project/Data/Ammo.csv#Rifle556" };
	EXPECT_EQ(Find(store, ByPath("/Project/Old/Ammo.csv#Rifle556")), row);
	EXPECT_EQ(Find(store, ByPath("/Project/Old/Ammo.csv#Rifle")), row);
	EXPECT_EQ(Find(store, ByPath("/Project/Old/Ammo.csv#Pistol")), Lines_T {});
	SArchiveRef keyed = ById(SAssetId { GuidOf("/Project/Old/Ammo.csv"), MakeRowId("Rifle") }, "/Project/Old/Ammo.csv");
	keyed.Row = FString("Rifle");
	EXPECT_EQ(Find(store, keyed), row);
}

TEST(ReferenceCandidatesTest, ForAnImageOfAModelThatLivesInItsOwnFileThatFileAlone)
{
	const reflect::SCoreTypeIds& types = reflect::core_types::Get();
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	SRecordUpsert& ship = Add(delta, kShipPath, types.Model);
	for (const FStringView label : { FStringView("image:hull"), FStringView("image:mast") })
	{
		ship.SubEntries.push_back(SSubEntryDecl { FString(label), 0u, types.Texture, ERecordFlags::None, {} });
	}
	SEdgeDecl file =
		MakePathEdge("/Project/Art/hull.png", EDepFlags::Build | EDepFlags::Path | EDepFlags::Declared, "images.0.uri");
	file.FromSub = MakeSubId("image:hull");
	ship.Edges.push_back(std::move(file));
	Add(delta, "/Project/Art/hull.png", types.Texture);
	Add(delta, "/Project/Other/hull.png", types.Texture);
	store.Commit(std::move(delta));

	const Lines_T image { "own file: /Project/Art/hull.png" };
	EXPECT_EQ(Find(store, ByPath("/Project/Art/Ship.gltf#image:hull")), image);
	EXPECT_EQ(Find(store, ById(SAssetId { GuidOf(kShipPath), MakeSubId("image:hull") })), image);
	EXPECT_EQ(Find(store, ByPath("/Project/Art/Ship.gltf#image:hull"), types.Texture), image);
	EXPECT_EQ(Find(store, ByPath("/Project/Art/Ship.gltf#image:mast")), Lines_T {})
		<< "embedded: it is what it leads to";
	// From a model that is gone the entry of another leads to its file as well.
	EXPECT_EQ(Find(store, ByPath("/Project/Old/Ship.gltf#image:hull")), (Lines_T { "name: /Project/Art/hull.png" }));
}
#endif
