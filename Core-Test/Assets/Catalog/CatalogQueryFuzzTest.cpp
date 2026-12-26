// The two executors of one query agree: 20,000 random queries over a generated registry of 2,000 assets and 10,000 table rows
// run through the registry's query engine (CRegistryView::Run: editor and tools) and through the runtime's (RunCatalogQuery)
// over the view BuildCatalogView makes of that registry. The engine's answer, without the records that do not ship and in the
// runtime's order (the order key, the asset's id, the row's), must be the runtime's, and a query must fail to compile in both
// with the same words - but for what a package lacks (COOK004).
//
// $Chunk is left out: the editor shows the rule's value, a package the one it was packed with. A query's seed is its index plus
// the base seed the test prints, so a failure is repeated by its number. Two answers that differ are reported with the place
// where they part and with what each executor answers when it is asked again at once (DescribeDifference): the same is an
// executor's fault, another answer a value that changed.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <thread>
#include <unordered_set>
#include <vector>

#include "Assets/Catalog/CatalogTestTypes.h"
#include "Assets/Query/QueryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "TestCommon.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Catalog/CatalogQuery.h"
#include "Assets/Catalog/CatalogViewBuilder.h"
#include "Assets/Cook/CookMembers.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryView.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::query_test;
using test::TestGuid;


namespace
{
constexpr uint64 BaseSeed = 20261223u;
constexpr uint32 QueryCount = 20000u;
constexpr uint32 GearCount = 500u;
constexpr uint32 HelmetCount = 400u;
constexpr uint32 ShieldCount = 300u;
constexpr uint32 RelicCount = 480u;
constexpr uint32 TextureCount = 240u;
constexpr uint32 ModelCount = 60u;
constexpr uint32 TableCount = 20u;
constexpr uint32 RowsPerTable = 500u;

using FRandom = std::mt19937_64;

[[nodiscard]] uint32 Pick (FRandom& Random, uint32 Count)
{
	return static_cast<uint32>(Random() % Count);
}

[[nodiscard]] bool Chance (FRandom& Random, uint32 Percent)
{
	return Pick(Random, 100u) < Percent;
}

template <typename T, size_t N>
[[nodiscard]] const T& PickOne (FRandom& Random, const T (&Values)[N])
{
	return Values[Pick(Random, static_cast<uint32>(N))];
}

// Few distinct values of each kind, so that comparisons meet equal ones; among them the ones the rules are about.
const double Reals[] = {
	std::numeric_limits<double>::quiet_NaN(), -0.0, 0.0, 0.5, 1.0, 1.5, 2.0, 2.5, 7.0, -3.0, 1e300,
	std::numeric_limits<double>::infinity(), 9007199254740992.0
};
const int64 Ints[] = { -3, -1, 0, 1, 2, 3, 5, 7, 9007199254740992, 9007199254740993 };
constexpr FStringLiteral Texts[] = {
	"Acme", "ACME", "acme", "acme tools", "Straße", "STRASSE", "strasse", "Žižka", "žIŽKA", "Old", "old", "Gold",
	"gold ring", "7", "(none)", "a b"
};

[[nodiscard]] STagDecl EnumTag (FStringView Key, uint64 Number)
{
	STagValue value;
	value.Type = ETagType::Enum;
	value.Bits = Number;
	return { FString(Key), value };
}

[[nodiscard]] STagValue RefValue (SAssetId64 Id)
{
	STagValue value;
	value.Type = ETagType::AssetRef;
	value.Bits = Id.Value;
	return value;
}

[[nodiscard]] FString GearPath (uint32 I)
{
	return FString::Format("/Project/Gear/{}{:03}.frt", I % 7u == 0u ? "gear_" : "Gear_", I);
}


// The registry's content, and the same assets in a fake catalog, which resolves the names queries use.
class CWorld
{
public:
	CWorld ()
		: Tree("CatalogQueryFuzz")
		, Mounts(Tree.Resolve())
		, Rules(Mounts)
	{
		Rules.LoadMountRules();
		FRandom random(BaseSeed);
		SRegistryDelta delta;
		delta.Mounts.push_back(SMountUpsert { "Engine", false, EngineMountId });
		delta.Mounts.push_back(SMountUpsert { "Project", false, ProjectMountId });
		const auto addGearTags = [&random] (std::vector<STagDecl>& Tags)
		{
			if (Chance(random, 90u))
			{
				Tags.push_back({ "Armor", STagValue::FromInt64(PickOne(random, Ints)) });
			}
			if (Chance(random, 90u))
			{
				Tags.push_back({ "Weight", STagValue::FromDouble(PickOne(random, Reals)) });
			}
			if (Chance(random, 80u))
			{
				Tags.push_back({ "Vendor", STagValue::FromName(PickOne(random, Texts)) });
			}
		};
		for (uint32 i = 0u; i < GearCount; ++i)
		{
			addGearTags(Add(delta, random, GearPath(i), Types.Gear).Tags);
		}
		for (uint32 i = 0u; i < HelmetCount; ++i)
		{
			SRecordUpsert& record = Add(delta, random, FString::Format("/Project/Helmets/H{:03}.frt", i), Types.Helmet);
			addGearTags(record.Tags);
			record.Tags.push_back(EnumTag("Element", Pick(random, 4u)));   // 3: a number no entry has
		}
		for (uint32 i = 0u; i < ShieldCount; ++i)
		{
			SRecordUpsert& record = Add(delta, random, FString::Format("/Project/Shields/S{:03}.frt", i), Types.Shield);
			record.Tags.push_back({ "Armor", STagValue::FromInt64(PickOne(random, Ints)) });
			record.Tags.push_back(EnumTag("Element", Pick(random, 2u)));
		}
		for (uint32 i = 0u; i < RelicCount; ++i)
		{
			SRecordUpsert& record = Add(delta, random, FString::Format("/Project/Relics/R{:03}.frt", i), Types.Relic);
			record.Flags |= ERecordFlags::Primary;
			// Every fifth has no name of its own: it is called what its file is.
			const FString name = i % 5u == 0u
				? FString::Format("R{:03}", i)
				: FString::Format(
					"{}_{:03}", PickOne(random, { FStringView("Relic"), FStringView("relic"), FStringView("Idol") }),
					i);
			record.PrimaryName = i % 5u == 0u ? FString() : name;
			if (Chance(random, 90u))
			{
				record.Tags.push_back({ "Title", STagValue::FromString(PickOne(random, Texts)) });
			}
			for (uint32 t = Pick(random, 4u); t > 0u; --t)
			{
				record.Tags.push_back({ "Traits", STagValue::FromName(PickOne(random, Texts)) });
			}
			if (Chance(random, 85u))
			{
				const double power = PickOne(random, Reals);
				record.Tags.push_back({ "Power", STagValue::FromDouble(power) });
				record.Tags.push_back({ "Worth", STagValue::FromDouble(power * 10.0) });
			}
			record.Tags.push_back({ "bCursed", STagValue::FromBool(Chance(random, 30u)) });
			if (Chance(random, 70u))
			{
				record.Tags.push_back({
					"Holder",
					RefValue(Chance(random, 90u) ? MakeId(GearPath(Pick(random, 40u))) : SAssetId64 { 77u })
				});
			}
			record.Tags.push_back(EnumTag("Element", Pick(random, 3u)));
			record.Tags.push_back({ "Secret", STagValue::FromInt64(static_cast<int64>(i)) });
			Catalog.AddPrimary("TestRelic", name, MakeId(record.FileMountPath));
		}
		const reflect::SCoreTypeIds& core = reflect::core_types::Get();
		for (uint32 i = 0u; i < TextureCount; ++i)
		{
			SRecordUpsert& record =
				Add(delta, random, FString::Format("/Project/Textures/T{:03}.png", i), core.Texture);
			record.Importer = "Texture";
			record.Tags = {
				Int("Width", int64(1) << (4u + Pick(random, 8u))), Int("Height", 64), Int("Channels", 4),
				query_test::Bool("HasAlpha", true)
			};
		}
		for (uint32 i = 0u; i < ModelCount; ++i)
		{
			// Three sub-assets that something builds, and one that nothing does: no asset of a package.
			SRecordUpsert& record = Add(delta, random, FString::Format("/Project/Models/M{:03}.gltf", i), core.Model);
			record.Importer = "Model.Gltf";
			record.SubEntries.push_back(SSubEntryDecl {
				FString(FlatMeshLabel),
				0u,
				core.Mesh,
				ERecordFlags::None,
				{ Int("VertexCount", i % 9u), Int("TriangleCount", i) }
			});
			record.SubEntries.push_back(SSubEntryDecl {
				"mesh:Body", 0u, core.Mesh, ERecordFlags::None, { Int("VertexCount", i % 9u), Int("TriangleCount", i) }
			});
			record.SubEntries.push_back(SSubEntryDecl { "material:Skin", 0u, core.Material, ERecordFlags::None, {} });
			record.SubEntries.push_back(SSubEntryDecl {
				"image:Skin",
				0u,
				core.Texture,
				ERecordFlags::Embedded,
				{ Int("Width", 256), Int("Height", 256), Int("Channels", 3), query_test::Bool("HasAlpha", false) }
			});
			for (const SSubEntryDecl& sub : record.SubEntries)
			{
				Catalog.Add(
					SAssetId { record.Guid, MakeSubId(sub.Label) }, GetDefaultAssetType(sub.Type), sub.Type,
					FString::Format("{}#{}", record.FileMountPath, sub.Label));
			}
		}
		for (uint32 t = 0u; t < TableCount; ++t)
		{
			SRecordUpsert& record =
				Add(delta, random, FString::Format("/Project/Tables/Table{:02}.frt", t), core.DataTable);
			record.Flags |= ERecordFlags::Primary;
			const FString name = FString::Format("Table{:02}", t);
			record.PrimaryName = t % 2u == 0u ? FString() : name;
			Catalog.AddPrimary("DataTable", name, MakeId(record.FileMountPath));
			for (uint32 r = 0u; r < RowsPerTable; ++r)
			{
				const FString key = FString::Format("{}_{:03}", r % 5u == 0u ? "row" : "Row", r);
				SSubEntryDecl& row = record.SubEntries.emplace_back(
					SSubEntryDecl { key, r % 11u == 0u ? 1000u + r : MakeRowId(key), Types.StatRow });
				if (Chance(random, 90u))
				{
					row.Tags.push_back({ "Points", STagValue::FromInt64(PickOne(random, Ints)) });
				}
				if (Chance(random, 90u))
				{
					row.Tags.push_back({ "Ratio", STagValue::FromDouble(PickOne(random, Reals)) });
				}
				if (Chance(random, 80u))
				{
					row.Tags.push_back({ "Title", STagValue::FromString(PickOne(random, Texts)) });
				}
				if (Chance(random, 50u))
				{
					row.Tags.push_back({ "Gear", RefValue(MakeId(GearPath(Pick(random, 40u)))) });
				}
				row.Tags.push_back({ "Cost", STagValue::FromInt64(r) });
			}
			AppendRenamedSubAliases(record.Guid, record.SubEntries, record.Aliases);
		}
		Store.Commit(std::move(delta));
		View = Store.Acquire();

		std::vector<SCookedTagsList> listed;
		for (const auto& [type, keys] : std::initializer_list<std::pair<reflect::TypeId, std::vector<FString>>> {
			{ Types.Gear, { "$Labels" } },
			{ Types.Shield, { "$Labels" } },
			{ Types.Relic, { "$Labels" } },
			{ Types.StatRow, { "$Labels" } },
			{ core.Texture, { "Width", "$Labels" } },
			{ core.Mesh, { "VertexCount" } }
		})
		{
			listed.push_back({ type, FString(GetTypeName(type)), keys });
		}
		CStoredCookRules cookRules(Rules, GetCurrentTarget());
		CCookMembers members(*View, cookRules, false);
		BuildCatalogView(*View, members, MakeCookedKeys(listed), Data);
		// What ships, from the cook's own rule.
		View->ForEachRecord([&] (SRecordId File)
		{
			members.VisitFile(File, [this] (SCookMember& Member)
			{
				if (Member.Membership == ECookMembership::Member || Member.Membership == ECookMembership::Unavailable)
				{
					Shipped.insert(Member.Data.Id64.Value);
				}
			});
		});
	}

	[[nodiscard]] static SAssetId64 MakeId (FStringView Path)
	{
		return MakeAssetId64(SAssetId { MakeProvisionalGuid(Path), 0u });
	}

	test::catalog::CCatalogTestTypes Types;
	test::rules::CRulesTree Tree;
	CMountTable Mounts;
	CRulesEngine Rules;
	test::CFakeCatalog Catalog;
	CRegistryStore Store;
	std::shared_ptr<const CRegistryView> View;
	SCatalogViewData Data;
	std::unordered_set<uint64> Shipped;

private:
	SRecordUpsert& Add (SRegistryDelta& Delta, FRandom& Random, const FString& Path, reflect::TypeId Type)
	{
		Delta.FileUpserts.push_back(MakeFile(Path, 100u));
		SRecordUpsert& record = Delta.RecordUpserts.emplace_back(MakeRecord(Path, Type, "Test"));
		const uint32 rule = Pick(Random, 100u);
		record.CookRule = rule < 75u ? ECookRule::Auto
			: rule < 80u ? ECookRule::Always
			: rule < 86u ? ECookRule::Never
			: rule < 93u ? ECookRule::EditorOnly
			: ECookRule::DevelopmentOnly;
		for (const FStringView label : { FStringView("Boss"), FStringView("boss"), FStringView("Süß") })
		{
			if (Chance(Random, 25u))
			{
				record.RuleLabels.push_back(FString(label));
			}
		}
		Catalog.Add(SAssetId { record.Guid, 0u }, GetDefaultAssetType(Type), Type, Path);
		return record;
	}
};


// ---- Random queries ----


struct SKey
{
	FStringLiteral Name;
	ETagType Type = ETagType::None;
};


constexpr SKey AssetKeys[] = {
	{ "Armor", ETagType::Int64 },
	{ "Weight", ETagType::Double },
	{ "Vendor", ETagType::Name },
	{ "Element", ETagType::Enum },
	{ "Title", ETagType::String },
	{ "Traits", ETagType::Name },
	{ "Power", ETagType::Double },
	{ "Worth", ETagType::Double },
	{ "bCursed", ETagType::Bool },
	{ "Holder", ETagType::AssetRef },
	{ "Width", ETagType::Int64 },
	{ "$Name", ETagType::Name },
	{ "$PrimaryName", ETagType::Name },
	{ "$Labels", ETagType::Name },
	{ "$Type", ETagType::None },
	{ "Secret", ETagType::Int64 },
	{ "Nope", ETagType::Int64 }
};
constexpr SKey RowKeys[] = {
	{ "Points", ETagType::Int64 },
	{ "Ratio", ETagType::Double },
	{ "Title", ETagType::String },
	{ "Gear", ETagType::AssetRef },
	{ "$Name", ETagType::Name },
	{ "$Type", ETagType::None },
	{ "$Labels", ETagType::Name },
	{ "Cost", ETagType::Int64 }
};
// Types and keys that go together: most queries draw from one of these, so that they compile and have something to compare.
constexpr SKey GearKeys[] = {
	{ "Armor", ETagType::Int64 },
	{ "Weight", ETagType::Double },
	{ "Vendor", ETagType::Name },
	{ "$Name", ETagType::Name },
	{ "$Labels", ETagType::Name }
};
constexpr SKey RelicKeys[] = {
	{ "Title", ETagType::String },
	{ "Traits", ETagType::Name },
	{ "Power", ETagType::Double },
	{ "Worth", ETagType::Double },
	{ "bCursed", ETagType::Bool },
	{ "Holder", ETagType::AssetRef },
	{ "Element", ETagType::Enum },
	{ "$PrimaryName", ETagType::Name },
	{ "$Name", ETagType::Name },
	{ "$Labels", ETagType::Name }
};
constexpr SKey TextureKeys[] = {
	{ "Width", ETagType::Int64 },
	{ "$Name", ETagType::Name },
	{ "$Labels", ETagType::Name },
	{ "$Type", ETagType::None }
};
constexpr FStringLiteral GearTypes[] = { "CatalogTest.Gear", "CatalogTest.Helmet", "Gear" };
constexpr FStringLiteral RelicTypes[] = { "CatalogTest.Relic", "Relic" };
constexpr FStringLiteral TextureTypes[] = { "frt.Texture", "Texture" };


struct STheme
{
	std::span<const SKey> Keys;
	std::span<const FStringLiteral> Types;
};


constexpr STheme Themes[] = { { GearKeys, GearTypes }, { RelicKeys, RelicTypes }, { TextureKeys, TextureTypes } };

constexpr FStringLiteral AssetTypes[] = {
	"CatalogTest.Gear", "CatalogTest.Helmet", "CatalogTest.Shield", "CatalogTest.Relic", "Relic", "frt.Texture",
	"frt.Mesh", "frt.Model", "frt.DataAsset", "frt.DataTable"
};

[[nodiscard]] STagValue MakeValue (FRandom& Random, const SKey& Key)
{
	const auto literal = [] (FStringView Text) { return STagValue::FromLiteral(Text, false); };
	if (Chance(Random, 3u))
	{
		return literal("weird");   // mostly a value the key does not take
	}
	switch (Key.Type)
	{
		case ETagType::Int64:
		case ETagType::Double:
			switch (Pick(Random, 4u))
			{
				case 0u: return STagValue::FromInt64(PickOne(Random, Ints));
				case 1u: return STagValue::FromDouble(PickOne(Random, Reals));
				case 2u: return literal(FString::FromNumber(PickOne(Random, Ints)));
				default:
					return literal(PickOne(
						Random,
						{
							FStringView("0.5"), FStringView("1.5"), FStringView("2"), FStringView("-3.0"),
							FStringView("256")
						}));
			}
		case ETagType::Bool:
			return Chance(Random, 50u)
				? STagValue::FromBool(Chance(Random, 50u))
				: literal(Chance(Random, 50u) ? "true" : "false");
		case ETagType::Enum:
			return literal(PickOne(
				Random,
				{
					FStringView("Fire"), FStringView("fire"), FStringView("Burn"), FStringView("Ice"),
					FStringView("None"), FStringView("Tower"), FStringView("1"), FStringView("3")
				}));
		case ETagType::AssetRef:
		{
			const uint32 gear = Pick(Random, 40u);
			switch (Pick(Random, 4u))
			{
				case 0u: return RefValue(CWorld::MakeId(GearPath(gear)));
				case 1u: return RefValue(SAssetId64 { 77u });
				default: return literal(GearPath(gear));
			}
		}
		case ETagType::None:   // $Type
			return literal(PickOne(Random, AssetTypes));
		default:
			if (Key.Name == FStringView("$Name") || Key.Name == FStringView("$PrimaryName"))
			{
				return literal(PickOne(
					Random,
					{
						FStringView("gear_007"), FStringView("GEAR_010"), FStringView("relic_"), FStringView("Idol"),
						FStringView("row_1"), FStringView("Table03"), FStringView("H0"), FStringView("r01"),
						FStringView("R020"), FStringView("table04")
					}));
			}
			if (Key.Name == FStringView("$Labels"))
			{
				return literal(PickOne(Random, { FStringView("boss"), FStringView("SÜSS"), FStringView("none") }));
			}
			return Chance(Random, 50u)
				? STagValue::FromLiteral(PickOne(Random, Texts), true)
				: STagValue::FromString(PickOne(Random, Texts));
	}
}

[[nodiscard]] SAssetQuery MakeNode (FRandom& Random, bool bRows, const STheme& Theme, uint32 Depth)
{
	SAssetQuery query;
	if (!bRows && Chance(Random, Depth == 0u ? 85u : 25u))
	{
		for (uint32 i = Chance(Random, 25u) ? 2u : 1u; i > 0u; --i)
		{
			(void)query.OfType(Theme.Types[Pick(Random, static_cast<uint32>(Theme.Types.size()))], Chance(Random, 80u));
		}
	}
	// Most row queries name the row type that cooks its rows: over all of them one with PlainRow's in scope does not compile.
	if (bRows && Depth == 0u && Chance(Random, 90u))
	{
		(void)query.OfType("CatalogTest.StatRow");
	}
	for (uint32 i = Pick(Random, 4u); i > 0u; --i)
	{
		const SKey& key = Theme.Keys[Pick(Random, static_cast<uint32>(Theme.Keys.size()))];
		constexpr ECompare Ops[] = {
			ECompare::Eq, ECompare::Ne, ECompare::Lt, ECompare::Le, ECompare::Gt, ECompare::Ge
		};
		constexpr ECompare EqualityOps[] = { ECompare::Eq, ECompare::Ne, ECompare::Match };
		const bool bNumber = key.Type == ETagType::Int64 || key.Type == ETagType::Double;
		const bool bText = key.Type == ETagType::Name || key.Type == ETagType::String;
		const uint32 kind = Pick(Random, 100u);
		if (kind < 12u && key.Name != FStringView("$Type"))
		{
			(void)query.Where(key.Name, Chance(Random, 50u) ? ECompare::Exists : ECompare::Missing);
		}
		else if (kind < 27u)
		{
			std::vector<STagValue> values;
			for (uint32 v = 1u + Pick(Random, 3u); v > 0u; --v)
			{
				values.push_back(MakeValue(Random, key));
			}
			(void)query.WhereIn(key.Name, values);
		}
		else if (bText && kind < 45u)
		{
			(void)query.Where(
				key.Name, Chance(Random, 50u) ? ECompare::Prefix : ECompare::Contains, MakeValue(Random, key));
		}
		else
		{
			(void)query.Where(
				key.Name, (bNumber || bText) && kind < 98u ? PickOne(Random, Ops) : PickOne(Random, EqualityOps),
				MakeValue(Random, key));
		}
	}
	if (Chance(Random, 8u))
	{
		(void)(Chance(Random, 50u) ? query.WithLabel("BOSS") : query.WithoutLabel("süß"));
	}
	if (Chance(Random, 4u))
	{
		for (uint32 i = 0u; i < 4u; ++i)
		{
			(void)query.WithId(SAssetId {
				MakeProvisionalGuid(
					bRows
						? FString::Format("/Project/Tables/Table{:02}.frt", Pick(Random, TableCount))
						: GearPath(Pick(Random, GearCount))),
				bRows ? MakeRowId(FString::Format("Row_{:03}", 1u + Pick(Random, 4u))) : 0u
			});
		}
	}
	if (bRows && Chance(Random, 40u))
	{
		const uint32 table = Pick(Random, TableCount);
		const FString path = FString::Format("/Project/Tables/Table{:02}.frt", table);
		switch (Pick(Random, 4u))
		{
			case 0u: (void)query.RowsOf(SAssetId { MakeProvisionalGuid(path), 0u }); break;
			case 1u: (void)query.RowsOf(path); break;
			case 2u: (void)query.RowsOf(FString::Format("table{:02}", table)); break;
			default: (void)query.RowsOf(FString::Format("DataTable:Table{:02}", table)); break;
		}
	}
	if (Depth < 3u && Chance(Random, 25u))
	{
		std::vector<SAssetQuery> alternatives;
		for (uint32 i = 2u + Pick(Random, 2u); i > 0u; --i)
		{
			alternatives.push_back(MakeNode(Random, bRows, Theme, Depth + 1u));
		}
		(void)query.AnyOf(std::move(alternatives));
	}
	return query;
}

[[nodiscard]] SAssetQuery MakeQuery (uint64 Seed, bool& bOutRows)
{
	FRandom random(Seed);
	bOutRows = Chance(random, 30u);
	const STheme theme = bOutRows ? STheme { RowKeys, AssetTypes }
		: Chance(random, 75u) ? PickOne(random, Themes)
		: STheme { AssetKeys, AssetTypes };
	SAssetQuery query = MakeNode(random, bOutRows, theme, 0u);
	query.Records = bOutRows ? ERecordScope::Rows : Chance(random, 7u) ? ERecordScope::SubAssets : ERecordScope::Assets;
	if (Chance(random, 60u))
	{
		(void)query.OrderBy(theme.Keys[Pick(random, static_cast<uint32>(theme.Keys.size()))].Name, Chance(random, 50u));
	}
	if (Chance(random, 30u))
	{
		(void)query.Limit(Pick(random, 40u), Chance(random, 50u) ? Pick(random, 60u) : 0u);
	}
	return query;
}


// ---- The runtime's order, said again ----


// A record's place by a key: absent last, NaN too; numbers, then text by its fold and its bytes.
struct SPlace
{
	bool bAbsent = true;
	bool bText = false;
	bool bReal = false;
	int64 Number = 0;
	double Real = 0.0;
	FString Folded;
	FString Raw;
};


[[nodiscard]] int32 Compare (const SPlace& A, const SPlace& B, bool bAscending)
{
	if (A.bAbsent || B.bAbsent)
	{
		return static_cast<int32>(A.bAbsent) - static_cast<int32>(B.bAbsent);
	}
	int32 compared = 0;
	if (A.bText != B.bText)
	{
		compared = A.bText ? 1 : -1;
	}
	else if (A.bText)
	{
		compared = A.Folded != B.Folded ? (A.Folded < B.Folded ? -1 : 1)
			: A.Raw != B.Raw ? (A.Raw < B.Raw ? -1 : 1)
			: 0;
	}
	else if (!A.bReal && !B.bReal)
	{
		compared = (A.Number > B.Number) - (A.Number < B.Number);
	}
	else
	{
		const double a = A.bReal ? A.Real : static_cast<double>(A.Number);
		const double b = B.bReal ? B.Real : static_cast<double>(B.Number);
		compared = (a > b) - (a < b);
	}
	return bAscending ? compared : -compared;
}

[[nodiscard]] SPlace GetPlace (const CRegistryView& View, SRecordId Record, FStringView Key)
{
	SPlace place;
	ForEachColumnValue(View, Record, Key, [&place] (const STagValue& Value)
	{
		if (!place.bAbsent || (Value.Type == ETagType::Double && std::isnan(Value.AsDouble())))
		{
			return;   // the first value decides, and a multi-value key has no NaN here
		}
		place.bAbsent = false;
		place.bText = Value.Type == ETagType::Name || Value.Type == ETagType::String;
		place.bReal = Value.Type == ETagType::Double;
		place.Number = static_cast<int64>(Value.Bits);
		place.Real = place.bReal ? Value.AsDouble() : 0.0;
		place.Raw = Value.Text;
		place.Folded = Value.Text.FoldCase();
	});
	return place;
}


struct SAnswer
{
	uint64 Id = 0u;
	uint64 RowId = 0u;
	bool operator== (const SAnswer&) const = default;
	auto operator<=> (const SAnswer&) const = default;
};


struct STotals
{
	std::atomic<uint32> Compared = 0u;   // both answered
	std::atomic<uint32> Refused = 0u;    // neither compiled, with the same words
	std::atomic<uint32> Uncooked = 0u;   // COOK004
	std::atomic<uint32> NotEmpty = 0u;
	std::atomic<uint64> Hits = 0u;
};


// Every record's place by a key, by its number in the view; and by each key queries order by, read once: ordering a result
// reads it a few times.
using FKeyPlaces = std::map<uint32, SPlace>;
using FPlaces = std::map<FString, FKeyPlaces>;

[[nodiscard]] FKeyPlaces ReadPlaces (const CRegistryView& View, FStringView Key)
{
	FKeyPlaces places;
	View.ForEachRecord([&] (SRecordId Record)
	{
		places[Record.Value] = GetPlace(View, Record, Key);
		View.ForEachSubEntry(Record, [&] (SRecordId Sub) { places[Sub.Value] = GetPlace(View, Sub, Key); });
	});
	return places;
}

// What the runtime answers; false when it refuses the query, and why.
[[nodiscard]] bool AskRuntime (
	const CWorld& World,
	const SAssetQuery& Query,
	bool bRows,
	std::vector<SAnswer>& Out,
	SDiagnostic& OutError)
{
	Out.clear();
	if (bRows)
	{
		std::vector<SRowKey> rows;
		const bool bAnswered = RunCatalogQuery(World.Data.View, World.Catalog, Query, rows, OutError);
		for (const SRowKey& row : rows)
		{
			Out.push_back({ row.Table.Value, row.RowId });
		}
		return bAnswered;
	}
	std::vector<SAssetId64> ids;
	const bool bAnswered = RunCatalogQuery(World.Data.View, World.Catalog, Query, ids, OutError);
	for (const SAssetId64 id : ids)
	{
		Out.push_back({ id.Value, 0u });
	}
	return bAnswered;
}

// Compiles Query for the engine without its limit, which the runtime applies to what ships alone.
[[nodiscard]] bool CompileWhole (
	const CWorld& World,
	const SAssetQuery& Query,
	SCompiledQuery& Out,
	SDiagnostic& OutError)
{
	SAssetQuery whole = Query;
	whole.LimitCount = 0u;
	whole.OffsetCount = 0u;
	return World.View->Compile(whole, Out, &OutError);
}

// The engine's answer to Query, compiled without its limit (CompileWhole): what ships of it, in the runtime's order (Places: by
// the query's key, null when it has none), then the limit. Nullopt when a record of it is not in the view.
[[nodiscard]] std::optional<std::vector<SAnswer>> AskEngine (
	const CWorld& World,
	const SAssetQuery& Query,
	bool bRows,
	const SCompiledQuery& Compiled,
	const FKeyPlaces* Places,
	size_t* OutMatched = nullptr)
{
	const CRegistryView& view = *World.View;
	std::vector<SRecordId> records;
	(void)view.Run(Compiled, records);
	if (OutMatched != nullptr)
	{
		*OutMatched = records.size();
	}
	std::vector<std::pair<SAnswer, SRecordId>> hits;
	for (const SRecordId record : records)
	{
		SAssetData data;
		SAssetData file;
		if (!view.GetRecord(record, data)
			|| !view.GetRecord(record.IsSubEntry() ? view.GetOwner(record) : record, file))
		{
			return std::nullopt;
		}
		if (World.Shipped.contains(bRows ? file.Id64.Value : data.Id64.Value))
		{
			hits.push_back(
				{ bRows ? SAnswer { file.Id64.Value, data.Id.SubId } : SAnswer { data.Id64.Value, 0u }, record });
		}
	}
	std::sort(hits.begin(), hits.end(), [&] (const auto& A, const auto& B)
	{
		const int32 compared = Places != nullptr
			? Compare(Places->at(A.second.Value), Places->at(B.second.Value), Query.Order->bAscending)
			: 0;
		return compared != 0 ? compared < 0 : A.first < B.first;
	});
	const size_t begin = (std::min)(static_cast<size_t>(Query.OffsetCount), hits.size());
	const size_t end = Query.LimitCount != 0u ? (std::min)(begin + Query.LimitCount, hits.size()) : hits.size();
	std::vector<SAnswer> answer;
	for (size_t i = begin; i < end; ++i)
	{
		answer.push_back(hits[i].first);
	}
	return answer;
}

[[nodiscard]] size_t FindDifference (const std::vector<SAnswer>& A, const std::vector<SAnswer>& B)
{
	return static_cast<size_t>(std::mismatch(A.begin(), A.end(), B.begin(), B.end()).first - A.begin());
}

// A hit's path and ids.
[[nodiscard]] FString DescribeHit (const CWorld& World, const SAnswer& Hit)
{
	const CRegistryView& view = *World.View;
	SAssetData data;
	std::optional<SRecordId> record = view.Find(SAssetId64 { Hit.Id });
	if (record && Hit.RowId != 0u && view.GetRecord(*record, data))
	{
		record = view.Find(SAssetId { data.Id.Guid, Hit.RowId });
	}
	const bool bFound = record && view.GetRecord(*record, data);
	return FString::Format(
		"{} ({:016x}:{:016x})", bFound ? data.MountPath.View() : FStringView("no record"), Hit.Id, Hit.RowId);
}

// The first hit that Own has more often than Other, and how many such hits there are.
[[nodiscard]] FString DescribeOnlyIn (const CWorld& World, std::vector<SAnswer> Own, std::vector<SAnswer> Other)
{
	std::sort(Own.begin(), Own.end());
	std::sort(Other.begin(), Other.end());
	std::vector<SAnswer> only;
	std::set_difference(Own.begin(), Own.end(), Other.begin(), Other.end(), std::back_inserter(only));
	return only.empty()
		? FString("none")
		: FString::Format("{}, the first {}", only.size(), DescribeHit(World, only.front()));
}

/**
 * The first place where the two answers to one query differ, for a reader who has only this text: which hit each has there and
 * where that one stands in the other answer; the hits that one of them alone has (none: an order that is another one; one for
 * one: a hit that became another, and their ids tell how); and what the same query answers when it is asked again at once in
 * the same world, compiled anew and with its order read anew from the view. An executor that is wrong answers the same again
 * (so does a world that went wrong: then the seed passes in another run); where an answer is right the second time, a value
 * changed on its way: a race, or faulty memory. The caller fails whatever the second answers are.
 */
[[nodiscard]] FString DescribeDifference (
	const CWorld& World,
	const SAssetQuery& Query,
	bool bRows,
	const std::vector<SAnswer>& Runtime,
	const std::vector<SAnswer>& Expected)
{
	const size_t at = FindDifference(Runtime, Expected);
	const auto describe =
		[&] (const std::vector<SAnswer>& Own, const std::vector<SAnswer>& Other, FStringView OtherName)
	{
		if (at >= Own.size())
		{
			return FString("none");
		}
		const auto it = std::find(Other.begin(), Other.end(), Own[at]);
		return FString::Format(
			"{}, {} {}", DescribeHit(World, Own[at]),
			it != Other.end() ? FString::Format("hit {}", it - Other.begin()) : FString("no hit"), OtherName);
	};
	const auto again = [] (
		const std::vector<SAnswer>& First,
		const std::vector<SAnswer>& OtherFirst,
		const std::vector<SAnswer>& Second)
	{
		return Second == First ? FString("the same")
			: Second == OtherFirst ? FString("what the other answered the first time")
			: FString::Format("something else, from hit {} on", FindDifference(First, Second));
	};
	std::vector<SAnswer> runtime;
	SDiagnostic error;
	const bool bRuntime = AskRuntime(World, Query, bRows, runtime, error);
	const std::optional<FKeyPlaces> places =
		Query.Order ? std::optional<FKeyPlaces>(ReadPlaces(*World.View, Query.Order->Key)) : std::nullopt;
	SCompiledQuery compiled;
	const std::optional<std::vector<SAnswer>> expected = CompileWhole(World, Query, compiled, error)
		? AskEngine(World, Query, bRows, compiled, places ? &*places : nullptr)
		: std::nullopt;
	return FString::Format(
		"hit {}: at run time {}; expected {}.\n  Only at run time: {}; only expected: {}.\n  Asked again at once, the runtime "
		"answers {} and the engine {}.",
		at, describe(Runtime, Expected, "of the expected"), describe(Expected, Runtime, "at run time"),
		DescribeOnlyIn(World, Runtime, Expected), DescribeOnlyIn(World, Expected, Runtime),
		bRuntime ? again(Runtime, Expected, runtime) : FString::Format("with an error ({})", error.Message),
		expected ? again(Expected, Runtime, *expected) : FString("with an error or a record that is not there"));
}

FString RunOne (const CWorld& World, const FPlaces& Places, uint64 Seed, STotals& Totals)
{
	bool bRows = false;
	const SAssetQuery query = MakeQuery(Seed, bRows);

	std::vector<SAnswer> runtime;
	SDiagnostic runtimeError;
	const bool bRuntime = AskRuntime(World, query, bRows, runtime, runtimeError);

	SCompiledQuery compiled;
	SDiagnostic editorError;
	const bool bEditor = CompileWhole(World, query, compiled, editorError);
	if (!bRuntime)
	{
		if (runtimeError.Code == Cook004)
		{
			++Totals.Uncooked;
			const auto names = [&runtimeError] (FStringView Key) { return runtimeError.Message.Contains(Key); };
			return names("`Secret`") || names("`Cost`") || names("`Armor` is not cooked for `CatalogTest.Shield`")
					|| names("`$Labels`") || names("bare name") || names("ships")
					|| names("rows of `CatalogTest.PlainRow`")
				? FString()
				: FString::Format("refused for no reason: {}", runtimeError.Message);
		}
		++Totals.Refused;
		return !bEditor && editorError.Message == runtimeError.Message
			? FString()
			: FString::Format(
				"runtime: {}; editor: {}", runtimeError.Message,
				bEditor ? FStringView("compiles") : editorError.Message.View());
	}
	if (!bEditor)
	{
		return FString::Format("only the editor refuses it: {}", editorError.Message);
	}

	size_t matched = 0u;
	const std::optional<std::vector<SAnswer>> expected =
		AskEngine(World, query, bRows, compiled, query.Order ? &Places.at(query.Order->Key) : nullptr, &matched);
	if (!expected)
	{
		return "a record of the answer is not there";
	}
	++Totals.Compared;
	Totals.NotEmpty += expected->empty() ? 0u : 1u;
	Totals.Hits += expected->size();
	if (runtime == *expected)
	{
		return FString();
	}
	return FString::Format(
		"{} hit(s) at run time, {} expected of {} in the editor; {}", runtime.size(), expected->size(), matched,
		DescribeDifference(World, query, bRows, runtime, *expected));
}
}


TEST(CatalogQueryFuzzTest, TheRuntimeAnswersWhatTheQueryEngineAnswers)
{
	FRT_TEST_MEMORY_POOL();
	const CWorld world;
	ASSERT_TRUE(world.Types.IsRegistered());
	ASSERT_EQ(world.View->GetRecordCount(), 2000u);
	ASSERT_TRUE(world.Data.Errors.empty()) << world.Data.Errors.front().Diagnostic.Message.CStr();

	FPlaces places;
	for (const std::span<const SKey> keys : { std::span<const SKey>(AssetKeys), std::span<const SKey>(RowKeys) })
	{
		for (const SKey& key : keys)
		{
			if (!places.contains(FString(key.Name)))
			{
				places.emplace(FString(key.Name), ReadPlaces(*world.View, key.Name));
			}
		}
	}

	std::printf("[fuzz] %u queries, base seed %llu\n", QueryCount, static_cast<unsigned long long>(BaseSeed));
	STotals totals;
	std::atomic<uint32> next = 0u;
	std::mutex lock;
	std::vector<std::pair<uint64, FString>> failures;
	std::vector<std::thread> threads;
	for (uint32 t = 0u; t < 6u; ++t)
	{
		threads.emplace_back([&]
		{
			for (uint32 i = next++; i < QueryCount; i = next++)
			{
				if (FString failure = RunOne(world, places, BaseSeed + i, totals); !failure.IsEmpty())
				{
					const std::lock_guard guard(lock);
					failures.emplace_back(BaseSeed + i, std::move(failure));
				}
			}
		});
	}
	for (std::thread& thread : threads)
	{
		thread.join();
	}
	std::sort(failures.begin(), failures.end());
	std::printf(
		"[fuzz] %u compared (%u with hits, %llu hits), %u refused by both, %u not cooked, %zu failed\n",
		totals.Compared.load(), totals.NotEmpty.load(), static_cast<unsigned long long>(totals.Hits.load()),
		totals.Refused.load(), totals.Uncooked.load(), failures.size());
	for (size_t i = 0u; i < (std::min)(failures.size(), size_t(12u)); ++i)
	{
		bool bRows = false;
		ADD_FAILURE() << "seed " << failures[i].first << ": " << failures[i].second.CStr() << "\n  "
			<< MakeQuery(failures[i].first, bRows).Describe().CStr();
	}
	EXPECT_TRUE(failures.empty()) << failures.size() << " queries";
	// The queries say something: most compile, and many of those find something.
	EXPECT_GT(totals.Compared.load(), QueryCount / 2u);
	EXPECT_GT(totals.NotEmpty.load(), QueryCount / 5u);
	EXPECT_GT(totals.Refused.load(), QueryCount / 100u);
	EXPECT_GT(totals.Uncooked.load(), QueryCount / 100u);
}
