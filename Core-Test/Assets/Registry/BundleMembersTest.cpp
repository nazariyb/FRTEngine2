// The bundle members of a primary asset (Assets/Registry/RegistryTables.h SBundleRow, §10.3): which reference field, in
// which bundle, names what. Gathering derives them from the edges a bundle holds; the store keeps them beside the edges, one
// per distinct (bundle, target), and drops and writes them again with their record. Invariants:
// - nested structs inherit the outer field's bundle, a field's own bundle wins, a reference without a bundle and a hard one
//   are no members, a table's row is a member by its row; bundle names compare under the fold and show the first spelling;
// - a record of a type that is not primary answers none, and an EditorOnly reference is none;
// - they survive a restart from the snapshot, a journal's replay, a compaction, an image adopted in bulk or replayed, and a
//   rename of their target (nothing of the referrer is analyzed again for it);
// - a type whose field moved to another bundle has its records gathered again, with no file saved;
// - a DEPS section of the layout before, or one whose bundle block is cut short, is dropped whole and never half read;
// - the catalog lists the shipped members of one bundle by id, a row as its table, and the ones it leaves out apart; and
//   DrainChanged names a record whose bundles alone changed.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <optional>
#include <vector>

#include "../Manager/ManagerTestTypes.h"
#include "../Rules/RulesTestUtils.h"
#include "../Snapshot/SnapshotTestUtils.h"
#include "AssetRegistryTestAccess.h"
#include "TestCommon.h"
#include "TestProcess.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Jobs/WorkerPool.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::snapshot_test;
using frt::test::manager::CManagerTestTypes;


// Two versions of one primary type: Badge moves from the bundle "UI" to "World", nothing else changes.
namespace frt::test::bundle_members
{
struct SKitOne
{
	assets::TSoftAssetRef<manager::SPart> Badge;
	assets::TSoftAssetRef<manager::SPart> Body;
};


struct SKitTwo
{
	assets::TSoftAssetRef<manager::SPart> Badge;
	assets::TSoftAssetRef<manager::SPart> Body;
};
}


// Fields whose names keys of the map may have (Parts), and a row of a table.
namespace frt::test::bundle_members
{
struct SSocketSkin
{
	assets::TSoftAssetRef<manager::SPart> Icon;
};


struct SSocket
{
	assets::TSoftAssetRef<manager::SPart> Icon;
	assets::TSoftAssetRef<manager::SPart> Mesh;
	SSocketSkin Skin;
};


struct SRack
{
	TStringMap<SSocket> Parts;
	std::optional<SSocketSkin> Cover;
};


struct SRackRow
{
	assets::TSoftAssetRef<manager::SPart> Icon;
	TArray<assets::TSoftAssetRef<manager::SPart>> Stickers;
	assets::TSoftAssetRef<manager::SPart> Manual;
};
}


FRT_DECLARE_TYPE(frt::test::bundle_members::SSocketSkin, "BundleTest.SocketSkin");
FRT_DECLARE_TYPE(frt::test::bundle_members::SSocket, "BundleTest.Socket");
FRT_DECLARE_TYPE(frt::test::bundle_members::SRack, "BundleTest.Rack");
FRT_DECLARE_TYPE(frt::test::bundle_members::SRackRow, "BundleTest.RackRow");

FRT_REFLECT_STRUCT(frt::test::bundle_members::SSocketSkin)
	FRT_FIELD(Icon)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::bundle_members::SSocket)
	FRT_FIELD(Icon, meta::Bundle("UI"))
	FRT_FIELD(Mesh, meta::Bundle("World"))
	FRT_FIELD(Skin, meta::Bundle("Voice"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::bundle_members::SRack, meta::Primary("TestRack"))
	FRT_FIELD(Parts)
	FRT_FIELD(Cover, meta::Bundle("Cover"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::bundle_members::SRackRow, meta::TableRow)
	FRT_FIELD(Icon, meta::Bundle("UI"))
	FRT_FIELD(Stickers, meta::Bundle("World"))
	FRT_FIELD(Manual)
FRT_REFLECT_END()


// Three versions of one primary type with no searchable field: its one reference in "UI", in "World", in no bundle.
namespace frt::test::bundle_members
{
template <uint32 Version>
struct TPlain
{
	assets::TSoftAssetRef<manager::SPart> Badge;
};


// The fourth: the field is gone, and nothing else gathers anything.
template <>
struct TPlain<4u>
{
	int32 Number = 0;
};
}


FRT_DECLARE_TYPE(frt::test::bundle_members::TPlain<1u>, "BundleTest.Plain");
FRT_DECLARE_TYPE(frt::test::bundle_members::TPlain<2u>, "BundleTest.Plain");
FRT_DECLARE_TYPE(frt::test::bundle_members::TPlain<3u>, "BundleTest.Plain");
FRT_DECLARE_TYPE(frt::test::bundle_members::TPlain<4u>, "BundleTest.Plain");

FRT_REFLECT_STRUCT(frt::test::bundle_members::TPlain<1u>, meta::Primary("TestPlain"))
	FRT_FIELD(Badge, meta::NotSearchable, meta::Bundle("UI"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::bundle_members::TPlain<2u>, meta::Primary("TestPlain"))
	FRT_FIELD(Badge, meta::NotSearchable, meta::Bundle("World"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::bundle_members::TPlain<3u>, meta::Primary("TestPlain"))
	FRT_FIELD(Badge, meta::NotSearchable)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::bundle_members::TPlain<4u>, meta::Primary("TestPlain"))
	FRT_FIELD(Number, meta::NotSearchable)
FRT_REFLECT_END()


FRT_DECLARE_TYPE(frt::test::bundle_members::SKitOne, "BundleTest.Kit");
FRT_DECLARE_TYPE(frt::test::bundle_members::SKitTwo, "BundleTest.Kit");

FRT_REFLECT_STRUCT(frt::test::bundle_members::SKitOne, meta::Primary("TestKit"))
	FRT_FIELD(Badge, meta::Bundle("UI"))
	FRT_FIELD(Body, meta::Bundle("World"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::bundle_members::SKitTwo, meta::Primary("TestKit"))
	FRT_FIELD(Badge, meta::Bundle("World"))
	FRT_FIELD(Body, meta::Bundle("World"))
FRT_REFLECT_END()


namespace
{
using frt::test::bundle_members::SKitOne;
using frt::test::bundle_members::SKitTwo;

constexpr FStringView RiflePath = "/Project/Weapons/Rifle.frt";

// "<bundle> <field> -> <what it names>", sorted.
std::vector<FString> Members (const CRegistryView& View, FStringView Path)
{
	std::vector<FString> members;
	View.ForEachBundleMember(FindRecord(View, Path), [&] (const SBundleMemberView& Member)
	{
		SAssetData target;
		const bool bTarget = Member.To.IsValid() && View.GetRecord(Member.To, target);
		members.push_back(FString::Format(
			"{} {} -> {}", Member.Bundle, Member.FieldPath,
			bTarget ? target.MountPath.View() : FStringView("nothing")));
	});
	std::sort(members.begin(), members.end());
	return members;
}

SGuid GuidOf (FStringView Path)
{
	return MakeProvisionalGuid(Path);
}

SEdgeDecl MakeSoft (FStringView Target, FStringView Field, uint64 Sub = 0u)
{
	SEdgeDecl edge;
	edge.Target = SAssetId { GuidOf(Target), Sub };
	edge.TargetPath = FString(Target);
	edge.Flags = EDepFlags::Bundle | EDepFlags::Declared | (Sub != 0u ? EDepFlags::Row : EDepFlags {});
	edge.FieldPath = FString(Field);
	return edge;
}

void AddAsset (SRegistryDelta& Delta, FStringView Path, reflect::TypeId Type, std::vector<SEdgeDecl> Edges = {})
{
	Delta.FileUpserts.push_back(MakeStatFile(Path, 100u, static_cast<uint32>(Delta.FileUpserts.size())));
	SRecordUpsert record = MakeRecord(Path, Type, "Document");
	record.Edges = std::move(Edges);
	SetBundleDecls(record);
	Delta.RecordUpserts.push_back(std::move(record));
}

// The parts, a table with one row and the rifle of every store test, whose members are RifleMembers.
SRegistryDelta MakeArms (const CManagerTestTypes& Types)
{
	SRegistryDelta delta = MakeMountsDelta();
	for (const FStringView part : { "Icon", "Mesh", "Decal", "Reticle", "Sticker", "Manual" })
	{
		AddAsset(delta, FString::Format("/Project/Parts/{}.frt", part), Types.Part);
	}
	AddAsset(delta, "/Project/Data/Ammo.frt", reflect::core_types::Get().DataTable);
	delta.RecordUpserts.back().RowType = Types.AmmoRow;
	delta.RecordUpserts.back().SubEntries.push_back(
		SSubEntryDecl { "9mm", MakeRowId("9mm"), Types.AmmoRow, ERecordFlags::None, {} });
	SEdgeDecl manual = MakeSoft("/Project/Parts/Manual.frt", "Manual");
	manual.Flags = EDepFlags::Declared;
	AddAsset(
		delta, RiflePath, Types.Weapon,
		{
			MakeSoft("/Project/Parts/Icon.frt", "Icon"), MakeSoft("/Project/Parts/Mesh.frt", "Mesh"),
			MakeSoft("/Project/Parts/Decal.frt", "Skin.Decal"), MakeSoft("/Project/Parts/Reticle.frt", "Skin.Reticle"),
			MakeSoft("/Project/Parts/Sticker.frt", "Skin.Stickers.0"),
			MakeSoft("/Project/Data/Ammo.frt", "Ammo", MakeRowId("9mm")), manual
		});
	return delta;
}

const std::vector<FString> RifleMembers {
	"UI Icon -> /Project/Parts/Icon.frt",
	"UI Skin.Reticle -> /Project/Parts/Reticle.frt",
	"World Ammo -> /Project/Data/Ammo.frt#9mm",
	"World Mesh -> /Project/Parts/Mesh.frt",
	"World Skin.Decal -> /Project/Parts/Decal.frt",
	"World Skin.Stickers.0 -> /Project/Parts/Sticker.frt",
};

SAssetRegistryDesc MakeWriter (const test::rules::CRulesTree& Tree, jobs::CWorkerPool& Pool)
{
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
	desc.Pool = &Pool;
	desc.bWriter = true;
	return desc;
}

bool Settle (jobs::CWorkerPool& Pool, CAssetRegistry& Registry)
{
	return test::WaitUntil([&]
	{
		Pool.PumpCompletions();
		Registry.Pump();
		return Registry.IsIdle();
	}, std::chrono::seconds(60));
}
}


// ---------------- What a member is ----------------

TEST(BundleMembersTest, AMemberIsAReferenceInItsFieldsBundleAndARowIsOneByItsRow)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CRegistryStore store;
	store.Commit(MakeArms(types));
	const CRegistryView& view = store.Live();
	EXPECT_EQ(Members(view, RiflePath), RifleMembers);
	EXPECT_TRUE(Members(view, "/Project/Parts/Icon.frt").empty());
	const FString dump = Dump(view);
	EXPECT_TRUE(dump.Contains(" field=Icon bundle=UI Resolved\n")) << dump.CStr();
	EXPECT_TRUE(dump.Contains(" field=Skin.Stickers.0 bundle=World Resolved\n")) << dump.CStr();
	EXPECT_TRUE(dump.Contains(" field=Manual Resolved\n")) << dump.CStr();

	// Written again with other references: the old rows are gone, and one target in two bundles is a member of each.
	SRegistryDelta again;
	AddAsset(
		again, RiflePath, types.Weapon,
		{
			MakeSoft("/Project/Parts/Icon.frt", "Icon"), MakeSoft("/Project/Parts/Icon.frt", "Mesh"),
			MakeSoft("/Project/Parts/Icon.frt", "Skin.Decal"), MakeSoft("/Project/Parts/Gone.frt", "Skin.Reticle")
		});
	store.Commit(std::move(again));
	EXPECT_EQ(
		Members(store.Live(), RiflePath),
		(std::vector<FString> {
			"UI Icon -> /Project/Parts/Icon.frt", "UI Skin.Reticle -> nothing", "World Mesh -> /Project/Parts/Icon.frt"
		}))
		<< "one row per bundle and target, under the first field that names it";
}

TEST(BundleMembersTest, AnEditorOnlyReferenceAndATypeThatIsNotPrimaryHaveNoMembers)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	SRecordUpsert record = MakeRecord(RiflePath, types.Weapon, "Document");
	record.Edges = { MakeSoft("/Project/Parts/Icon.frt", "Icon"), MakeSoft("/Project/Parts/Mesh.frt", "Mesh") };
	record.Edges[1].Flags |= EDepFlags::EditorOnly;
	SetBundleDecls(record);
	ASSERT_EQ(record.Bundles.size(), 1u);
	EXPECT_EQ(record.Bundles[0].Bundle, "UI");
	EXPECT_EQ(record.Bundles[0].FieldPath, "Icon");
	EXPECT_EQ(record.Bundles[0].Edge, 0u);

	// The skin declares a bundle, but only a primary asset has any (§10.3).
	CRegistryStore store;
	SRegistryDelta delta = MakeMountsDelta();
	AddAsset(delta, "/Project/Parts/Icon.frt", types.Part);
	AddAsset(delta, "/Project/Parts/Plain.frt", types.Part, { MakeSoft("/Project/Parts/Icon.frt", "Weight") });
	delta.RecordUpserts.back().Bundles = { SBundleDecl { "UI", "Weight", 0u } };
	store.Commit(std::move(delta));
	EXPECT_TRUE(Members(store.Live(), "/Project/Parts/Plain.frt").empty());
}

/**
 * A key is never taken for a field: a map's key may be the name of a field of its struct, or hold dots, and so may a row's.
 * What the path spells decides the reference, so each member has the bundle of its own field, from a document as it is
 * gathered and from the snapshot, and the reference tag of a row whose key has a dot is there too.
 */
TEST(BundleMembersTest, AKeyThatReadsLikeAFieldOrHoldsADotLeavesEachMemberInItsFieldsBundle)
{
	FRT_TEST_MEMORY_POOL();
	using namespace frt::test::bundle_members;
	const test::CScopedTestTypes types {
		test::TypeDescOf<test::manager::SPart>(), test::TypeDescOf<SRack>(), test::TypeDescOf<SRackRow>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const reflect::STypeInfo* rack = reflect::CTypeRegistry::Get().Get(test::CScopedTestTypes::Find<SRack>());
	const reflect::TypeId row = test::CScopedTestTypes::Find<SRackRow>();
	const auto bundleOf = [&] (FStringView Path)
	{
		const reflect::SReferenceInfo* reference = FindReferenceField(*rack, Path);
		return reference != nullptr ? FString::Format("{} {}", reference->Path, reference->Bundle) : FString("none");
	};
	EXPECT_EQ(bundleOf("Parts.Left.Icon"), "Parts.Icon UI");
	EXPECT_EQ(bundleOf("Parts.Icon.Mesh"), "Parts.Mesh World") << "the key Icon";
	EXPECT_EQ(bundleOf("Parts.Skin.Icon"), "Parts.Icon UI") << "the key Skin";
	EXPECT_EQ(bundleOf("Parts.Skin.Skin.Icon"), "Parts.Skin.Icon Voice");
	EXPECT_EQ(bundleOf("Parts.Left.Mesh.Icon"), "Parts.Icon UI") << "the key Left.Mesh";
	EXPECT_EQ(bundleOf("Cover.Icon"), "Cover.Icon Cover");
	EXPECT_EQ(bundleOf("Cover.Mesh"), "none");
	EXPECT_EQ(FindReferenceField(*reflect::CTypeRegistry::Get().Get(row), "Stickers.0")->Path, "Stickers");

	const test::rules::CRulesTree tree("Ключі як поля");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	for (const FStringView part : { "A", "B", "C", "D" })
	{
		tree.WriteProjectContent(FString::Format("Parts/{}.frt", part).View(), "$type: ManagerTest.Part\n");
	}
	tree.WriteProjectContent(
		"Racks/Wall.frt",
		"$type: BundleTest.Rack\nParts:\n  Icon: { Mesh: /Project/Parts/A.frt }\n"
		"  Skin: { Icon: /Project/Parts/B.frt }\n  Left.Mesh: { Skin: { Icon: /Project/Parts/C.frt } }\nCover: { Icon: /Project/Parts/D.frt }\n");
	tree.WriteProjectContent(
		"Data/Racks.frt",
		"$type: frt.DataTable\n$rowType: BundleTest.RackRow\nDefaults:\n  Icon: /Project/Parts/A.frt\nRows:\n"
		"  Cal.50:\n    Stickers: [ /Project/Parts/B.frt, /Project/Parts/C.frt ]\n    Manual: /Project/Parts/A.frt\n"
		"  Plain:\n    Icon: /Project/Parts/D.frt\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	for (const bool bCold : { true, false })
	{
		SCOPED_TRACE(bCold ? "a cold start" : "from the snapshot");
		CAssetRegistry registry(MakeWriter(tree, pool));
		registry.Start();
		ASSERT_TRUE(registry.WaitUntilSettled(60.0));
		EXPECT_EQ(registry.GetCounters().Analyzed, bCold ? 6u : 0u);
		const CRegistryView& view = registry.Live();
		EXPECT_EQ(
			Members(view, "/Project/Racks/Wall.frt"),
			(std::vector<FString> {
				"Cover Cover.Icon -> /Project/Parts/D.frt", "UI Parts.Skin.Icon -> /Project/Parts/B.frt",
				"Voice Parts.Left.Mesh.Skin.Icon -> /Project/Parts/C.frt",
				"World Parts.Icon.Mesh -> /Project/Parts/A.frt"
			}));
		EXPECT_EQ(
			Members(view, "/Project/Data/Racks.frt"),
			(std::vector<FString> {
				"UI Rows.Cal.50.Icon -> /Project/Parts/A.frt", "UI Rows.Plain.Icon -> /Project/Parts/D.frt",
				"World Rows.Cal.50.Stickers.0 -> /Project/Parts/B.frt",
				"World Rows.Cal.50.Stickers.1 -> /Project/Parts/C.frt"
			}))
			<< "what the rows name, each in its row field's bundle";
		const std::optional<SRecordId> caliber = view.FindRow(FindRecord(view, "/Project/Data/Racks.frt"), "Cal.50");
		STagValue icon;
		ASSERT_TRUE(caliber.has_value());
		EXPECT_TRUE(view.GetTag(*caliber, "Icon", icon)) << "a text reference's tag follows its edge";
		EXPECT_EQ(icon.Bits, MakeAssetId64(SAssetId { GuidOf("/Project/Parts/A.frt"), 0u }).Value);
		registry.ShutDown();
	}
}

/**
 * A member names an edge that a bundle holds, whoever wrote it: a delta that lists another edge of the record - a plain
 * reference, or an EditorOnly one, or one the store dropped because no sub-entry of the record has it - gives no member for
 * it, and a journal that does is damaged. A target that a plain reference names first and a bundle's names after it stays a
 * member through an image, a snapshot's and a journal's writer.
 */
TEST(BundleMembersTest, OnlyAnEdgeThatABundleHoldsMakesAMember)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	const auto makeRifle = [&]
	{
		SRegistryDelta delta = MakeMountsDelta();
		AddAsset(delta, "/Project/Parts/Icon.frt", types.Part);
		AddAsset(delta, "/Project/Parts/Mesh.frt", types.Part);
		SEdgeDecl manual = MakeSoft("/Project/Parts/Icon.frt", "Manual");
		manual.Flags = EDepFlags::Declared;
		SEdgeDecl editor = MakeSoft("/Project/Parts/Mesh.frt", "Mesh");
		editor.Flags |= EDepFlags::EditorOnly;
		AddAsset(delta, RiflePath, types.Weapon, { manual, MakeSoft("/Project/Parts/Icon.frt", "Icon"), editor });
		return delta;
	};
	const std::vector<FString> onlyIcon { "UI Icon -> /Project/Parts/Icon.frt" };
	CRegistryStore store;
	store.Commit(makeRifle());
	EXPECT_EQ(Members(store.Live(), RiflePath), onlyIcon);
	const FString dump = Dump(store.Live());

	// The two writers of what the store holds: the edge they name is the bundle's, not the first to the target.
	const SRecordUpsert again = MakeRecordUpsertFromView(store.Live(), FindRecord(store.Live(), RiflePath));
	ASSERT_EQ(again.Bundles.size(), 1u);
	EXPECT_EQ(again.Bundles[0].Edge, 1u);
	const SRegistryImage image = store.Live().ExportImage({});
	ASSERT_EQ(image.Bundles.size(), 1u);
	EXPECT_EQ(image.Bundles[0].Edge, 1u);
	SRegistryImage copy = image;
	CRegistryStore bulk;
	bulk.AdoptImage(std::move(copy), 5u);
	EXPECT_FALSE(bulk.GetLastCommitStats().bReplayedImage);
	EXPECT_EQ(Dump(bulk.Live()), dump);

	// Edge 0 is the plain reference, edge 2 the EditorOnly one.
	for (const uint32 edge : { 0u, 2u })
	{
		SCOPED_TRACE(edge);
		SRegistryDelta wrong = makeRifle();
		wrong.RecordUpserts.back().Bundles[0].Edge = edge;
		std::vector<uint8> bytes;
		EncodeRegistryDelta(wrong, bytes);
		EXPECT_FALSE(DecodeRegistryDelta(bytes).has_value());
		CRegistryStore committed;
		committed.Commit(std::move(wrong));
		EXPECT_TRUE(Members(committed.Live(), RiflePath).empty());
		SRegistryImage damaged = image;
		damaged.Bundles[0].Edge = edge;
		CRegistryStore adopted;
		adopted.AdoptImage(std::move(damaged), 5u);
		EXPECT_TRUE(adopted.GetLastCommitStats().bReplayedImage) << "the replay reports it";
		EXPECT_TRUE(Members(adopted.Live(), RiflePath).empty());
	}

	// An edge from a row the record does not have is dropped, and its member with it, though another record names the target.
	SRegistryDelta stray;
	SEdgeDecl gone = MakeSoft("/Project/Parts/Mesh.frt", "Rows.Gone.Icon");
	gone.FromSub = MakeRowId("Gone");
	AddAsset(stray, RiflePath, types.Weapon, { gone });
	stray.RecordUpserts.back().Bundles = { SBundleDecl { "UI", "Rows.Gone.Icon", 0u } };
	store.Commit(std::move(stray));
	EXPECT_TRUE(Members(store.Live(), RiflePath).empty());
}

// ---------------- What they survive ----------------

TEST(BundleMembersTest, AJournalsReplayAnImageACompactionAndARenamedTargetKeepTheMembers)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	const SRegistryDelta content = MakeArms(types);
	CRegistryStore store;
	store.Commit(SRegistryDelta(content));
	const FString dump = Dump(store.Live());

	std::vector<uint8> bytes;
	EncodeRegistryDelta(content, bytes);
	std::optional<SRegistryDelta> decoded = DecodeRegistryDelta(bytes);
	ASSERT_TRUE(decoded.has_value());
	CRegistryStore replayed;
	replayed.Commit(std::move(*decoded));
	EXPECT_EQ(Members(replayed.Live(), RiflePath), RifleMembers) << "the journal";
	EXPECT_EQ(Dump(replayed.Live()), dump);

	CRegistryStore bulk;
	bulk.AdoptImage(store.Live().ExportImage({}), 5u);
	EXPECT_FALSE(bulk.GetLastCommitStats().bReplayedImage);
	EXPECT_EQ(Members(bulk.Live(), RiflePath), RifleMembers) << "a bulk adoption";
	CRegistryStore byDelta;
	byDelta.Commit(MakeMountsDelta());
	byDelta.AdoptImage(store.Live().ExportImage({}), 5u);
	EXPECT_TRUE(byDelta.GetLastCommitStats().bReplayedImage);
	EXPECT_EQ(Members(byDelta.Live(), RiflePath), RifleMembers) << "a replayed image";
	EXPECT_EQ(Dump(byDelta.Live()), Dump(bulk.Live()));

	// The target moves (another path, the same GUID): the member follows its edge, with no upsert of the rifle.
	SRegistryDelta move;
	move.FileRemoves = { "/Project/Parts/Icon.frt" };
	AddAsset(move, "/Project/Parts/Badge.frt", types.Part);
	move.RecordUpserts.back().Guid = GuidOf("/Project/Parts/Icon.frt");
	store.Commit(std::move(move));
	std::vector<FString> renamed = RifleMembers;
	renamed[0] = "UI Icon -> /Project/Parts/Badge.frt";
	EXPECT_EQ(Members(store.Live(), RiflePath), renamed);

	// Lists that later upserts replaced go in a compaction; the live one stays.
	const uint32 rows = GetTables(store.Live()).Bundles.Size();
	for (uint32 i = 0u; i < 4u; ++i)
	{
		SRegistryDelta again;
		AddAsset(
			again, RiflePath, types.Weapon, { MakeSoft("/Project/Parts/Icon.frt", i % 2u == 0u ? "Mesh" : "Icon") });
		store.Commit(std::move(again));
	}
	const std::vector<FString> before = Members(store.Live(), RiflePath);
	ASSERT_EQ(before, std::vector<FString> { "UI Icon -> /Project/Parts/Badge.frt" });
	EXPECT_GT(GetTables(store.Live()).Bundles.Size(), rows);
	store.CompactTables();
	EXPECT_EQ(Members(store.Live(), RiflePath), before);
	EXPECT_EQ(GetTables(store.Live()).Bundles.Size(), 1u);
}

TEST(BundleMembersTest, ARestartKeepsADocumentsMembersAndAFieldInAnotherBundleGathersItsDocumentsAgain)
{
	FRT_TEST_MEMORY_POOL();
	const test::rules::CRulesTree tree("Набори 组");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Parts/Star.frt", "$type: ManagerTest.Part\nWeight: 3\n");
	tree.WriteProjectContent("Parts/Hull.frt", "$type: ManagerTest.Part\n");
	tree.WriteProjectContent(
		"Kits/Basic.frt", "$type: BundleTest.Kit\nBadge: /Project/Parts/Star.frt\nBody: /Project/Parts/Hull.frt\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	const std::vector<FString> first { "UI Badge -> /Project/Parts/Star.frt", "World Body -> /Project/Parts/Hull.frt" };

	const auto start = [&] (const reflect::STypeDesc* Kit, uint64 ExpectedAnalyzed)
	{
		const test::CScopedTestTypes types { test::TypeDescOf<test::manager::SPart>(), Kit };
		EXPECT_TRUE(types.IsRegistered());
		CAssetRegistry registry(MakeWriter(tree, pool));
		registry.Start();
		EXPECT_TRUE(registry.WaitForInitialScan(60.0));
		EXPECT_TRUE(Settle(pool, registry));
		EXPECT_EQ(registry.GetCounters().Analyzed, ExpectedAnalyzed);
		const std::vector<FString> members = Members(registry.Live(), "/Project/Kits/Basic.frt");
		registry.ShutDown();
		return members;
	};
	EXPECT_EQ(start(test::TypeDescOf<SKitOne>(), 3u), first) << "a cold start";
	EXPECT_EQ(start(test::TypeDescOf<SKitOne>(), 0u), first) << "from the snapshot: nothing is analyzed";
	EXPECT_EQ(
		start(test::TypeDescOf<SKitTwo>(), 1u),
		(std::vector<FString> { "World Badge -> /Project/Parts/Star.frt", "World Body -> /Project/Parts/Hull.frt" }))
		<< "the kit alone is analyzed again, with no file saved";
}

/**
 * A type whose fields make no search key has nothing in its tag table, but its records still hold what its fields declare: a
 * reference that moved to another bundle, or left the last one, while the engine was not running has its documents gathered
 * again at the next start, also when a process without the type wrote the snapshot between.
 */
TEST(BundleMembersTest, ATypeWithoutASearchKeyGathersItsDocumentsAgainWhenABundleOfItMoves)
{
	FRT_TEST_MEMORY_POOL();
	using frt::test::bundle_members::TPlain;
	const test::rules::CRulesTree tree("Без ключів");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Parts/Star.frt", "$type: ManagerTest.Part\nWeight: 3\n");
	tree.WriteProjectContent("Plain/One.frt", "$type: BundleTest.Plain\nBadge: /Project/Parts/Star.frt\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	const auto start = [&] (const reflect::STypeDesc* Plain, uint64 ExpectedAnalyzed)
	{
		std::optional<test::CScopedTestTypes> types;
		if (Plain != nullptr)
		{
			types.emplace(
				std::initializer_list<const reflect::STypeDesc*> { test::TypeDescOf<test::manager::SPart>(), Plain });
			EXPECT_TRUE(GetTagKeys(test::CScopedTestTypes::Find<TPlain<1u>>()).empty()) << "or the case is another one";
		}
		else
		{
			types.emplace(
				std::initializer_list<const reflect::STypeDesc*> { test::TypeDescOf<test::manager::SPart>() });
		}
		CAssetRegistry registry(MakeWriter(tree, pool));
		registry.Start();
		EXPECT_TRUE(registry.WaitUntilSettled(60.0));
		EXPECT_TRUE(Settle(pool, registry));
		EXPECT_EQ(registry.GetCounters().Analyzed, ExpectedAnalyzed);
		const std::vector<FString> members = Members(registry.Live(), "/Project/Plain/One.frt");
		registry.ShutDown();
		return members;
	};
	const std::vector<FString> inUi { "UI Badge -> /Project/Parts/Star.frt" };
	const std::vector<FString> inWorld { "World Badge -> /Project/Parts/Star.frt" };
	EXPECT_EQ(start(test::TypeDescOf<TPlain<1u>>(), 2u), inUi) << "a cold start";
	EXPECT_EQ(start(test::TypeDescOf<TPlain<1u>>(), 0u), inUi) << "from the snapshot: nothing is analyzed";
	EXPECT_EQ(start(test::TypeDescOf<TPlain<2u>>(), 1u), inWorld) << "the bundle moved";
	EXPECT_EQ(start(test::TypeDescOf<TPlain<3u>>(), 1u), std::vector<FString>()) << "the last bundle went";
	EXPECT_EQ(start(test::TypeDescOf<TPlain<1u>>(), 1u), inUi);
	(void)start(nullptr, 0u);
	EXPECT_EQ(start(test::TypeDescOf<TPlain<1u>>(), 0u), inUi)
		<< "a process without the type kept what it was gathered under";
	(void)start(nullptr, 0u);
	EXPECT_EQ(start(test::TypeDescOf<TPlain<2u>>(), 1u), inWorld) << "and here it is another one";
	EXPECT_EQ(start(test::TypeDescOf<TPlain<4u>>(), 1u), std::vector<FString>())
		<< "the field went: its edge must go too";
	EXPECT_EQ(start(test::TypeDescOf<TPlain<4u>>(), 0u), std::vector<FString>()) << "and nothing is left to compare";
	EXPECT_EQ(start(test::TypeDescOf<TPlain<1u>>(), 1u), inUi);
	(void)start(nullptr, 0u);
	EXPECT_EQ(start(test::TypeDescOf<TPlain<4u>>(), 1u), std::vector<FString>())
		<< "also after a process that lacked the type";
}

/**
 * The same for records loaded before their type registered (a module loaded after the snapshots): they wait with the hash
 * they were gathered under, and bind only when the type's is that one, whatever the type gathers now.
 */
TEST_F(SnapshotTest, ARecordThatWaitedForATypeWithoutSearchKeysBindsUnderTheSchemaItWasGatheredWithOnly)
{
	FRT_TEST_MEMORY_POOL();
	using frt::test::bundle_members::TPlain;
	const reflect::STypeDesc* const versions[] = {
		test::TypeDescOf<TPlain<1u>>(), test::TypeDescOf<TPlain<2u>>(), test::TypeDescOf<TPlain<4u>>()
	};
	constexpr FStringView Path = "/Project/Plain/One.frt";
	for (uint32 written = 0u; written < 3u; ++written)
	{
		const std::filesystem::path path = Dir / FString::Format("Plain{}.snapshot", written).ToPath();
		const SGuid projectId = SGuid::NewRandom();
		{
			const test::CScopedTestTypes types { test::TypeDescOf<test::manager::SPart>(), versions[written] };
			SRegistryDelta delta = MakeMountsDelta();
			AddAsset(delta, "/Project/Parts/Star.frt", test::CScopedTestTypes::Find<test::manager::SPart>());
			std::vector<SEdgeDecl> edges;
			if (written != 2u)
			{
				edges.push_back(MakeSoft("/Project/Parts/Star.frt", "Badge"));
			}
			AddAsset(delta, Path, test::CScopedTestTypes::Find<TPlain<1u>>(), std::move(edges));
			CRegistryStore store;
			store.Commit(std::move(delta));
			ASSERT_TRUE(WriteSnapshot(store.Live(), {}, path, projectId, 0u));
		}
		for (uint32 now = 0u; now < 3u; ++now)
		{
			SCOPED_TRACE(FString::Format("written with {}, bound to {}", written, now).CStr());
			const SSnapshotSource sources[] = { SSnapshotSource { path, projectId } };
			CRegistryStore loaded;
			ASSERT_TRUE(LoadSnapshots(loaded, sources).AnyLoaded());
			const test::CScopedTestTypes types { test::TypeDescOf<test::manager::SPart>(), versions[now] };
			const SStoreTypeRefresh refresh = loaded.RefreshAllTypeTables();
			// Written without a field that gathers, its snapshot has no hash: a type that gathers something gathers it.
			EXPECT_EQ(
				std::count(refresh.StaleFiles.begin(), refresh.StaleFiles.end(), FString(Path)),
				written == now ? 0 : 1);
			if (written == now)
			{
				EXPECT_EQ(
					Members(loaded.Live(), Path),
					now == 2u
						? std::vector<FString>()
						: std::vector<FString> {
							FString::Format("{} Badge -> /Project/Parts/Star.frt", now == 0u ? "UI" : "World")
						});
			}
		}
	}
}

// A DEPS section of the layout before this one (which had no bundle block), one cut short inside its bundle block and one
// whose block names an edge its record does not have: each is dropped whole, said in the file's line, and its records are
// analyzed again. A field path and a bundle that were half read would name the wrong member.
TEST_F(SnapshotTest, ADepsSectionWithoutAWholeBundleBlockIsDroppedAndItsRecordsAreAnalyzedAgain)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CRegistryStore store;
	store.Commit(MakeArms(types));
	const std::filesystem::path path = Dir / "AssetRegistry.snapshot";
	const SGuid projectId = SGuid::NewRandom();
	ASSERT_TRUE(WriteSnapshot(store.Live(), {}, path, projectId, 0u));
	const std::vector<uint8> written = ReadBytes(path);

	enum class EDamage
	{
		None,
		OlderLayout,
		CutShort,
		NoSuchEdge,
		NoBundleEdge
	};
	for (const EDamage damage :
		{ EDamage::None, EDamage::OlderLayout, EDamage::CutShort, EDamage::NoSuchEdge, EDamage::NoBundleEdge })
	{
		SCOPED_TRACE(static_cast<int>(damage));
		std::vector<uint8> bytes = written;
		const uint64 count = binary::ReadLittleEndianAt(bytes, 12u, 4u);
		bool bFound = false;
		for (uint64 i = 0u; i < count; ++i)
		{
			const size_t entry = SnapshotHeaderBytes + static_cast<size_t>(i) * SnapshotSectionEntryBytes;
			if (static_cast<ESnapshotSection>(binary::ReadLittleEndianAt(bytes, entry, 4u)) != ESnapshotSection::Deps)
			{
				continue;
			}
			bFound = true;
			ASSERT_EQ(binary::ReadLittleEndianAt(bytes, entry + 4u, 4u), 6u);
			const size_t offset = static_cast<size_t>(binary::ReadLittleEndianAt(bytes, entry + 8u, 8u));
			size_t size = static_cast<size_t>(binary::ReadLittleEndianAt(bytes, entry + 16u, 8u));
			if (damage == EDamage::OlderLayout)
			{
				binary::WriteLittleEndianAt(bytes, entry + 4u, 5u, 4u);
			}
			else if (damage == EDamage::CutShort)
			{
				--size;
				binary::WriteLittleEndianAt(bytes, entry + 16u, size, 8u);
			}
			else if (damage == EDamage::NoSuchEdge)
			{
				bytes[offset + size - 1u] = 0x7Fu;   // the last member's edge, the section's last byte
			}
			else if (damage == EDamage::NoBundleEdge)
			{
				bytes[offset + size - 1u] = 6u;   // the rifle's Manual, which no bundle holds
			}
			// The checksum is right: what refuses the section is what it holds.
			binary::WriteLittleEndianAt(
				bytes, entry + 24u, hash::Xxh3_64(std::span<const uint8>(bytes).subspan(offset, size)), 8u);
		}
		ASSERT_TRUE(bFound);
		WriteBytes(path, bytes);

		const SSnapshotSource sources[] = { SSnapshotSource { path, projectId } };
		CRegistryStore loaded;
		const SSnapshotLoadResult result = LoadSnapshots(loaded, sources);
		ASSERT_EQ(result.Files.size(), 1u);
		EXPECT_TRUE(result.AnyLoaded());
		const bool bWhole = damage == EDamage::None;
		EXPECT_EQ(HasDropped(result.Files[0], ESnapshotSection::Deps), !bWhole) << result.Files[0].Message.CStr();
		EXPECT_EQ(result.Files[0].Message.View().Contains("DEPS"), !bWhole) << result.Files[0].Message.CStr();
		EXPECT_EQ(Members(loaded.Live(), RiflePath), bWhole ? RifleMembers : std::vector<FString>());
		EXPECT_EQ(HasAnyFlags(GetData(loaded.Live(), RiflePath).Flags, ERecordFlags::StaleTags), !bWhole);
		if (bWhole)
		{
			EXPECT_EQ(Dump(loaded.Live()), Dump(store.Live()));
		}
	}
}

/**
 * A record whose step was still to run is stored stale, and the journal's copy of the step's result completes it. When the
 * snapshot lost some of what Analyze gave the record (here its DEPS, so its edges and members), the result completes
 * nothing: the record stays stale, or nothing would ever gather its edges again from a file that did not change.
 */
TEST_F(SnapshotTest, AStepsResultInTheJournalDoesNotCompleteARecordWhoseEdgesTheSnapshotLost)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	SRegistryDelta arms = MakeArms(types);
	for (SRecordUpsert& record : arms.RecordUpserts)
	{
		record.AnalyzeStamp = 0x77u;
	}
	arms.RecordUpserts.back().Flags |= ERecordFlags::TagsPending;
	CRegistryStore store;
	store.Commit(std::move(arms));
	const std::filesystem::path path = Dir / "AssetRegistry.snapshot";
	const SGuid projectId = SGuid::NewRandom();
	ASSERT_TRUE(WriteSnapshot(store.Live(), {}, path, projectId, 0u));
	{
		SRegistryDelta step;
		SComputedTagsSet& computed = step.ComputedTags.emplace_back();
		computed.FileMountPath = FString(RiflePath);
		computed.Type = types.Weapon;
		computed.Tags = { STagDecl { "DPS", STagValue::FromDouble(20.0) } };
		CRegistryJournal journal;
		FString error;
		ASSERT_TRUE(journal.Open(GetJournalPath(path), projectId, store.GetRevision(), {}, &error)) << error.CStr();
		ASSERT_TRUE(journal.Append(step, store.GetRevision() + 1u));
		journal.Close();
	}
	const std::vector<uint8> written = ReadBytes(path);
	for (const bool bLost : { false, true })
	{
		SCOPED_TRACE(bLost ? "DEPS lost" : "whole");
		std::vector<uint8> bytes = written;
		const uint64 count = binary::ReadLittleEndianAt(bytes, 12u, 4u);
		for (uint64 i = 0u; i < count && bLost; ++i)
		{
			const size_t entry = SnapshotHeaderBytes + static_cast<size_t>(i) * SnapshotSectionEntryBytes;
			if (static_cast<ESnapshotSection>(binary::ReadLittleEndianAt(bytes, entry, 4u)) == ESnapshotSection::Deps)
			{
				binary::WriteLittleEndianAt(bytes, entry + 24u, 1u, 8u);   // its checksum is another one
			}
		}
		WriteBytes(path, bytes);
		const SSnapshotSource sources[] = { SSnapshotSource { path, projectId } };
		CRegistryStore loaded;
		const SSnapshotLoadResult result = LoadSnapshots(loaded, sources);
		ASSERT_TRUE(result.AnyLoaded());
		ASSERT_TRUE(result.Files[0].bJournalUsed) << result.Files[0].JournalMessage.CStr();
		EXPECT_EQ(HasDropped(result.Files[0], ESnapshotSection::Deps), bLost);
		EXPECT_EQ(HasAnyFlags(GetData(loaded.Live(), RiflePath).Flags, ERecordFlags::StaleTags), bLost);
		EXPECT_EQ(Members(loaded.Live(), RiflePath), bLost ? std::vector<FString>() : RifleMembers);
	}
}

// ---------------- The catalog ----------------


namespace
{
std::vector<SAssetId64> BundleOf (const ICatalog& Catalog, FStringView Path, FStringView Bundle, bool bExpected = true)
{
	std::vector<SAssetId64> members;
	EXPECT_EQ(
		Catalog.ForEachBundleMember(
			MakeAssetId64(SAssetId { GuidOf(Path), 0u }), Bundle,
			[&] (SAssetId64 Member) { members.push_back(Member); }),
		bExpected)
		<< FString(Bundle).CStr();
	return members;
}

std::vector<SAssetId64> OmittedOf (const ICatalog& Catalog, FStringView Path, FStringView Bundle)
{
	std::vector<SAssetId64> members;
	Catalog.ForEachOmittedBundleMember(
		MakeAssetId64(SAssetId { GuidOf(Path), 0u }), Bundle, [&] (SAssetId64 Member) { members.push_back(Member); });
	return members;
}

std::vector<SAssetId64> IdsOf (std::initializer_list<FStringView> Paths)
{
	std::vector<SAssetId64> ids;
	for (const FStringView path : Paths)
	{
		ids.push_back(MakeAssetId64(SAssetId { GuidOf(path), 0u }));
	}
	std::sort(ids.begin(), ids.end(), [] (SAssetId64 A, SAssetId64 B) { return A.Value < B.Value; });
	return ids;
}
}


// A bundle that names a sub-asset loads that sub-asset. Once its file has none of that id, the member finds nothing - not
// the file's main asset - and the catalog names it among those a request leaves out. A row that is gone still loads its table.
TEST(BundleMembersTest, AMemberWhoseSubAssetIsGoneFindsNothingAndIsNamedAsLeftOut)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Підресурс зник");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(desc);
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	const CRegistryCatalog catalog(registry);
	constexpr FStringView Hero = "/Project/Hero.gltf";
	const uint64 body = MakeSubId(FlatMeshLabel);   // the mesh a model's package has
	const auto commit = [&] (bool bBody, bool bRow)
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(MakeStatFile(Hero, 100u, bBody ? 1u : 2u));
		SRecordUpsert hero = MakeRecord(Hero, reflect::core_types::Get().Model, "Model.Gltf");
		if (bBody)
		{
			hero.SubEntries.push_back(SSubEntryDecl {
				FString(FlatMeshLabel), body, reflect::core_types::Get().Mesh, ERecordFlags::None, {}
			});
		}
		delta.RecordUpserts.push_back(std::move(hero));
		AddAsset(delta, "/Project/Data/Ammo.frt", reflect::core_types::Get().DataTable);
		delta.RecordUpserts.back().RowType = types.AmmoRow;
		if (bRow)
		{
			delta.RecordUpserts.back().SubEntries.push_back(
				SSubEntryDecl { "9mm", MakeRowId("9mm"), types.AmmoRow, ERecordFlags::None, {} });
		}
		SEdgeDecl byId = MakeSoft(Hero, "Icon", body);
		byId.Flags &= ~EDepFlags::Row;
		AddAsset(
			delta, RiflePath, types.Weapon,
			{
				byId,
				MakePathEdge(
					"/Project/Hero.gltf#mesh:#flat", EDepFlags::Bundle | EDepFlags::Declared | EDepFlags::Path, "Mesh"),
				MakeSoft("/Project/Data/Ammo.frt", "Ammo", MakeRowId("9mm"))
			});
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	};
	const SAssetId64 bodyId = MakeAssetId64(SAssetId { GuidOf(Hero), body });
	commit(true, true);
	EXPECT_EQ(
		Members(registry.Live(), RiflePath),
		(std::vector<FString> {
			"UI Icon -> /Project/Hero.gltf#mesh:#flat", "World Ammo -> /Project/Data/Ammo.frt#9mm",
			"World Mesh -> /Project/Hero.gltf#mesh:#flat"
		}));
	EXPECT_EQ(BundleOf(catalog, RiflePath, "UI"), std::vector<SAssetId64> { bodyId });
	EXPECT_TRUE(OmittedOf(catalog, RiflePath, "UI").empty());

	commit(false, false);
	EXPECT_EQ(
		Members(registry.Live(), RiflePath),
		(std::vector<FString> {
			"UI Icon -> nothing", "World Ammo -> /Project/Data/Ammo.frt", "World Mesh -> nothing"
		}));
	EXPECT_TRUE(BundleOf(catalog, RiflePath, "UI").empty()) << "never the model in its mesh's place";
	EXPECT_EQ(OmittedOf(catalog, RiflePath, "UI"), std::vector<SAssetId64> { bodyId });
	EXPECT_EQ(BundleOf(catalog, RiflePath, "World"), IdsOf({ "/Project/Data/Ammo.frt" }))
		<< "the table is there without the row";
	registry.ShutDown();
}

TEST(BundleMembersTest, TheCatalogListsABundlesMembersByIdAndDrainChangedNamesARecordWhoseBundlesAloneChanged)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Каталог наборів");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(desc);
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	CRegistryCatalog catalog(registry);
	SRegistryDelta arms = MakeArms(types);
	arms.Mounts.clear();
	SAssetRegistryTestAccess::Commit(registry, std::move(arms));

	EXPECT_EQ(BundleOf(catalog, RiflePath, "UI"), IdsOf({ "/Project/Parts/Icon.frt", "/Project/Parts/Reticle.frt" }));
	EXPECT_EQ(
		BundleOf(catalog, RiflePath, "world"),
		IdsOf({
			"/Project/Data/Ammo.frt", "/Project/Parts/Mesh.frt", "/Project/Parts/Decal.frt",
			"/Project/Parts/Sticker.frt"
		}))
		<< "another case of the name; a row is its table";
	EXPECT_TRUE(OmittedOf(catalog, RiflePath, "World").empty());
	EXPECT_TRUE(BundleOf(catalog, RiflePath, "Voice", false).empty()) << "no such bundle";
	EXPECT_TRUE(BundleOf(catalog, "/Project/Parts/Icon.frt", "UI", false).empty()) << "no primary asset";
	EXPECT_TRUE(BundleOf(catalog, "/Project/Nowhere.frt", "UI", false).empty()) << "no record";

	// The parts go: the members are named, as those a request leaves out.
	SRegistryDelta remove;
	remove.FileRemoves = { "/Project/Parts/Icon.frt", "/Project/Parts/Reticle.frt" };
	SAssetRegistryTestAccess::Commit(registry, std::move(remove));
	EXPECT_TRUE(BundleOf(catalog, RiflePath, "UI").empty()) << "the bundle is there, all its members are left out";
	EXPECT_EQ(OmittedOf(catalog, RiflePath, "UI"), IdsOf({ "/Project/Parts/Icon.frt", "/Project/Parts/Reticle.frt" }));

	// A type whose field moved to another bundle: the same file, the same edges, another bundle.
	const SAssetId64 rifle = MakeAssetId64(SAssetId { GuidOf(RiflePath), 0u });
	ASSERT_TRUE(catalog.Find(rifle).has_value());   // the loader asked about it: only what it loads from lists it now
	const auto drain = [&]
	{
		std::vector<SAssetId64> changed;
		catalog.Tick(EPumpScope::Frame);
		catalog.DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id); });
		return changed;
	};
	(void)drain();
	const auto commit = [&] (FStringView MeshBundle)
	{
		SRegistryDelta delta = MakeArms(types);
		SRecordUpsert record = std::move(delta.RecordUpserts.back());
		for (SBundleDecl& member : record.Bundles)
		{
			member.Bundle = member.FieldPath == "Mesh" ? FString(MeshBundle) : member.Bundle;
		}
		SRegistryDelta again;
		again.RecordUpserts.push_back(std::move(record));
		SAssetRegistryTestAccess::Commit(registry, std::move(again));
	};
	commit("World");
	EXPECT_TRUE(drain().empty()) << "written again as it was";
	commit("UI");
	EXPECT_EQ(drain(), std::vector<SAssetId64> { rifle }) << "only a member's bundle changed";
	EXPECT_EQ(BundleOf(catalog, RiflePath, "UI"), IdsOf({ "/Project/Parts/Mesh.frt" }));

	// An asset built from the rifle reads the rifle's outputs, never its bundles: they change it no more than a label would.
	constexpr FStringView ScopedPath = "/Project/Weapons/Scoped.frt";
	SRegistryDelta scoped;
	SEdgeDecl base = MakeSoft(RiflePath, "Base");
	base.Flags = EDepFlags::Declared | EDepFlags::Build;
	AddAsset(scoped, ScopedPath, types.Weapon, { base });
	SAssetRegistryTestAccess::Commit(registry, std::move(scoped));
	const SAssetId64 scopedId = MakeAssetId64(SAssetId { GuidOf(ScopedPath), 0u });
	ASSERT_TRUE(catalog.Find(scopedId).has_value());
	(void)drain();
	commit("World");
	EXPECT_EQ(drain(), std::vector<SAssetId64> { rifle });
	registry.ShutDown();
}
