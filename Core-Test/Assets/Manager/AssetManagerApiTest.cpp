// CAssetManager's and CLoadSet's game-facing declarations (AssetManager.h, LoadSet.h; design §10.5, §10.7) over the fake
// catalog: which calls compile, primary names through Resolve, GetPrimaryAssetIds and TryGet, that each load call is a
// request of its caller's, a transition between two sets, and what a query, a tag read and a transient answer where there is
// nothing to give. With them the fake catalog's own answers for primary names, former names and bundles, which every test of
// requests rests on.
#include <gtest/gtest.h>

#include <memory>
#include <utility>
#include <vector>

#include "Assets/Catalog/HandCatalogView.h"
#include "Assets/Manager/ManagerTestTypes.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Log/LogCapture.h"
#include "TestCommon.h"

#include "Assets/Catalog/CatalogView.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/PrimaryAssetId.h"
#include "Graphics/Mesh.h"
#include "Graphics/Model.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialData.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using test::CStreamableTestWorld;
using test::TestId;
using test::manager::SAmmoRow;
using test::manager::SCharacter;
using test::manager::SPart;
using test::manager::SWeapon;


namespace
{
// ---- What compiles ----

enum class EUnreflected : uint8
{
	A
};

template <typename TRecord, typename M, typename TOut>
concept CanGetTag =
	requires (const CAssetManager& Manager, M Field, TOut& Out) { Manager.GetTag<TRecord>(SAssetId64 {}, Field, Out); };

static_assert(CanGetTag<void, bool SWeapon::*, bool>);
static_assert(CanGetTag<void, int32 SWeapon::*, int32>);
static_assert(CanGetTag<void, float SWeapon::*, float>);
static_assert(CanGetTag<void, double SWeapon::*, double>);
static_assert(CanGetTag<void, test::manager::EFireMode SWeapon::*, test::manager::EFireMode>);
static_assert(CanGetTag<void, FString SWeapon::*, FString>);
static_assert(CanGetTag<void, TAssetRef<SPart> SWeapon::*, SAssetId64>);
static_assert(CanGetTag<void, TSoftAssetRef<SPart> SWeapon::*, SAssetId64>);
static_assert(CanGetTag<SWeapon, int32 SWeapon::*, int32>);
static_assert(!CanGetTag<void, int32 SWeapon::*, float>, "the field's own type");
static_assert(
	!CanGetTag<void, TAssetRef<SPart> SWeapon::*, TAssetRef<SPart>>,
	"a reference reads as an id: nothing loads here");
static_assert(!CanGetTag<void, TArray<FString> SWeapon::*, TArray<FString>>, "a multi-value field");
static_assert(!CanGetTag<void, TArray<FString> SWeapon::*, FString>, "a multi-value field");
static_assert(
	!CanGetTag<void, test::manager::EWeaponSlot SWeapon::*, test::manager::EWeaponSlot>,
	"a set of flags: a multi-value field");
static_assert(CanGetTag<void, int8 SWeapon::*, int8> && CanGetTag<void, uint64 SWeapon::*, uint64>, "every integer");
static_assert(
	!CanGetTag<void, EUnreflected SWeapon::*, EUnreflected>,
	"no reflected field is of an enum that is not reflected");
static_assert(!CanGetTag<void, long double SWeapon::*, long double>, "nor a long double");
static_assert(!CanGetTag<void, TSoftRowRef<SAmmoRow> SWeapon::*, SRowKey>, "a row reference");
static_assert(!CanGetTag<void, test::manager::SSkin SWeapon::*, test::manager::SSkin>, "a struct");
static_assert(!CanGetTag<SCharacter, int32 SWeapon::*, int32>, "a record type the field is not of");

template <typename T>
concept CanRegisterTransient = requires (CAssetManager& Manager, T&& Payload)
{
	Manager.RegisterTransient(std::forward<T>(Payload), SDerivedIdentity {});
};

static_assert(CanRegisterTransient<SWeapon>);
static_assert(CanRegisterTransient<graphics::SMaterial>);
static_assert(
	!CanRegisterTransient<SWeapon&> && !CanRegisterTransient<const SWeapon&>,
	"moved from, so the caller moves");
static_assert(!CanRegisterTransient<const SWeapon>);
static_assert(
	!CanRegisterTransient<graphics::SMesh> && !CanRegisterTransient<graphics::SRenderModel>,
	"SRenderModel::FromMesh");
static_assert(!CanRegisterTransient<graphics::SMaterialData>, "the payload is SMaterial");
static_assert(!CanRegisterTransient<TDataTable<SAmmoRow>>, "a table is no document of one value");
static_assert(!CanRegisterTransient<int32> && !CanRegisterTransient<FString>);


// A manager over the fake catalog, without a build provider.
class CManagerWorld
{
public:
	CManagerWorld ()
		: Manager(SAssetManagerDesc { .Catalog = &World.Catalog, .Streamable = &World.Get() })
	{}

	[[nodiscard]] test::CFakeCatalog& Catalog () { return World.Catalog; }

	CStreamableTestWorld World;
	CAssetManager Manager;
};


FString ToText (const SPrimaryAssetId& Id)
{
	FString text;
	Id.AppendText(text);
	return text;
}

std::vector<FString> ToTexts (const std::vector<SPrimaryAssetId>& Ids)
{
	std::vector<FString> texts;
	for (const SPrimaryAssetId& id : Ids)
	{
		texts.push_back(ToText(id));
	}
	return texts;
}

uint32 CountErrors (const test::CLogCapture& Capture, FStringView Text)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Level == log::ELevel::Error && entry.Text.Contains(Text) ? 1u : 0u;
	}
	return count;
}
}


TEST(AssetManagerApiTest, APrimaryIdResolvesByItsCurrentNameThenByAFormerOne)
{
	CManagerWorld world;
	world.Catalog().AddPrimary("ApiTest.Weapon", "Rifle", TestId(1u));
	world.Catalog().AddFormerPrimary("ApiTest.Weapon", "Musket", TestId(1u));
	world.Catalog().AddFormerPrimary("ApiTest.Weapon", "Bow", TestId(1u));
	world.Catalog().AddPrimary("ApiTest.Weapon", "Bow", TestId(2u));

	const auto resolve = [&world] (FStringView Text)
	{
		const std::optional<SPrimaryAssetId> id = SPrimaryAssetId::Parse(Text);
		return id.has_value() ? world.Manager.Resolve(*id) : std::nullopt;
	};
	EXPECT_EQ(resolve("ApiTest.Weapon:Rifle"), TestId(1u));
	EXPECT_EQ(resolve("apitest.weapon:RIFLE"), TestId(1u));
	EXPECT_EQ(resolve("ApiTest.Weapon:Musket"), TestId(1u));
	EXPECT_EQ(resolve("ApiTest.Weapon:Bow"), TestId(2u)) << "a live name beats a former one";
	EXPECT_EQ(resolve("ApiTest.Weapon:Sword"), std::nullopt);
	EXPECT_EQ(world.Manager.Resolve(SPrimaryAssetId {}), std::nullopt);
	// The text form of the same name goes the same way.
	EXPECT_EQ(world.Manager.Resolve("ApiTest.Weapon:musket"), TestId(1u));
}

TEST(AssetManagerApiTest, GetPrimaryAssetIdsListsAnAliasByFoldedName)
{
	CManagerWorld world;
	world.Catalog().AddPrimary("ApiTest.Weapon", "sword", TestId(1u));
	world.Catalog().AddPrimary("ApiTest.Weapon", "Bow", TestId(2u));
	world.Catalog().AddPrimary("ApiTest.Weapon", "Rifle", TestId(3u));
	world.Catalog().AddPrimary("ApiTest.Armor", "Helmet", TestId(4u));
	world.Catalog().AddFormerPrimary("ApiTest.Weapon", "Musket", TestId(3u));

	std::vector<SPrimaryAssetId> ids { SPrimaryAssetId {} };
	world.Manager.GetPrimaryAssetIds("apitest.WEAPON", ids);
	EXPECT_EQ(
		ToTexts(ids), (std::vector<FString> { "ApiTest.Weapon:Bow", "ApiTest.Weapon:Rifle", "ApiTest.Weapon:sword" }));
	world.Manager.GetPrimaryAssetIds("ApiTest.NoSuchAlias", ids);
	EXPECT_TRUE(ids.empty()) << "replaced, not appended to";
}

TEST(AssetManagerApiTest, TryGetByPrimaryIdFindsOnlyWhatIsResident)
{
	CManagerWorld world;
	world.World.AddAsset(TestId(1u), test::STestAssetTypes::BlobIndex, { "a" });
	world.Catalog().AddPrimary("ApiTest.Weapon", "Rifle", TestId(1u));
	world.Catalog().AddFormerPrimary("ApiTest.Weapon", "Musket", TestId(1u));
	const SPrimaryAssetId rifle = *SPrimaryAssetId::Parse("ApiTest.Weapon:Rifle");
	const SPrimaryAssetId musket = *SPrimaryAssetId::Parse("ApiTest.Weapon:Musket");
	EXPECT_FALSE(world.Manager.TryGetSlot(rifle).IsValid());
	{
		CLoadSet set("ApiTest");
		set.Preload(std::vector<SAssetId64> { TestId(1u) });
		ASSERT_TRUE(set.WaitUntilComplete(10.0));
		EXPECT_EQ(world.Manager.TryGetSlot(rifle), world.World.Table.Find(TestId(1u)));
		EXPECT_EQ(world.Manager.TryGetSlot(musket), world.World.Table.Find(TestId(1u)));
	}
	EXPECT_FALSE(world.Manager.TryGetSlot(SPrimaryAssetId { rifle.AliasId, "Sword" }).IsValid());
	EXPECT_FALSE(world.Manager.TryGetSlot(SPrimaryAssetId {}).IsValid());
}

// Every loading call answers a request of its own, never an empty handle, made where its caller stands (BundleRequestTest.cpp
// holds what each one loads).
TEST(AssetManagerApiTest, EachLoadCallIsARequestMadeByItsCaller)
{
	CManagerWorld world;
	for (uint32 i = 1u; i <= 3u; ++i)
	{
		world.World.AddAsset(TestId(i), test::STestAssetTypes::BlobIndex, { "a" });
	}
	world.Catalog().AddPrimary("ApiTest.Weapon", "Rifle", TestId(1u));
	world.Catalog().SetBundle(TestId(1u), "UI", { TestId(3u) });
	const SPrimaryAssetId rifle = *SPrimaryAssetId::Parse("ApiTest.Weapon:Rifle");
	const SAssetId64 ids[] = { TestId(1u), TestId(1u) };
	const SRowKey rows[] = { SRowKey { TestId(2u), 5u } };

	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Manager.LoadPrimary(rifle, { "UI" }));
	handles.push_back(world.Manager.LoadPrimary(TestId(1u), { "UI" }, ELoadPriority::High));
	handles.push_back(world.Manager.LoadPrimaries(ids, {}));
	handles.push_back(world.Manager.LoadRows(rows));
	const std::vector<uint32> counts { 2u, 2u, 2u, 1u };
	for (size_t i = 0u; i < handles.size(); ++i)
	{
		EXPECT_TRUE(handles[i].IsValid());
		ASSERT_TRUE(world.World.Get().PumpUntil([&] { return handles[i].IsComplete(); }, 10.0)) << i;
		EXPECT_FALSE(handles[i].HasFailures()) << i;
		EXPECT_EQ(handles[i].GetNum(), counts[i]) << i;
		EXPECT_EQ(world.World.StateOf(handles[i].GetSlot(0u)), EAssetState::Ready) << i;
	}
	world.Manager.ChangeBundles(handles[0], {}, { "UI" });
	EXPECT_EQ(handles[0].GetNum(), 1u);
	const CStreamableHandle query = world.Manager.LoadByQuery(SAssetQuery().OfType("frt.Texture"));
	EXPECT_TRUE(query.IsValid());
	EXPECT_TRUE(query.IsComplete()) << "nothing matches: complete, not empty";
	EXPECT_EQ(query.GetNum(), 0u);

	// The place a wait outside a loading phase reports is the request's: this file, not the manager's own.
	world.World.AddAsset(TestId(4u), test::STestAssetTypes::BlobIndex, { "a" });
	world.Catalog().AddPrimary("ApiTest.Weapon", "Bow", TestId(4u));
	test::CLogCapture capture;
	CStreamableHandle bow = world.Manager.LoadPrimary(TestId(4u));
	EXPECT_TRUE(bow.WaitUntilComplete(10.0));
	uint32 here = 0u;
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		here += entry.Line.Contains("AssetManagerApiTest.cpp:") ? 1u : 0u;
	}
	EXPECT_EQ(here, 1u);
}

TEST(AssetManagerApiTest, AQueryOrATagReadOfACatalogThatShipsNothingAnswersNothingAndNoError)
{
	FRT_TEST_MEMORY_POOL();
	const test::manager::CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CManagerWorld world;
	test::CHandCatalogView view;   // a package's, with the types it knows and no asset
	view.AddType(types.Weapon);
	view.AddType(types.AmmoRow);
	world.World.Catalog.SetView(view.Finish());
	test::CLogCapture capture;
	std::vector<SAssetId64> ids { TestId(1u) };
	EXPECT_EQ(world.Manager.Query(SAssetQuery().OfType<SWeapon>(), ids), 0u);
	EXPECT_TRUE(ids.empty());
	std::vector<SRowKey> rows { SRowKey { TestId(1u), 1u } };
	EXPECT_EQ(world.Manager.QueryRows(SAssetQuery().OfType<SAmmoRow>(), rows), 0u);
	EXPECT_TRUE(rows.empty());
	int32 damage = 7;
	EXPECT_FALSE(world.Manager.GetTag(TestId(1u), &SWeapon::Damage, damage));
	EXPECT_EQ(damage, 7) << "untouched";
	EXPECT_EQ(CountErrors(capture, ""), 0u);
}

// The fields GetTag does not compile for are the ones whose keys hold many values, and no others of the weapon's cooked ones.
TEST(AssetManagerApiTest, TheFieldsGetTagRefusesAreTheMultiValueKeys)
{
	FRT_TEST_MEMORY_POOL();
	const test::manager::CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	std::vector<FString> many;
	uint32 cooked = 0u;
	for (const reflect::STagKeyInfo& key : reflect::CTypeRegistry::Get().Get(types.Weapon)->TagKeys)
	{
		if (HasAnyFlags(key.Flags, ETagFlags::CookTag))
		{
			++cooked;
			if (HasAnyFlags(key.Flags, ETagFlags::MultiValue))
			{
				many.emplace_back(key.Name);
			}
		}
	}
	std::sort(many.begin(), many.end());
	EXPECT_EQ(many, (std::vector<FString> { "Slots", "Traits" }));
	EXPECT_GE(cooked, 10u);
}

// A type registers through the loader its asset type has in this manager: with none (the test family has no loader for data
// assets) the call answers an empty handle and one error. TransientEncoderTest.cpp has what it makes.
TEST(AssetManagerApiTest, ATransientOfATypeThisManagerCannotLoadIsAnEmptyHandleAndOneError)
{
	FRT_TEST_MEMORY_POOL();
	const test::manager::CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CManagerWorld world;
	test::CLogCapture capture;
	const TAssetPtr<SWeapon> weapon = world.Manager.RegisterTransient(SWeapon {}, SDerivedIdentity { "ApiTest", 1u });
	EXPECT_FALSE(weapon.IsValid());
	EXPECT_EQ(CountErrors(capture, "RegisterTransient of a ManagerTest.Weapon (ApiTest) from "), 1u);
	EXPECT_EQ(CountErrors(capture, "no loader of its asset type is registered, so nothing is registered"), 1u);
}

// With bundles named, the new set's ids are primary assets (LoadSetTransitionTest.cpp holds the rest of a transition).
TEST(AssetManagerApiTest, ATransitionMovesFromOneSetToTheOther)
{
	CManagerWorld world;
	for (uint32 i = 1u; i <= 3u; ++i)
	{
		world.World.AddAsset(TestId(i), test::STestAssetTypes::BlobIndex, { "a" });
	}
	world.Catalog().AddPrimary("ApiTest.Weapon", "Rifle", TestId(1u));
	world.Catalog().SetBundle(TestId(1u), "UI", { TestId(3u) });
	CLoadSet before("Before");
	CLoadSet after("After");
	before.Preload(std::vector<SAssetId64> { TestId(1u), TestId(2u) });
	ASSERT_TRUE(before.WaitUntilComplete(10.0));
	CLoadSet::Transition(before, after, std::vector<SAssetId64> { TestId(1u) }, { "UI" });
	EXPECT_TRUE(before.IsEmpty());
	ASSERT_TRUE(after.WaitUntilComplete(10.0));
	EXPECT_EQ(world.World.StateOf(world.World.Table.Find(TestId(1u))), EAssetState::Ready);
	EXPECT_EQ(world.World.StateOf(world.World.Table.Find(TestId(3u))), EAssetState::Ready);
	EXPECT_FALSE(world.World.Table.Find(TestId(2u)).IsValid());
}

// ReadTagValue is GetTag's second half: every kind of stored value into every C++ type a field can have.
TEST(AssetManagerApiTest, ReadTagValueConvertsTheStoredKindsAndRefusesOthers)
{
	using typed_query::ReadTagValue;
	STagValue mode;
	mode.Type = ETagType::Enum;
	mode.Bits = 2u;
	STagValue reference;
	reference.Type = ETagType::AssetRef;
	reference.Bits = TestId(3u).Value;
	STagValue name = STagValue::FromString("Rifle");
	name.Type = ETagType::Name;

	bool bFlag = false;
	EXPECT_TRUE(ReadTagValue(STagValue::FromBool(true), bFlag));
	EXPECT_TRUE(bFlag);
	EXPECT_FALSE(ReadTagValue(STagValue::FromInt64(1), bFlag)) << "a number is no bool";
	int32 number = 0;
	EXPECT_TRUE(ReadTagValue(STagValue::FromInt64(-5), number));
	EXPECT_EQ(number, -5);
	float real = 0.0f;
	EXPECT_TRUE(ReadTagValue(STagValue::FromDouble(1.5), real));
	EXPECT_EQ(real, 1.5f);
	EXPECT_TRUE(ReadTagValue(STagValue::FromInt64(3), real));
	EXPECT_EQ(real, 3.0f);
	EXPECT_FALSE(ReadTagValue(STagValue::FromString("3"), real));
	test::manager::EFireMode fire = test::manager::EFireMode::Single;
	EXPECT_TRUE(ReadTagValue(mode, fire));
	EXPECT_EQ(fire, test::manager::EFireMode::Auto);
	FString text;
	EXPECT_TRUE(ReadTagValue(name, text));
	EXPECT_EQ(text, "Rifle");
	EXPECT_TRUE(ReadTagValue(STagValue::FromString("Longsword"), text));
	EXPECT_EQ(text, "Longsword");
	EXPECT_FALSE(ReadTagValue(mode, text));
	EXPECT_EQ(text, "Longsword") << "untouched";
	SAssetId64 id;
	EXPECT_TRUE(ReadTagValue(reference, id));
	EXPECT_EQ(id, TestId(3u));
	EXPECT_FALSE(ReadTagValue(STagValue::FromInt64(3), id));
}

TEST(AssetManagerApiTest, TheFakeCatalogAnswersBundlesAndPrimaryIdsAsACatalogMust)
{
	test::CFakeCatalog catalog;
	catalog.AddPrimary("ApiTest.Weapon", "Rifle", TestId(5u));
	catalog.SetBundle(TestId(5u), "World", { TestId(9u), TestId(2u), TestId(9u) });
	catalog.SetBundle(TestId(5u), "Empty", {});
	catalog.SetBundle(TestId(6u), "World", { TestId(2u) });

	std::vector<SAssetId64> members;
	const auto visit = [&members] (SAssetId64 Member) { members.push_back(Member); };
	EXPECT_TRUE(catalog.ForEachBundleMember(TestId(5u), "WORLD", visit));
	std::vector<SAssetId64> expected { TestId(2u), TestId(9u) };
	std::sort(expected.begin(), expected.end(), [] (SAssetId64 A, SAssetId64 B) { return A.Value < B.Value; });
	EXPECT_EQ(members, expected) << "by id, each once";
	members.clear();
	EXPECT_TRUE(catalog.ForEachBundleMember(TestId(5u), "Empty", visit)) << "a bundle without members is a bundle";
	EXPECT_FALSE(catalog.ForEachBundleMember(TestId(5u), "UI", visit));
	EXPECT_FALSE(catalog.ForEachBundleMember(TestId(6u), "World", visit)) << "not a primary asset";
	EXPECT_TRUE(members.empty());

	// A bundle whose members the cook all left out answers as an empty one does, but for the members it names as omitted.
	catalog.SetOmittedBundleMembers(TestId(5u), "UI", { TestId(8u), TestId(3u) });
	EXPECT_TRUE(catalog.ForEachBundleMember(TestId(5u), "UI", visit));
	catalog.ForEachOmittedBundleMember(TestId(5u), "Empty", visit);
	catalog.ForEachOmittedBundleMember(TestId(5u), "World", visit);
	catalog.ForEachOmittedBundleMember(TestId(6u), "UI", visit);
	EXPECT_TRUE(members.empty());
	catalog.ForEachOmittedBundleMember(TestId(5u), "ui", visit);
	expected = { TestId(3u), TestId(8u) };
	std::sort(expected.begin(), expected.end(), [] (SAssetId64 A, SAssetId64 B) { return A.Value < B.Value; });
	EXPECT_EQ(members, expected);
	catalog.RemoveBundle(TestId(5u), "UI");
	members.clear();
	EXPECT_FALSE(catalog.ForEachBundleMember(TestId(5u), "UI", visit));
	catalog.ForEachOmittedBundleMember(TestId(5u), "UI", visit);
	EXPECT_TRUE(members.empty());

	SPrimaryAssetId id;
	EXPECT_TRUE(catalog.GetPrimaryId(TestId(5u), id));
	EXPECT_EQ(ToText(id), "ApiTest.Weapon:Rifle");
	EXPECT_FALSE(catalog.GetPrimaryId(TestId(6u), id));
	EXPECT_EQ(ToText(id), "ApiTest.Weapon:Rifle") << "untouched";
	// A renamed asset has one name; the former one resolves only when it is recorded.
	catalog.AddPrimary("ApiTest.Weapon", "Carbine", TestId(5u));
	EXPECT_EQ(catalog.ResolvePrimary("ApiTest.Weapon", "Rifle"), std::nullopt);
	EXPECT_EQ(catalog.ResolvePrimary("ApiTest.Weapon", "carbine"), TestId(5u));

	ASSERT_NE(catalog.GetView(), nullptr);
	EXPECT_TRUE(catalog.GetView()->Types.empty());
	const SCatalogTable tables[1] = {};
	catalog.SetView(SCatalogView { .Types = tables, .Revision = 3u });
	EXPECT_EQ(catalog.GetView()->Types.size(), 1u);
	EXPECT_EQ(catalog.GetView()->Revision, 3u);
}
