// The cooked runtime registry (Assets/Catalog/CookedRegistry.h, its writer Assets/Cook/CookedRegistryWriter.h, and the
// loose chunk source Assets/Io/LooseChunkSource.h; AssetManager-Design §5.10, §11.6; M6 decisions 33, 34; piece I6), in
// every configuration (Release mounts it at start-up). Invariants:
// - a registry written from a description mounts and answers every ICatalog query as described: ids in ascending order
//   (record index = slot index), types remapped by name onto this process's TypeIds, hard dependencies in their order,
//   paths and primary names under the portable fold (FormerPaths too), aliases, debug names; a table's row by its key
//   (byte for byte) through its derived id and the row-key aliases AppendRowKeyAliases gives a pinned or renamed row,
//   and "path#key" through the table's path, as dev's FindTableRow and FindByPath answer them; no row of a record that
//   is no table; CLooseChunkSource resolves each chunk in one lookup to its file range, the asset's file named by its
//   Header's index; the same description writes the same bytes in any record order, and CookId is the BLAKE3-160 of
//   CHUNKS;
// - the mount refuses a damaged header, a bad section checksum, a wrong target, a CookId CHUNKS does not hash to, an
//   unknown type and a changed SchemaHash, each with LOAD005 naming what failed, and is empty afterwards;
// - a child process whose TypeIds differ from the cooking process's remaps TYPES by name and refuses a changed
//   SchemaHash with LOAD005 naming the type (the unit half of V29, over a synthetic TYPES section);
// - the writer refuses two records with one id, two paths with one hash (COOK002) and a hard dependency on no record;
// - the tables runtime queries read (TYPETABLES, ROWTABLES, STRINGS) are the view they were written from, array by array, and
//   a query answers the same over both; bundles, primary names and the names from before answer as they were given, and a
//   package without path lookup has no path. The writer refuses bundle names of one hash (COOK002), a member that is no record
//   and a former name that is another asset's; the mount refuses a view of other records than the file's;
// - a table whose keys are not what this executable cooks - a meta::CookTag taken away or added, a computed tag gone or of
//   another type, meta::CookRowTags, a type that is primary no more - is refused with LOAD005 naming the type and the key, and so
//   is a cook without the table of a type that has such keys here; a type with cooked keys that this executable does not have is
//   passed over where no record names it, and refused where one does;
// - types out of order, and former names that are not each type's own run, are refused;
// - a hostile file is refused or read, never read past its end: every field of every section that is written set to values
//   that do not fit, and 10,000 random byte flips, each behind corrected checksums and with an inaccessible page after the last
//   byte; what mounts answers every lookup, a record's chunks, dependencies and name being its own whatever the ids say;
// - a cooked sub-asset (a texture's variant) is a record with its own chunks and "file#label" paths (its file's former path
//   with the label too); such a path resolves by the id its label gives, then by its own entry;
// - a registry of another format is refused with LOAD005, an older cook's naming FRT.bat package;
// - N records with every section filled mount within the design target (5 ms at 10k; FixtureSize(1000) in the normal suite,
//   the 10k fixture DISABLED_ for the nightly).
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <random>
#include <system_error>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/BenchmarkBudget.h"
#include "Assets/Catalog/CatalogTestTypes.h"
#include "Assets/Catalog/HandCatalogView.h"
#include "Assets/Cook/CatalogViewCompare.h"
#include "Assets/Query/QueryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/CatalogQuery.h"
#include "Assets/Catalog/CatalogViewBuilder.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Cook/CookedRegistryWriter.h"
#include "Assets/Cook/CookMembers.h"
#include "Assets/Io/LooseChunkSource.h"
#include "Assets/PrimaryAssetId.h"
#include "Assets/Registry/RegistryStore.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "Platform/VirtualMemory.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


namespace cookedregistrytest
{
// Registered in the cooking (parent) process only, first, so that the next type's TypeId differs from the child's.
struct SDevOnly
{
	int32 Value = 1;
};


// The type the records of the remap test have, registered in both processes.
struct SRemapped
{
	int32 Count = 2;
	float Scale = 0.5f;
};


// One type as this executable has it, and as others of the same layout have it: with a key less or more to cook.
struct SKeyed
{
	int32 Level = 1;
	int32 Price = 2;
};


struct SKeyedLess
{
	int32 Level = 1;
	int32 Price = 2;
};


struct SKeyedMore
{
	int32 Level = 1;
	int32 Price = 2;
};


struct SKeyedNoSum
{
	int32 Level = 1;
	int32 Price = 2;
};


struct SKeyedDevSum
{
	int32 Level = 1;
	int32 Price = 2;
};


struct SKeyedRealSum
{
	int32 Level = 1;
	int32 Price = 2;
};


struct SKeyedPrimary
{
	int32 Level = 1;
	int32 Price = 2;
};


struct SKeyedRow
{
	int32 Points = 1;
};


// Another type with a cooked key, which only one of two executables has.
struct SKeyedOther
{
	int32 Rank = 1;
};


struct SKeyedRowPlain
{
	int32 Points = 1;
};


template <typename T>
int32 Sum (const T& Item)
{
	return Item.Level + Item.Price;
}

template <typename T>
double RealSum (const T& Item)
{
	return Item.Level + Item.Price;
}


// The mount benchmark's asset and row type: six cooked keys each.
struct SBenchItem
{
	int32 Level = 1;
	int32 Price = 2;
	double Weight = 0.5;
	bool bRare = false;
	FString Title;
	FString Maker;
};


struct SBenchItemRow : SBenchItem
{};
}


FRT_DECLARE_TYPE(cookedregistrytest::SDevOnly, "CookTest.DevOnly");
FRT_REFLECT_STRUCT(cookedregistrytest::SDevOnly, meta::DataAsset)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_DECLARE_TYPE(cookedregistrytest::SRemapped, "CookTest.Remapped");
FRT_REFLECT_STRUCT(cookedregistrytest::SRemapped, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Scale)
FRT_REFLECT_END()

FRT_DECLARE_TYPE(cookedregistrytest::SKeyed, "CookTest.Keyed");
FRT_REFLECT_STRUCT(
	cookedregistrytest::SKeyed,
	meta::DataAsset,
	meta::ComputedTag<&cookedregistrytest::Sum<cookedregistrytest::SKeyed>>("Sum", meta::CookTag))
	FRT_FIELD(Level, meta::CookTag)
	FRT_FIELD(Price)
FRT_REFLECT_END()

FRT_DECLARE_TYPE(cookedregistrytest::SKeyedLess, "CookTest.Keyed");
FRT_REFLECT_STRUCT(
	cookedregistrytest::SKeyedLess,
	meta::DataAsset,
	meta::ComputedTag<&cookedregistrytest::Sum<cookedregistrytest::SKeyedLess>>("Sum", meta::CookTag))
	FRT_FIELD(Level)
	FRT_FIELD(Price)
FRT_REFLECT_END()

FRT_DECLARE_TYPE(cookedregistrytest::SKeyedMore, "CookTest.Keyed");
FRT_REFLECT_STRUCT(
	cookedregistrytest::SKeyedMore,
	meta::DataAsset,
	meta::ComputedTag<&cookedregistrytest::Sum<cookedregistrytest::SKeyedMore>>("Sum", meta::CookTag))
	FRT_FIELD(Level, meta::CookTag)
	FRT_FIELD(Price, meta::CookTag)
FRT_REFLECT_END()

FRT_DECLARE_TYPE(cookedregistrytest::SKeyedNoSum, "CookTest.Keyed");
FRT_REFLECT_STRUCT(cookedregistrytest::SKeyedNoSum, meta::DataAsset)
	FRT_FIELD(Level, meta::CookTag)
	FRT_FIELD(Price)
FRT_REFLECT_END()

FRT_DECLARE_TYPE(cookedregistrytest::SKeyedDevSum, "CookTest.Keyed");
FRT_REFLECT_STRUCT(
	cookedregistrytest::SKeyedDevSum,
	meta::DataAsset,
	meta::ComputedTag<&cookedregistrytest::Sum<cookedregistrytest::SKeyedDevSum>>("Sum"))
	FRT_FIELD(Level, meta::CookTag)
	FRT_FIELD(Price)
FRT_REFLECT_END()

FRT_DECLARE_TYPE(cookedregistrytest::SKeyedRealSum, "CookTest.Keyed");
FRT_REFLECT_STRUCT(
	cookedregistrytest::SKeyedRealSum,
	meta::DataAsset,
	meta::ComputedTag<&cookedregistrytest::RealSum<cookedregistrytest::SKeyedRealSum>>("Sum", meta::CookTag))
	FRT_FIELD(Level, meta::CookTag)
	FRT_FIELD(Price)
FRT_REFLECT_END()

FRT_DECLARE_TYPE(cookedregistrytest::SKeyedPrimary, "CookTest.Keyed");
FRT_REFLECT_STRUCT(
	cookedregistrytest::SKeyedPrimary,
	meta::Primary("TestKeyed"),
	meta::ComputedTag<&cookedregistrytest::Sum<cookedregistrytest::SKeyedPrimary>>("Sum", meta::CookTag))
	FRT_FIELD(Level, meta::CookTag)
	FRT_FIELD(Price)
FRT_REFLECT_END()

FRT_DECLARE_TYPE(cookedregistrytest::SKeyedRow, "CookTest.KeyedRow");
FRT_REFLECT_STRUCT(cookedregistrytest::SKeyedRow, meta::TableRow, meta::CookRowTags)
	FRT_FIELD(Points, meta::CookTag)
FRT_REFLECT_END()

FRT_DECLARE_TYPE(cookedregistrytest::SKeyedRowPlain, "CookTest.KeyedRow");
FRT_REFLECT_STRUCT(cookedregistrytest::SKeyedRowPlain, meta::TableRow)
	FRT_FIELD(Points, meta::CookTag)
FRT_REFLECT_END()

FRT_DECLARE_TYPE(cookedregistrytest::SKeyedOther, "CookTest.KeyedOther");
FRT_REFLECT_STRUCT(cookedregistrytest::SKeyedOther, meta::DataAsset)
	FRT_FIELD(Rank, meta::CookTag)
FRT_REFLECT_END()

FRT_DECLARE_TYPE(cookedregistrytest::SBenchItem, "CookTest.BenchItem");
FRT_REFLECT_STRUCT(cookedregistrytest::SBenchItem, meta::DataAsset)
	FRT_FIELD(Level, meta::CookTag)
	FRT_FIELD(Price, meta::CookTag)
	FRT_FIELD(Weight, meta::CookTag)
	FRT_FIELD(bRare, meta::CookTag)
	FRT_FIELD(Title, meta::CookTag)
	FRT_FIELD(Maker, meta::CookTag, meta::TagAsName)
FRT_REFLECT_END()

FRT_DECLARE_TYPE(cookedregistrytest::SBenchItemRow, "CookTest.BenchItemRow");
FRT_REFLECT_STRUCT(cookedregistrytest::SBenchItemRow, meta::TableRow, meta::CookRowTags)
	FRT_FIELD(Level, meta::CookTag)
	FRT_FIELD(Price, meta::CookTag)
	FRT_FIELD(Weight, meta::CookTag)
	FRT_FIELD(bRare, meta::CookTag)
	FRT_FIELD(Title, meta::CookTag)
	FRT_FIELD(Maker, meta::CookTag, meta::TagAsName)
FRT_REFLECT_END()


namespace
{
using cooked_registry::HashCookedText;

// A GUID of its own per index (version 4 bits set, as SGuid::NewRandom's).
SGuid MakeTestGuid (uint32 Index, uint32 Salt = 0x1C6u)
{
	SGuid guid;
	const uint64 a = hash::Xxh3_64(FString::Format("cooked registry test {} {}", Salt, Index).View());
	const uint64 b = a * 0x9E3779B97F4A7C15ull + Index;
	std::memcpy(guid.Bytes, &a, 8u);
	std::memcpy(guid.Bytes + 8u, &b, 8u);
	guid.Bytes[6] = static_cast<uint8>((guid.Bytes[6] & 0x0Fu) | 0x40u);
	guid.Bytes[8] = static_cast<uint8>((guid.Bytes[8] & 0x3Fu) | 0x80u);
	return guid;
}

SAssetId64 IdOf (uint32 Index)
{
	return MakeAssetId64(SAssetId { MakeTestGuid(Index), 0u });
}

FString PathOf (uint32 Index)
{
	return FString::Format("/Project/Дані/Ресурс {}.bin", Index);
}

/**
 * Count synthetic frt.Raw records (the fixture of the mount benchmark too: no builds, no chunk files): each with a Header
 * chunk at 0 and a Data chunk at 4096, its path and a former path, a hard dependency on the record before it, every tenth
 * one primary as Clip:Кліп<i>, every seventh one with an alias.
 */
SCookedRegistryDesc MakeSyntheticRegistry (uint32 Count, ETarget Target = GetCurrentTarget())
{
	SCookedRegistryDesc desc;
	desc.Target = Target;
	desc.Types.push_back(*DescribeCookedAssetType(EAssetTypeIndex::Raw));
	desc.Types.push_back(*DescribeCookedReflectedType(GetReflectedTypeOf(EAssetTypeIndex::Raw)));
	for (uint32 i = 0u; i < Count; ++i)
	{
		SCookedRecordDesc& record = desc.Records.emplace_back();
		record.Id = SAssetId { MakeTestGuid(i), 0u };
		record.AssetType = "frt.Raw";
		record.Type = "frt.Raw";
		record.DebugName = PathOf(i);
		record.Paths = { PathOf(i), FString::Format("/Project/Old/Ресурс {}.bin", i) };
		const FString header = FString::Format("header {}", i);
		record.Chunks.push_back(SCookedChunkDesc {
			EIoChunkKind::Header, EChunkCodec::None, 0u, header.Len(), header.Len(),
			hash::HashContent(header.View().AsBytes())
		});
		record.Chunks.push_back(SCookedChunkDesc {
			EIoChunkKind::Raw, EChunkCodec::Zstd, LooseChunkAlignment, 50u + i % 7u, 4000u + i,
			hash::HashContent(FString::Format("data {}", i).View().AsBytes())
		});
		if (i > 0u)
		{
			record.HardDependencies.emplace_back(IdOf(i - 1u), (i % 3u) == 0u);
		}
		if (i % 10u == 0u)
		{
			record.PrimaryAlias = "Clip";
			record.PrimaryName = FString::Format("Кліп{}", i);
		}
		if (i % 7u == 0u)
		{
			desc.Aliases.emplace_back(MakeAssetId64(SAssetId { MakeTestGuid(i, 0xA11Au), 0u }), IdOf(i));
		}
	}
	return desc;
}

std::vector<uint8> Write (const SCookedRegistryDesc& Desc, hash::SContentHash* OutCookId = nullptr)
{
	std::vector<uint8> bytes;
	FString error;
	EXPECT_TRUE(WriteCookedRegistry(Desc, bytes, OutCookId, &error)) << error.CStr();
	return bytes;
}

// The section's bytes as the file's table names them.
std::span<const uint8> SectionOf (std::span<const uint8> File, ECookedSection Section)
{
	const uint8* entry = File.data() + cooked_registry::HeaderFixedBytes
		+ static_cast<uint32>(Section) * cooked_registry::SectionEntryBytes;
	uint64 offset = 0u;
	uint64 size = 0u;
	std::memcpy(&offset, entry + 8, 8u);
	std::memcpy(&size, entry + 16, 8u);
	return File.subspan(static_cast<size_t>(offset), static_cast<size_t>(size));
}

// Rewrites the header hash after a test edited the header, so that only the check the test aims at can fail.
void FixHeaderHash (std::vector<uint8>& File)
{
	std::memset(File.data() + cooked_registry::HeaderHashOffset, 0, 8u);
	const uint64 hash = hash::Xxh3_64(std::span<const uint8>(File.data(), cooked_registry::HeaderBytes));
	std::memcpy(File.data() + cooked_registry::HeaderHashOffset, &hash, 8u);
}

// Rewrites a section's checksum in the table, then the header's, after a test edited the section's bytes.
void FixSectionHash (std::vector<uint8>& File, ECookedSection Section)
{
	uint8* entry = File.data() + cooked_registry::HeaderFixedBytes
		+ static_cast<uint32>(Section) * cooked_registry::SectionEntryBytes;
	const std::span<const uint8> bytes = SectionOf(File, Section);
	const uint64 hash = hash::Xxh3_64(bytes);
	std::memcpy(entry + 24, &hash, 8u);
	FixHeaderHash(File);
}

// Rewrites the CookId, the hash of CHUNKS, after a test edited that section; FixSectionHash after it.
void FixCookId (std::vector<uint8>& File)
{
	const hash::SContentHash cookId = hash::HashContent(SectionOf(File, ECookedSection::Chunks));
	std::memcpy(File.data() + 48, cookId.Bytes, hash::SContentHash::Size);
}


/**
 * A registry with every section filled, and the view it is written from: Count relics (a primary type with a cooked key of
 * every kind; some values absent) and as many gears, a sub-asset of the first gear, and four tables: rows with columns, rows
 * of ids alone, and an empty one of each; a type without an asset. Every relic has two bundles, every third a name it had
 * before.
 */
class CQueryableRegistry
{
public:
	static constexpr uint32 RowCount = 30u;

	explicit CQueryableRegistry (uint32 Count)
	{
		Desc.Target = GetCurrentTarget();
		Desc.View = nullptr;
		const reflect::TypeId tableType = GetReflectedTypeOf(EAssetTypeIndex::DataTable);
		for (const EAssetTypeIndex type : { EAssetTypeIndex::DataAsset, EAssetTypeIndex::DataTable })
		{
			Desc.Types.push_back(*DescribeCookedAssetType(type));
		}
		// Not the row types: the writer describes what only a table names.
		for (const reflect::TypeId type : { Types.Relic, Types.Gear, tableType })
		{
			Desc.Types.push_back(*DescribeCookedReflectedType(type));
		}
		for (uint32 i = 0u; i < Count; ++i)
		{
			AddRecord(GearOf(i), Types.Gear, FString::Format("/Project/Спорядження/Обладунок {}.frt", i));
			View.AddAsset(
				Types.Gear,
				{
					MakeAssetId64(GearOf(i)),
					FString::Format("Обладунок_{:02}", i),
					{
						{ "Armor", { STagValue::FromInt64(static_cast<int64>(i) - 3) } },
						{ "Weight", { STagValue::FromDouble(0.5 * i) } },
						{ "Vendor", { STagValue::FromName(i % 2u == 0u ? "Кузня" : "Smithy") } }
					}
				});

			SCookedRecordDesc& relic =
				AddRecord(RelicOf(i), Types.Relic, FString::Format("/Project/Реліквії/Корона {}.frt", i));
			relic.PrimaryAlias = "TestRelic";
			relic.PrimaryName = RelicName(i);
			relic.Flags = cooked_registry::RecordFlagPrimary;
			if (i % 3u == 0u)
			{
				relic.FormerNames = { FString::Format("Старий_{}", i), relic.PrimaryName.ToUpper() };   // the second is its own under the fold
			}
			relic.Bundles = {
				{ "UI", { MakeAssetId64(GearOf(i)), MakeAssetId64(GearOf(0u)), MakeAssetId64(GearOf(i)) } },
				{ "Світ", {} }
			};
			relic.HardDependencies = { { MakeAssetId64(GearOf(i)), false } };
			test::CHandCatalogView::FValues values = {
				{ "bCursed", { STagValue::FromBool(i % 2u == 0u) } },
				{ "Holder", { test::CHandCatalogView::Ref(MakeAssetId64(GearOf(i))) } },
				{ "Element", { test::CHandCatalogView::Enum(i % 3u) } }
			};
			if (i % 4u != 3u)
			{
				values.push_back({ "Title", { STagValue::FromString(FString::Format("Корона {}", i % 5u)) } });
			}
			if (i % 5u != 4u)
			{
				values.push_back({ "Power", { STagValue::FromDouble(0.25 * i) } });
				values.push_back({ "Worth", { STagValue::FromDouble(2.5 * i) } });
			}
			std::vector<STagValue> traits;
			for (uint32 t = 0u; t < i % 3u; ++t)
			{
				traits.push_back(STagValue::FromName(t == 0u ? "Давній" : "Bright"));
			}
			values.push_back({ "Traits", traits });
			View.AddAsset(
				Types.Relic,
				{ MakeAssetId64(RelicOf(i)), FString::Format("Корона {}", i), values, false, RelicName(i) });
		}
		View.AddType(Types.Helmet);   // cooked keys and no asset: a query over every gear asks for its keys too
		View.AddType(Types.Shield);
		AddRecord(Handle(), Types.Gear, "/Project/Спорядження/Обладунок 0.frt#part:Handle");
		View.AddAsset(Types.Gear, { MakeAssetId64(Handle()), "part:Handle", {}, true });
		for (uint32 t = 0u; t < 4u; ++t)
		{
			const reflect::TypeId rowType = t < 2u ? Types.StatRow : Types.PlainRow;
			SCookedRecordDesc& table =
				AddRecord(TableOf(t), tableType, FString::Format("/Project/Таблиці/Таблиця {}.frt", t));
			table.AssetType = "frt.DataTable";
			table.RowType = FString(GetTypeName(rowType));
			View.AddAsset(tableType, { MakeAssetId64(TableOf(t)), FString::Format("Таблиця_{}", t), {} });
			View.AddTable(MakeAssetId64(TableOf(t)), rowType);
			for (uint32 r = 0u; r < (t % 2u == 0u ? RowCount : 0u); ++r)
			{
				View.AddRow(
					MakeAssetId64(TableOf(t)), RowKey(r),
					{
						{ "Points", { STagValue::FromInt64(r) } },
						{ "Ratio", { STagValue::FromDouble(1.0 / (r + 1u)) } },
						{ "Title", { STagValue::FromString(FString::Format("Рядок {}", r % 4u)) } }
					},
					r % 7u == 0u ? 1000u + r : 0u);
			}
		}
		Desc.Types.push_back(*DescribeCookedReflectedType(Types.StatRow));
		Desc.Types.push_back(*DescribeCookedReflectedType(Types.PlainRow));
		Desc.View = &View.Finish();
	}

	[[nodiscard]] static SAssetId RelicOf (uint32 I) { return SAssetId { MakeTestGuid(I, 0x8E11Cu), 0u }; }
	[[nodiscard]] static SAssetId GearOf (uint32 I) { return SAssetId { MakeTestGuid(I, 0x6EA8u), 0u }; }
	[[nodiscard]] static SAssetId Handle () { return SAssetId { GearOf(0u).Guid, MakeSubId("part:Handle") }; }
	[[nodiscard]] static SAssetId TableOf (uint32 T) { return SAssetId { MakeTestGuid(T, 0x7AB1Eu), 0u }; }

	// Not in the order of their ids, nor of their names' bytes.
	[[nodiscard]] static FString RelicName (uint32 I)
	{
		return FString::Format("{}_{:02}", I % 2u == 0u ? "корона" : "Корона", I);
	}

	[[nodiscard]] static FString RowKey (uint32 R) { return FString::Format("Row_{}", R); }

	test::catalog::CCatalogTestTypes Types;
	SCookedRegistryDesc Desc;
	test::CHandCatalogView View;

private:
	SCookedRecordDesc& AddRecord (SAssetId Id, reflect::TypeId Type, FString Path)
	{
		SCookedRecordDesc& record = Desc.Records.emplace_back();
		record.Id = Id;
		record.AssetType = "frt.DataAsset";
		record.Type = FString(GetTypeName(Type));
		record.DebugName = Path;
		record.Paths = { std::move(Path) };
		record.Chunks.push_back(SCookedChunkDesc {
			EIoChunkKind::Header, EChunkCodec::None, 0u, 8u, 8u, hash::HashContent(FString("payload!").View().AsBytes())
		});
		return record;
	}
};


// A refusal: LOAD005, a message containing Expected, and nothing mounted.
::testing::AssertionResult Refuses (
	std::vector<uint8> Bytes,
	FStringView Expected,
	std::optional<ETarget> Target = GetCurrentTarget())
{
	CCookedRegistry registry;
	SCookedMountOptions options;
	options.Target = Target;
	SDiagnostic error;
	if (registry.MountBytes(std::move(Bytes), options, "test.bin", &error))
	{
		return ::testing::AssertionFailure() << "it mounted";
	}
	if (error.Code != Load005 || !error.Message.View().Contains(Expected) || registry.IsMounted()
		|| registry.GetRecordCount() != 0u)
	{
		return ::testing::AssertionFailure() << FormatDiagnosticCode(error.Code).CStr() << " " << error.Message.CStr();
	}
	return ::testing::AssertionSuccess();
}

std::filesystem::path MakeTempDir (FStringView Name)
{
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Кукінг 烹饪 {} {}", Name, platform::GetCurrentProcessId()).ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	return dir;
}
}


TEST(CookedRegistryTest, AWrittenRegistryMountsAndAnswersEveryCatalogQueryAsDescribed)
{
	constexpr uint32 Count = 40u;
	SCookedRegistryDesc desc = MakeSyntheticRegistry(Count);
	hash::SContentHash cookId;
	const std::vector<uint8> bytes = Write(desc, &cookId);
	ASSERT_FALSE(bytes.empty());

	// Deterministic: written again, and with the records in another order (seed printed), the same bytes.
	EXPECT_EQ(Write(desc), bytes);
	const uint32 seed = 0x1C6u;
	std::mt19937 random(seed);
	std::shuffle(desc.Records.begin(), desc.Records.end(), random);
	EXPECT_EQ(Write(desc), bytes) << "seed " << seed;
	EXPECT_EQ(cookId, hash::HashContent(SectionOf(bytes, ECookedSection::Chunks)));

	CCookedRegistry registry;
	SCookedMountOptions options;
	options.Target = GetCurrentTarget();
	SDiagnostic error;
	ASSERT_TRUE(registry.MountBytes(bytes, options, "test.bin", &error)) << error.Message.CStr();
	EXPECT_EQ(registry.GetTargetName(), GetTargetDesc(GetCurrentTarget()).Name);
	EXPECT_EQ(registry.GetCookId(), cookId);
	EXPECT_TRUE(registry.HasDebugNames());
	EXPECT_TRUE(registry.IsInitialScanComplete());
	ASSERT_EQ(registry.GetRecordCount(), Count);
	EXPECT_TRUE(std::is_sorted(registry.GetIds().begin(), registry.GetIds().end()));

	const reflect::TypeId rawType = GetReflectedTypeOf(EAssetTypeIndex::Raw);
	for (uint32 i = 0u; i < Count; ++i)
	{
		SCOPED_TRACE(FString::Format("record {}", i).CStr());
		const std::optional<SCatalogEntry> entry = registry.Find(IdOf(i));
		ASSERT_TRUE(entry.has_value());
		EXPECT_EQ(entry->AssetType, EAssetTypeIndex::Raw);
		EXPECT_EQ(entry->Type, rawType);
		EXPECT_EQ(entry->RowType, reflect::InvalidTypeId);
		EXPECT_EQ(entry->Index, registry.FindRecord(IdOf(i)).value_or(~0u));
		EXPECT_EQ(registry.GetIds()[entry->Index], IdOf(i).Value);
		EXPECT_EQ(registry.ResolveAlias(IdOf(i)), IdOf(i));

		std::vector<std::pair<SAssetId64, bool>> dependencies;
		registry.ForEachHardDependency(
			IdOf(i), [&] (SAssetId64 Target, bool bRow) { dependencies.emplace_back(Target, bRow); });
		if (i == 0u)
		{
			EXPECT_TRUE(dependencies.empty());
		}
		else
		{
			ASSERT_EQ(dependencies.size(), 1u);
			EXPECT_EQ(dependencies[0].first, IdOf(i - 1u));
			EXPECT_EQ(dependencies[0].second, (i % 3u) == 0u);
		}
		FString name;
		registry.GetDebugName(IdOf(i), name);
		EXPECT_EQ(name, PathOf(i));
		EXPECT_EQ(registry.ResolvePath(PathOf(i)), IdOf(i));
		EXPECT_EQ(registry.ResolvePath(FString::Format("/Project/Old/Ресурс {}.bin", i)), IdOf(i));
	}
	// The portable fold, ASCII and Cyrillic alike, and nothing for a path no record has.
	EXPECT_EQ(registry.ResolvePath("/PROJECT/ДАНІ/РЕСУРС 5.BIN"), IdOf(5u));
	EXPECT_EQ(registry.ResolvePath("/project/дані/ресурс 5.bin"), IdOf(5u));
	EXPECT_FALSE(registry.ResolvePath("/Project/Дані/Ресурс 5.bi").has_value());
	EXPECT_EQ(registry.ResolvePrimary("clip", "КЛІП30"), IdOf(30u));
	EXPECT_FALSE(registry.ResolvePrimary("Clip", "Кліп31").has_value());
	// Aliases resolve to their canonical id; an unknown id to none; Find never answers for an alias.
	const SAssetId64 alias = MakeAssetId64(SAssetId { MakeTestGuid(14u, 0xA11Au), 0u });
	EXPECT_EQ(registry.ResolveAlias(alias), IdOf(14u));
	EXPECT_FALSE(registry.Find(alias).has_value());
	EXPECT_FALSE(registry.ResolveAlias(SAssetId64 { 12345u }).IsValid());
	EXPECT_EQ(registry.GetAliasCount(), (Count + 6u) / 7u);
	// Only a table has rows (ARowResolves... covers tables).
	EXPECT_FALSE(registry.ResolveRow(IdOf(3u), "Rifle").has_value());
	EXPECT_FALSE(registry.ResolveRow(SAssetId64 { 12345u }, "Rifle").has_value());

	// The chunk table, through the loose chunk source: one lookup, the file named by its Header's index.
	ASSERT_EQ(registry.GetChunks().size(), 2u * Count);
	const std::filesystem::path content = FStringView("C:/Пакунок/Content").ToPath();
	CLooseChunkSource source(registry, content);
	const uint32 record = *registry.FindRecord(IdOf(9u));
	const auto [first, count] = registry.GetChunkRange(record);
	EXPECT_EQ(count, 2u);
	EXPECT_EQ(source.GetChunkCount(IdOf(9u)), 2u);
	SIoChunkLocation header;
	SIoChunkLocation data;
	ASSERT_TRUE(source.Resolve(SIoChunkId::Make(IdOf(9u), 0u, EIoChunkKind::Header), header));
	ASSERT_TRUE(source.Resolve(SIoChunkId::Make(IdOf(9u), 1u, EIoChunkKind::Bulk), data))
		<< "identity ignores the kind hint";
	EXPECT_EQ(header.FileIndex, first);
	EXPECT_EQ(data.FileIndex, first);
	EXPECT_EQ(header.Offset, 0u);
	EXPECT_EQ(data.Offset, LooseChunkAlignment);
	EXPECT_EQ(data.Codec, EChunkCodec::Zstd);
	EXPECT_EQ(data.StoredSize, 50u + 9u % 7u);
	EXPECT_EQ(data.RawSize, 4009u);
	EXPECT_EQ(data.RawHash, hash::HashContent(FString("data 9").View().AsBytes()));
	EXPECT_FALSE(data.IsMemory());
	EXPECT_FALSE(source.Resolve(SIoChunkId::Make(IdOf(9u), 2u, EIoChunkKind::Bulk), data));
	FString path;
	ASSERT_TRUE(source.OpenFile(header.FileIndex, path));
	EXPECT_EQ(path, FString::FromPath((content / GetLooseChunkPath(IdOf(9u)).ToPath()).make_preferred()));
	EXPECT_TRUE(GetLooseChunkPath(IdOf(9u)).View().EndsWith(FString::Format("{:016x}.chunk", IdOf(9u).Value).View()));
	EXPECT_FALSE(source.OpenFile(header.FileIndex + 1u, path)) << "only a Header's index names a file";
	EXPECT_FALSE(source.OpenFile(~0u, path));
	EXPECT_EQ(source.GetChunkCount(SAssetId64 { 12345u }), 0u);
	// A relative ContentDir is made absolute when the source is made: OpenFile's path is opened on a worker, whatever the
	// current directory is by then (IChunkSource promises an absolute path).
	const std::filesystem::path relativeContent = FStringView("Пакунок/Content").ToPath();
	CLooseChunkSource relative(registry, relativeContent);
	FString relativePath;
	ASSERT_TRUE(relative.OpenFile(header.FileIndex, relativePath));
	EXPECT_TRUE(relativePath.ToPath().is_absolute()) << relativePath.CStr();
	EXPECT_EQ(
		relativePath,
		FString::FromPath((std::filesystem::current_path() / relativeContent / GetLooseChunkPath(IdOf(9u)).ToPath())
			.make_preferred()));

	// The dump is deterministic and names every record.
	FString dumpA;
	FString dumpB;
	registry.DumpText(dumpA);
	CCookedRegistry again;
	ASSERT_TRUE(again.MountBytes(bytes, options, "test.bin", &error));
	again.DumpText(dumpB);
	EXPECT_EQ(dumpA, dumpB);
	EXPECT_TRUE(dumpA.Contains(PathOf(Count - 1u)));
}

TEST(CookedRegistryTest, ARowResolvesByItsKeyAPinnedRowThroughItsKeyAliasAndAKeyPathThroughItsTable)
{
	// A table beside three frt.Raw records: Підлога derived, Стіна renamed from Колона (it keeps Колона's id), Двері pinned to
	// Вікно's derived id while Вікно itself is pinned elsewhere, and an imported sub-asset's label.
	const SGuid tableGuid = MakeTestGuid(100u);
	const uint64 wallOld = MakeSubId("row:Колона");
	const std::vector<std::pair<FString, uint64>> rows = {
		{ "Підлога", MakeSubId("row:Підлога") },
		{ "Стіна", wallOld },
		{ "Вікно", 0x0123456789ABCDEFull },
		{ "Двері", MakeSubId("row:Вікно") },
		{ "mip:0", MakeSubId("mip:0") }
	};
	std::vector<std::pair<SAssetId64, SAssetId64>> aliases;
	AppendRowKeyAliases(tableGuid, rows, aliases);
	const auto rowId = [&] (uint64 SubId) { return MakeAssetId64(SAssetId { tableGuid, SubId }); };
	const std::vector<std::pair<SAssetId64, SAssetId64>> expected = {
		{ rowId(MakeSubId("row:Стіна")), rowId(wallOld) },
		{ rowId(MakeSubId("row:Двері")), rowId(MakeSubId("row:Вікно")) }
	};
	EXPECT_EQ(aliases, expected)
		<< "a derived row, a ':' label and a key whose derived id is another row's id get none";

	const test::catalog::CCatalogTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	SCookedRegistryDesc desc = MakeSyntheticRegistry(3u);
	desc.Types.push_back(*DescribeCookedAssetType(EAssetTypeIndex::DataTable));
	desc.Types.push_back(*DescribeCookedReflectedType(types.PlainRow));
	SCookedRecordDesc& table = desc.Records.emplace_back();
	table.Id = SAssetId { tableGuid, 0u };
	table.AssetType = FString(CAssetTypeRegistry::Get().Get(EAssetTypeIndex::DataTable).Name);
	table.RowType = "CatalogTest.PlainRow";
	table.Paths = { "/Project/Дані/Таблиця.frt" };
	const SAssetId64 tableId = MakeAssetId64(table.Id);
	desc.Aliases.insert(desc.Aliases.end(), aliases.begin(), aliases.end());
	test::CHandCatalogView view;
	for (uint32 i = 0u; i < 3u; ++i)
	{
		view.AddAsset(GetReflectedTypeOf(EAssetTypeIndex::Raw), { IdOf(i), FString::Format("Ресурс {}", i), {} });
	}
	for (const reflect::TypeId type : { types.Gear, types.Helmet, types.Shield, types.Relic, types.StatRow })
	{
		view.AddType(type);   // a cook has a table of each type with cooked keys
	}
	view.AddTable(tableId, types.PlainRow);
	for (const auto& [key, id] : rows)
	{
		if (!key.Contains(':'))
		{
			view.AddRow(tableId, key, {}, id);
		}
	}
	desc.View = &view.Finish();
	CCookedRegistry registry;
	SCookedMountOptions options;
	options.Target = GetCurrentTarget();
	SDiagnostic error;
	ASSERT_TRUE(registry.MountBytes(Write(desc), options, "test.bin", &error)) << error.Message.CStr();

	EXPECT_EQ(registry.ResolveRow(tableId, "Підлога"), rowId(MakeSubId("row:Підлога")));
	EXPECT_EQ(registry.ResolveRow(tableId, "Стіна"), rowId(wallOld))
		<< "a renamed or pinned row by its key, as FindTableRow finds it";
	EXPECT_EQ(registry.ResolveRow(tableId, "Двері"), rowId(MakeSubId("row:Вікно")));
	EXPECT_EQ(registry.ResolveRow(tableId, "Вікно"), rowId(0x0123456789ABCDEFull))
		<< "a key's own row, though another has the id it would derive";
	EXPECT_EQ(registry.ResolveRow(tableId, "Колона"), rowId(wallOld))
		<< "a key no row has: the row whose id it derives, which was called so";
	EXPECT_FALSE(registry.ResolveRow(tableId, "підлога").has_value()) << "row keys are case-sensitive";
	EXPECT_FALSE(registry.ResolveRow(tableId, "Дах").has_value()) << "a key of no row";
	EXPECT_FALSE(registry.ResolveRow(tableId, "mip:0").has_value()) << "a ':' label is no row key";
	EXPECT_FALSE(registry.ResolveRow(tableId, "").has_value());
	EXPECT_FALSE(registry.ResolveRow(IdOf(1u), "Підлога").has_value()) << "a Raw record has no rows";

	// "path#key": the file part under the fold, the key through ResolveRow; nothing for a sub-asset label, a file that is no
	// table, or a file no record has.
	EXPECT_EQ(registry.ResolvePath("/Project/Дані/Таблиця.frt"), tableId);
	EXPECT_EQ(registry.ResolvePath("/project/ДАНІ/таблиця.FRT#Стіна"), rowId(wallOld));
	EXPECT_EQ(registry.ResolvePath("/Project/Дані/Таблиця.frt#Підлога"), rowId(MakeSubId("row:Підлога")));
	EXPECT_FALSE(registry.ResolvePath("/Project/Дані/Таблиця.frt#Дах").has_value());
	EXPECT_FALSE(registry.ResolvePath("/Project/Дані/Таблиця.frt#mip:0").has_value());
	EXPECT_FALSE(registry.ResolvePath("/Project/Дані/Таблиця.frt#").has_value());
	EXPECT_FALSE(registry.ResolvePath(FString::Format("{}#Підлога", PathOf(1u)).View()).has_value());
	EXPECT_FALSE(registry.ResolvePath("/Project/Дані/Немає.frt#Підлога").has_value());
}

TEST(CookedRegistryTest, TheMountRefusesABadChecksumAWrongTargetACookIdMismatchAnUnknownTypeAndAChangedSchemaHash)
{
	const SCookedRegistryDesc desc = MakeSyntheticRegistry(12u);
	const std::vector<uint8> good = Write(desc);
	ASSERT_FALSE(good.empty());
	{
		CCookedRegistry registry;
		SCookedMountOptions options;
		options.Target = GetCurrentTarget();
		ASSERT_TRUE(registry.MountBytes(good, options, "test.bin"));
	}
	// A header byte changed (the target's name): the header's own checksum.
	{
		std::vector<uint8> bytes = good;
		bytes[20] ^= 0x20u;
		EXPECT_TRUE(Refuses(bytes, "header whose checksum"));
	}
	// A byte inside PATHS: that section's checksum, named.
	{
		std::vector<uint8> bytes = good;
		const std::span<const uint8> paths = SectionOf(bytes, ECookedSection::Paths);
		bytes[static_cast<size_t>(paths.data() - bytes.data()) + 3u] ^= 0x01u;
		EXPECT_TRUE(Refuses(bytes, "PATHS section whose checksum"));
	}
	// Cooked for the other target.
	{
		SCookedRegistryDesc other = desc;
		other.Target = GetCurrentTarget() == ETarget::Win64_D3D12 ? ETarget::Win64_Headless : ETarget::Win64_D3D12;
		EXPECT_TRUE(Refuses(Write(other), FString::Format("was cooked for {}", GetTargetDesc(other.Target).Name)));
		CCookedRegistry anyTarget;
		EXPECT_TRUE(anyTarget.MountBytes(Write(other), SCookedMountOptions {}, "test.bin"))
			<< "a tool that names no target mounts either";
	}
	// A CookId CHUNKS does not hash to (the header otherwise consistent).
	{
		std::vector<uint8> bytes = good;
		bytes[48] ^= 0xFFu;
		FixHeaderHash(bytes);
		EXPECT_TRUE(Refuses(bytes, "CookId"));
	}
	// A type this process does not register, and a reflected type whose cook SchemaHash changed.
	{
		SCookedRegistryDesc unknown = desc;
		unknown.Types[1].Name = "CookTest.Gone";
		for (SCookedRecordDesc& record : unknown.Records)
		{
			record.Type = "CookTest.Gone";
		}
		EXPECT_TRUE(Refuses(Write(unknown), "CookTest.Gone, which this executable does not register"));
	}
	{
		SCookedRegistryDesc changed = desc;
		changed.Types[1].SchemaHash.Bytes[0] ^= 0x5Au;
		EXPECT_TRUE(Refuses(Write(changed), "different frt.Raw layout (SchemaHash differs)"));
		SCookedMountOptions names;
		names.bRemapTypes = false;
		CCookedRegistry registry;
		EXPECT_TRUE(registry.MountBytes(Write(changed), names, "test.bin"))
			<< "a dump reads the names without remapping";
	}
	// A missing file is LOAD005 too.
	{
		const std::filesystem::path dir = MakeTempDir("відсутній");
		CCookedRegistry registry;
		SDiagnostic error;
		EXPECT_FALSE(registry.Mount(dir / "Content", GetCurrentTarget(), &error));
		EXPECT_EQ(error.Code, Load005);
		std::error_code ec;
		std::filesystem::remove_all(dir, ec);
	}
}

TEST(CookedRegistryTest, TheWriterRefusesTwoRecordsWithOneIdCollidingPathsAndADependencyOnNoRecord)
{
	std::vector<uint8> bytes;
	FString error;
	{
		SCookedRegistryDesc desc = MakeSyntheticRegistry(3u);
		desc.Records.push_back(desc.Records[1]);
		EXPECT_FALSE(WriteCookedRegistry(desc, bytes, nullptr, &error));
		EXPECT_TRUE(error.Contains("COOK002")) << error.CStr();
	}
	{
		SCookedRegistryDesc desc = MakeSyntheticRegistry(3u);
		desc.HashPath = [] (FStringView) -> uint64 { return 42u; };
		EXPECT_FALSE(WriteCookedRegistry(desc, bytes, nullptr, &error));
		EXPECT_TRUE(error.Contains("COOK002: the paths")) << error.CStr();
	}
	{
		// One path (under the fold) for two records is no hash collision: the caller decides who holds it.
		SCookedRegistryDesc desc = MakeSyntheticRegistry(3u);
		desc.Records[2].Paths.push_back(FString(PathOf(1u)).ToUpper());
		EXPECT_FALSE(WriteCookedRegistry(desc, bytes, nullptr, &error));
		EXPECT_TRUE(error.Contains("is given to two records") && !error.Contains("COOK002")) << error.CStr();
	}
	{
		SCookedRegistryDesc desc = MakeSyntheticRegistry(3u);
		desc.Records[2].HardDependencies.emplace_back(SAssetId64 { 77u }, false);
		EXPECT_FALSE(WriteCookedRegistry(desc, bytes, nullptr, &error));
		EXPECT_TRUE(error.Contains("no record of the cook")) << error.CStr();
	}
	{
		SCookedRegistryDesc desc = MakeSyntheticRegistry(3u);
		desc.Aliases.emplace_back(IdOf(1u), IdOf(2u));
		EXPECT_FALSE(WriteCookedRegistry(desc, bytes, nullptr, &error));
		EXPECT_TRUE(error.Contains("is the id of a record")) << error.CStr();
	}
}

TEST(CookedRegistryTest, TheTablesOfQueriesAreTheViewTheyWereWrittenFromAndTheOtherSectionsAnswerAsGiven)
{
	constexpr uint32 Count = 12u;
	const CQueryableRegistry source(Count);
	ASSERT_TRUE(source.Types.IsRegistered());
	const std::vector<uint8> bytes = Write(source.Desc);
	ASSERT_FALSE(bytes.empty());
	EXPECT_EQ(Write(source.Desc), bytes) << "deterministic";
	CCookedRegistry registry;
	SCookedMountOptions options;
	options.Target = GetCurrentTarget();
	SDiagnostic error;
	ASSERT_TRUE(registry.MountBytes(bytes, options, "test.bin", &error)) << error.Message.CStr();
	const SCatalogView& view = *registry.GetView();
	EXPECT_TRUE(test::IsSameView(*source.Desc.View, view));
	const uint64 revision = view.Revision;
	ASSERT_TRUE(registry.MountBytes(bytes, options, "test.bin"));
	EXPECT_NE(registry.GetView()->Revision, revision)
		<< "whoever keeps something of the last mount's view sees that it is gone";

	// A query answers the same over both, whichever holds the strings.
	for (const FStringView text : {
		FStringView("type:CatalogTest.Relic Power>=0.5 order:Title"),
		FStringView("type:CatalogTest.Relic Traits:давній"),
		FStringView("type:CatalogTest.Gear Vendor:КУЗНЯ order:Weight desc limit:3"),
		FStringView("type:CatalogTest.Relic Element:Fire bCursed:false"),
		FStringView("rows type:CatalogTest.StatRow Points>=7 order:Title desc")
	})
	{
		const std::optional<SAssetQuery> query = SAssetQuery::Parse(text, &error);
		ASSERT_TRUE(query.has_value()) << error.Message.CStr();
		if (query->Records == ERecordScope::Rows)
		{
			std::vector<SRowKey> built;
			std::vector<SRowKey> mounted;
			ASSERT_TRUE(RunCatalogQuery(*source.Desc.View, registry, *query, built, error)) << error.Message.CStr();
			ASSERT_TRUE(RunCatalogQuery(view, registry, *query, mounted, error)) << error.Message.CStr();
			EXPECT_FALSE(built.empty()) << FString(text).CStr();
			EXPECT_EQ(mounted, built) << FString(text).CStr();
			continue;
		}
		std::vector<SAssetId64> built;
		std::vector<SAssetId64> mounted;
		ASSERT_TRUE(RunCatalogQuery(*source.Desc.View, registry, *query, built, error)) << error.Message.CStr();
		ASSERT_TRUE(RunCatalogQuery(view, registry, *query, mounted, error)) << error.Message.CStr();
		EXPECT_FALSE(built.empty()) << FString(text).CStr();
		EXPECT_EQ(mounted, built) << FString(text).CStr();
	}

	// Rows by their keys: a table's of either kind, an empty table's none.
	const auto rowOf = [] (uint32 T, uint32 R)
	{
		return MakeAssetId64(SAssetId {
			CQueryableRegistry::TableOf(T).Guid, R % 7u == 0u ? 1000u + R : MakeRowId(CQueryableRegistry::RowKey(R))
		});
	};
	for (const uint32 table : { 0u, 2u })
	{
		for (uint32 r = 0u; r < CQueryableRegistry::RowCount; ++r)
		{
			EXPECT_EQ(
				registry.ResolveRow(MakeAssetId64(CQueryableRegistry::TableOf(table)), CQueryableRegistry::RowKey(r)),
				rowOf(table, r))
				<< table << " " << r;
		}
		EXPECT_FALSE(registry.ResolveRow(MakeAssetId64(CQueryableRegistry::TableOf(table)), "Row_99").has_value());
		EXPECT_FALSE(registry.ResolveRow(MakeAssetId64(CQueryableRegistry::TableOf(table + 1u)), "Row_1").has_value())
			<< "an empty table";
	}
	const std::optional<SCatalogEntry> emptyTable = registry.Find(MakeAssetId64(CQueryableRegistry::TableOf(3u)));
	ASSERT_TRUE(emptyTable.has_value());
	EXPECT_EQ(emptyTable->RowType, source.Types.PlainRow) << "an empty table's row type";

	// Primary names, with their old ones, which are no names of their own.
	std::vector<std::pair<FString, SAssetId64>> listed;
	registry.ForEachPrimary(
		"testrelic", [&listed] (FStringView Name, SAssetId64 Id) { listed.emplace_back(FString(Name), Id); });
	ASSERT_EQ(listed.size(), Count);
	for (uint32 i = 0u; i < Count; ++i)
	{
		const SAssetId64 relic = MakeAssetId64(CQueryableRegistry::RelicOf(i));
		EXPECT_EQ(listed[i], std::pair(CQueryableRegistry::RelicName(i), relic)) << "by the folded name: " << i;
		EXPECT_EQ(registry.ResolvePrimary("TestRelic", CQueryableRegistry::RelicName(i)), relic);
		EXPECT_EQ(
			registry.ResolvePrimary("TestRelic", FString::Format("СТАРИЙ_{}", i)),
			i % 3u == 0u ? std::optional(relic) : std::nullopt);
		SPrimaryAssetId primary;
		ASSERT_TRUE(registry.GetPrimaryId(relic, primary));
		EXPECT_EQ(primary.Name, CQueryableRegistry::RelicName(i));
		EXPECT_EQ(
			primary, SPrimaryAssetId::Parse(FString::Format("TestRelic:{}", CQueryableRegistry::RelicName(i)).View()));
		// Bundles: under the fold, each member once and by its id; one that has none is still one.
		std::vector<SAssetId64> members;
		const auto collect = [&members] (SAssetId64 Member) { members.push_back(Member); };
		std::vector<SAssetId64> expected {
			MakeAssetId64(CQueryableRegistry::GearOf(0u)), MakeAssetId64(CQueryableRegistry::GearOf(i))
		};
		std::sort(expected.begin(), expected.end());
		expected.erase(std::unique(expected.begin(), expected.end()), expected.end());
		EXPECT_TRUE(registry.ForEachBundleMember(relic, "ui", collect));
		EXPECT_EQ(members, expected);
		members.clear();
		EXPECT_TRUE(registry.ForEachBundleMember(relic, "СВІТ", collect));
		EXPECT_FALSE(registry.ForEachBundleMember(relic, "World", collect));
		EXPECT_TRUE(members.empty());
	}
	SPrimaryAssetId none;
	for (const SAssetId64 id : {
		MakeAssetId64(CQueryableRegistry::GearOf(1u)),
		MakeAssetId64(CQueryableRegistry::Handle()),
		SAssetId64 { 12345u }
	})
	{
		EXPECT_FALSE(registry.GetPrimaryId(id, none));
		EXPECT_FALSE(registry.ForEachBundleMember(id, "UI", [] (SAssetId64) {}));
	}

	// The dump has them all; and the paths, with a project that cooks none.
	FString dump;
	registry.DumpText(dump);
	const SAssetId64 relic0 = MakeAssetId64(CQueryableRegistry::RelicOf(0u));
	for (const FString& line : {
		FString::Format(
			"  TestRelic:корона_00 -> {:016x} (by a former name, {:016x})\n", relic0.Value, HashCookedText("Старий_0")),
		FString::Format("  {:016x} UI: {:016x}\n", relic0.Value, MakeAssetId64(CQueryableRegistry::GearOf(0u)).Value),
		FString::Format("  {:016x} Світ:\n", relic0.Value),
		FString::Format("  CatalogTest.Relic: {} assets\n", Count), FString(" Traits:Name[]"),
		FString(" Traits=Давній Traits=Bright"), FString(" Power=0.25"),
		FString::Format(
			"  {:016x} CatalogTest.StatRow: 30 rows\n", MakeAssetId64(CQueryableRegistry::TableOf(0u)).Value),
		FString::Format(
			"  {:016x} CatalogTest.PlainRow: 0 rows\n      ids alone\n",
			MakeAssetId64(CQueryableRegistry::TableOf(3u)).Value),
		FString::Format("      key {:016x} -> 00000000000003e8\n", MakeRowId("Row_0"))
	})
	{
		EXPECT_TRUE(dump.Contains(line.View())) << line.CStr();
	}
	EXPECT_TRUE(registry.HasPathLookup());
	EXPECT_FALSE(dump.Contains("no path lookup"));
	SCookedRegistryDesc pathless = source.Desc;
	pathless.bPathLookup = false;
	ASSERT_TRUE(registry.MountBytes(Write(pathless), options, "test.bin", &error)) << error.Message.CStr();
	EXPECT_FALSE(registry.HasPathLookup());
	EXPECT_FALSE(registry.ResolvePath("/Project/Реліквії/Корона 1.frt").has_value());
	dump.Clear();
	registry.DumpText(dump);
	EXPECT_TRUE(dump.Contains(", no path lookup\n"));
	EXPECT_TRUE(dump.Contains("CatalogTest.PlainRow: 0 rows"));

	// A file written without a view: no table, and an empty view rather than none.
	ASSERT_TRUE(registry.MountBytes(Write(MakeSyntheticRegistry(2u)), options, "test.bin", &error))
		<< error.Message.CStr();
	ASSERT_NE(registry.GetView(), nullptr);
	EXPECT_TRUE(registry.GetView()->Types.empty() && registry.GetView()->Rows.empty());
}

TEST(CookedRegistryTest, TheWriterAndTheMountRefuseBundlesNamesAndTablesThatDoNotFitTheRecords)
{
	CQueryableRegistry source(4u);
	ASSERT_TRUE(source.Types.IsRegistered());
	std::vector<uint8> bytes;
	FString error;
	const auto refused = [&] (const SCookedRegistryDesc& Desc, FStringView Why) -> ::testing::AssertionResult
	{
		error.Clear();
		if (WriteCookedRegistry(Desc, bytes, nullptr, &error) || !error.View().Contains(Why) || !bytes.empty())
		{
			return ::testing::AssertionFailure() << "'" << error.CStr() << "'";
		}
		return ::testing::AssertionSuccess();
	};
	const auto relicOf = [] (SCookedRegistryDesc& Desc, uint32 I) -> SCookedRecordDesc&
	{
		return *std::find_if(
			Desc.Records.begin(), Desc.Records.end(),
			[I] (const SCookedRecordDesc& Record) { return Record.Id == CQueryableRegistry::RelicOf(I); });
	};
	{
		SCookedRegistryDesc desc = source.Desc;
		desc.HashBundle = [] (FStringView) -> uint64 { return 42u; };
		EXPECT_TRUE(refused(desc, "COOK002: the bundle names"));
	}
	{
		SCookedRegistryDesc desc = source.Desc;
		relicOf(desc, 1u).Bundles[1].Members = { SAssetId64 { 77u } };
		EXPECT_TRUE(refused(desc, "which is no record of the cook"));
	}
	{
		SCookedRegistryDesc desc = source.Desc;
		relicOf(desc, 1u).Bundles.push_back({ "ui", {} });
		EXPECT_TRUE(refused(desc, "has the bundle"));
	}
	{
		SCookedRegistryDesc desc = source.Desc;
		relicOf(desc, 3u).FormerNames.push_back(CQueryableRegistry::RelicName(2u));
		EXPECT_TRUE(refused(desc, "COOK002: the primary names"));
	}
	{
		SCookedRegistryDesc desc = source.Desc;
		std::vector<SCatalogTable> types(desc.View->Types.begin(), desc.View->Types.end());
		types[0].SubAssets = {};
		const SCatalogView view { types, desc.View->Rows, desc.View->Strings, 1u };
		desc.View = &view;
		EXPECT_TRUE(refused(desc, "an array that does not fit its rows"));
	}
	// Another view's tables: the file is written, and the mount compares them with its records.
	{
		SCookedRegistryDesc desc = source.Desc;
		desc.Records.erase(std::find_if(
			desc.Records.begin(), desc.Records.end(),
			[] (const SCookedRecordDesc& Record) { return Record.Id == CQueryableRegistry::Handle(); }));
		EXPECT_TRUE(Refuses(Write(desc), "has a TYPETABLES section"));
	}
	{
		SCookedRegistryDesc desc = source.Desc;
		SCookedRecordDesc more = relicOf(desc, 0u);
		more.Id = CQueryableRegistry::RelicOf(100u);
		more.Paths.clear();
		more.PrimaryName.Clear();
		desc.Records.push_back(more);
		EXPECT_TRUE(Refuses(
			Write(desc),
			FString::Format("has a TYPETABLES section without the record {:016x}", MakeAssetId64(more.Id).Value)));
	}
	{
		SCookedRegistryDesc desc = source.Desc;
		const SCatalogView view { desc.View->Types, desc.View->Rows.first(3u), desc.View->Strings, 1u };
		desc.View = &view;
		EXPECT_TRUE(Refuses(Write(desc), "has a ROWTABLES section without the table"));
	}
	source.View.AddAsset(source.Types.Helmet, { SAssetId64 { 77u }, "Шолом", {} });
	source.Desc.View = &source.View.Finish();
	EXPECT_TRUE(
		Refuses(Write(source.Desc), "has a TYPETABLES section with 1 assets of CatalogTest.Helmet, and 0 records"));
}


namespace
{
// A cook by an executable that has T: an asset of it, or a table with one row of it.
template <typename T>
std::vector<uint8> WriteKeyed ()
{
	const test::CScopedTestTypes types { test::TypeDescOf<T>() };
	EXPECT_TRUE(types.IsRegistered());
	const reflect::TypeId type = test::CScopedTestTypes::Find<T>();
	const bool bRow = reflect::CTypeRegistry::Get().Get(type)->Role == reflect::ETypeRole::TableRow;
	SCookedRegistryDesc desc;
	desc.Target = GetCurrentTarget();
	desc.Types = {
		*DescribeCookedAssetType(EAssetTypeIndex::DataAsset), *DescribeCookedAssetType(EAssetTypeIndex::DataTable),
		*DescribeCookedReflectedType(type)
	};
	SCookedRecordDesc& record = desc.Records.emplace_back();
	record.Id = SAssetId { MakeTestGuid(1u, 0x4E1Eu), 0u };
	record.AssetType = bRow ? "frt.DataTable" : "frt.DataAsset";
	(bRow ? record.RowType : record.Type) = FString(GetTypeName(type));
	test::CHandCatalogView view;
	if (bRow)
	{
		view.AddTable(MakeAssetId64(record.Id), type);
		view.AddRow(MakeAssetId64(record.Id), "Row_1", { { "Points", { STagValue::FromInt64(1) } } });
	}
	else
	{
		view.AddAsset(type, { MakeAssetId64(record.Id), "Item", {} });
	}
	desc.View = &view.Finish();
	return Write(desc);
}

// ... and its package in an executable that has THere instead.
template <typename THere>
::testing::AssertionResult RefusesKeyed (const std::vector<uint8>& Bytes, FStringView Expected)
{
	const test::CScopedTestTypes types { test::TypeDescOf<THere>() };
	const ::testing::AssertionResult refused = Refuses(Bytes, Expected);
	return refused ? Refuses(Bytes, "; package the game again (FRT.bat package)") : refused;
}
}


TEST(CookedRegistryTest, TheMountRefusesATableWhoseKeysThisExecutableDoesNotCook)
{
	using namespace cookedregistrytest;
	const std::vector<uint8> keyed = WriteKeyed<SKeyed>();
	EXPECT_TRUE(RefusesKeyed<SKeyedLess>(
		keyed, "was cooked with other query keys of CookTest.Keyed than this executable's: Level is not cooked here"));
	EXPECT_TRUE(RefusesKeyed<SKeyedMore>(keyed, "it has no Price, which is cooked here"));
	EXPECT_TRUE(RefusesKeyed<SKeyedNoSum>(keyed, "Sum is no key here"));
	EXPECT_TRUE(RefusesKeyed<SKeyedDevSum>(keyed, "Sum is not cooked here"));
	EXPECT_TRUE(RefusesKeyed<SKeyedRealSum>(keyed, "Sum is Int64 there and Double here"));
	EXPECT_TRUE(RefusesKeyed<SKeyedPrimary>(keyed, "its assets are primary here"));
	EXPECT_TRUE(RefusesKeyed<SKeyed>(WriteKeyed<SKeyedPrimary>(), "its assets are not primary here"));
	EXPECT_TRUE(RefusesKeyed<SKeyedRowPlain>(
		WriteKeyed<SKeyedRow>(),
		"of CookTest.KeyedRow than this executable's: it has the rows', which are not cooked here"));
	EXPECT_TRUE(RefusesKeyed<SKeyedRow>(
		WriteKeyed<SKeyedRowPlain>(), "it has none for the rows, which meta::CookRowTags cooks here"));
	// The same type again, under another TypeId perhaps; and a tool that remaps nothing reads any of them.
	const test::CScopedTestTypes types { test::TypeDescOf<SKeyed>() };
	CCookedRegistry registry;
	SDiagnostic error;
	SCookedMountOptions options;
	options.Target = GetCurrentTarget();
	EXPECT_TRUE(registry.MountBytes(keyed, options, "test.bin", &error)) << error.Message.CStr();
	options.bRemapTypes = false;
	EXPECT_TRUE(registry.MountBytes(WriteKeyed<SKeyedRow>(), options, "test.bin", &error)) << error.Message.CStr();
	ASSERT_EQ(registry.GetView()->Rows.size(), 1u);
	EXPECT_EQ(registry.GetView()->Rows[0].Type, reflect::InvalidTypeId);
}

TEST(CookedRegistryTest, ACookedTypeThatThisExecutableDoesNotHaveIsPassedOverWhereNoRecordNamesIt)
{
	using namespace cookedregistrytest;
	const SAssetId item { MakeTestGuid(1u, 0x4E1Eu), 0u };
	const SAssetId other { MakeTestGuid(2u, 0x4E1Eu), 0u };
	std::vector<uint8> without;
	std::vector<uint8> with;
	{
		const test::CScopedTestTypes types { test::TypeDescOf<SKeyedOther>(), test::TypeDescOf<SKeyed>() };
		ASSERT_TRUE(types.IsRegistered());
		const reflect::TypeId keyedType = test::CScopedTestTypes::Find<SKeyed>();
		const reflect::TypeId otherType = test::CScopedTestTypes::Find<SKeyedOther>();
		SCookedRegistryDesc desc;
		desc.Target = GetCurrentTarget();
		desc.Types = {
			*DescribeCookedAssetType(EAssetTypeIndex::DataAsset), *DescribeCookedReflectedType(keyedType),
			*DescribeCookedReflectedType(otherType)
		};
		test::CHandCatalogView view;
		const auto add = [&] (const SAssetId& Id, reflect::TypeId Type, FStringView Key)
		{
			SCookedRecordDesc& record = desc.Records.emplace_back();
			record.Id = Id;
			record.AssetType = "frt.DataAsset";
			record.Type = FString(GetTypeName(Type));
			view.AddAsset(Type, { MakeAssetId64(Id), "Item", { { FString(Key), { STagValue::FromInt64(5) } } } });
		};
		add(item, keyedType, "Level");
		view.AddType(otherType);
		desc.View = &view.Finish();
		without = Write(desc);
		add(other, otherType, "Rank");
		desc.View = &view.Finish();
		with = Write(desc);
	}
	const test::CScopedTestTypes types { test::TypeDescOf<SKeyed>() };
	ASSERT_TRUE(types.IsRegistered());
	CCookedRegistry registry;
	SDiagnostic error;
	SCookedMountOptions options;
	options.Target = GetCurrentTarget();
	ASSERT_TRUE(registry.MountBytes(without, options, "test.bin", &error)) << error.Message.CStr();
	// The file has the type and its table, the view has neither.
	EXPECT_TRUE(std::any_of(registry.GetTypes().begin(), registry.GetTypes().end(), [] (const SCookedType& Type)
	{
		return Type.Name == "CookTest.KeyedOther" && Type.Type == reflect::InvalidTypeId;
	}));
	ASSERT_EQ(registry.GetView()->Types.size(), 1u);
	EXPECT_EQ(registry.GetView()->Types[0].Type, test::CScopedTestTypes::Find<SKeyed>());
	std::vector<SAssetId64> found;
	ASSERT_TRUE(RunCatalogQuery(
		*registry.GetView(), registry, *SAssetQuery::Parse("type:CookTest.Keyed Level=5"), found, error))
		<< error.Message.CStr();
	EXPECT_EQ(found, std::vector<SAssetId64> { MakeAssetId64(item) });
	FString dump;
	registry.DumpText(dump);
	EXPECT_TRUE(dump.Contains("CookTest.Keyed: 1 assets")) << dump.CStr();
	EXPECT_FALSE(dump.Contains("CookTest.KeyedOther: 0 assets")) << dump.CStr();

	EXPECT_TRUE(Refuses(with, "names the reflected type CookTest.KeyedOther, which this executable does not register"));
}

TEST(CookedRegistryTest, TheMountRefusesACookWithoutTheTableOfATypeThatThisExecutableCooksKeysOf)
{
	using namespace cookedregistrytest;
	const std::vector<uint8> keyed = WriteKeyed<SKeyed>();
	const std::vector<uint8> rows = WriteKeyed<SKeyedRow>();
	const std::vector<uint8> noView = Write(MakeSyntheticRegistry(2u));
	{
		const test::CScopedTestTypes types {
			test::TypeDescOf<SKeyed>(), test::TypeDescOf<SKeyedRow>(), test::TypeDescOf<SKeyedOther>()
		};
		ASSERT_TRUE(types.IsRegistered());
		EXPECT_TRUE(Refuses(rows, "was cooked with other query keys of CookTest.Keyed"));
	}
	{
		const test::CScopedTestTypes types { test::TypeDescOf<SKeyed>(), test::TypeDescOf<SKeyedOther>() };
		ASSERT_TRUE(types.IsRegistered());
		EXPECT_TRUE(Refuses(
			keyed,
			"was cooked with other query keys of CookTest.KeyedOther than this executable's: it has no Rank, which is cooked here"));
		EXPECT_TRUE(Refuses(keyed, "; package the game again (FRT.bat package)"));
		CCookedRegistry registry;
		SDiagnostic error;
		SCookedMountOptions options;
		options.Target = GetCurrentTarget();
		EXPECT_TRUE(registry.MountBytes(noView, options, "test.bin", &error))
			<< "written without a view: " << error.Message.CStr();
	}
	{
		const test::CScopedTestTypes types { test::TypeDescOf<SKeyed>(), test::TypeDescOf<SKeyedRow>() };
		ASSERT_TRUE(types.IsRegistered());
		EXPECT_TRUE(Refuses(
			keyed,
			"of CookTest.KeyedRow than this executable's: it has none for the rows, which meta::CookRowTags cooks here"));
	}
	{
		// Keys that no cook has are none to miss.
		const test::CScopedTestTypes types {
			test::TypeDescOf<SKeyed>(), test::TypeDescOf<SKeyedRowPlain>(), test::TypeDescOf<SRemapped>()
		};
		ASSERT_TRUE(types.IsRegistered());
		CCookedRegistry registry;
		SDiagnostic error;
		SCookedMountOptions options;
		options.Target = GetCurrentTarget();
		EXPECT_TRUE(registry.MountBytes(keyed, options, "test.bin", &error)) << error.Message.CStr();
	}
}

TEST(CookedRegistryTest, TheMountRefusesTypesOutOfOrderAndFormerNamesThatAreNotEachTypesOwn)
{
	CQueryableRegistry source(2u);
	ASSERT_TRUE(source.Types.IsRegistered());
	const std::vector<uint8> nameless = Write(source.Desc);
	for (SCookedTypeDesc& type : source.Desc.Types)
	{
		if (type.Kind == ECookedTypeKind::Reflected)
		{
			type.FormerNames = { FString::Format("{}.Old", type.Name), FString::Format("{}.Older", type.Name) };
		}
	}
	const std::vector<uint8> good = Write(source.Desc);
	ASSERT_FALSE(good.empty());
	CCookedRegistry registry;
	SDiagnostic error;
	SCookedMountOptions options;
	options.Target = GetCurrentTarget();
	ASSERT_TRUE(registry.MountBytes(good, options, "test.bin", &error)) << error.Message.CStr();
	uint32 withNames = 0u;
	for (const SCookedType& type : registry.GetTypes())
	{
		EXPECT_EQ(
			type.FormerNames.size(),
			type.Kind == ECookedTypeKind::Reflected && type.Name != "CatalogTest.Helmet"
					&& type.Name != "CatalogTest.Shield"
				? 2u
				: 0u)
			<< FString(type.Name).CStr();
		withNames += type.FormerNames.empty() ? 0u : 1u;
	}
	ASSERT_GE(withNames, 4u);
	const auto typesOf = [] (std::vector<uint8>& Bytes)
	{
		return const_cast<uint8*>(SectionOf(Bytes, ECookedSection::Types).data());
	};
	// The entries of two relatives of one kind, side by side: the records of each would be the other's.
	const std::span<const SCookedType> types = registry.GetTypes();
	const auto gear = std::find_if(
		types.begin(), types.end(), [] (const SCookedType& Type) { return Type.Name == "CatalogTest.Gear"; });
	ASSERT_NE(gear, types.end());
	const size_t gearAt = static_cast<size_t>(gear - types.begin()) * cooked_registry::TypeEntryBytes;
	{
		std::vector<uint8> bytes = nameless;
		uint8* const entry = typesOf(bytes) + gearAt;
		std::swap_ranges(entry, entry + cooked_registry::TypeEntryBytes, entry + cooked_registry::TypeEntryBytes);
		FixSectionHash(bytes, ECookedSection::Types);
		EXPECT_TRUE(Refuses(bytes, "has a malformed TYPES section: the types are not in order at CatalogTest.Gear"));
	}
	const auto formerOf = [&] (uint32 First, uint32 Count)
	{
		std::vector<uint8> bytes = good;
		uint8* const entry = typesOf(bytes) + gearAt;
		std::memcpy(entry + 20, &First, 4u);
		std::memcpy(entry + 24, &Count, 4u);
		FixSectionHash(bytes, ECookedSection::Types);
		return bytes;
	};
	uint32 first = 0u;
	std::memcpy(&first, SectionOf(good, ECookedSection::Types).data() + gearAt + 20, 4u);
	EXPECT_TRUE(Refuses(formerOf(first + 2u, 2u), "the former names of CatalogTest.Gear are not where they belong"))
		<< "the next type's";
	EXPECT_TRUE(Refuses(formerOf(first, 3u), "malformed TYPES section: the former names of"))
		<< "one of the next type's too";
	EXPECT_TRUE(Refuses(formerOf(first, 1u), "malformed TYPES section: the former names of")) << "one is nobody's";
	{
		// The last type's: nothing comes after it that would be out of place.
		std::vector<uint8> bytes = good;
		uint8* const entry = typesOf(bytes) + (types.size() - 1u) * cooked_registry::TypeEntryBytes;
		ASSERT_EQ(types.back().FormerNames.size(), 2u) << FString(types.back().Name).CStr();
		const uint32 one = 1u;
		std::memcpy(entry + 24, &one, 4u);
		FixSectionHash(bytes, ECookedSection::Types);
		EXPECT_TRUE(Refuses(bytes, "has a malformed TYPES section: its size does not fit its former names"));
	}
}


namespace
{
// Copies of a file that end at an inaccessible page, as near as their alignment allows: a read past the last byte crashes.
class CGuardedFile
{
public:
	explicit CGuardedFile (size_t InSize)
		: Size(InSize)
		, Committed((InSize + platform::GetPageSize() - 1u) / platform::GetPageSize() * platform::GetPageSize())
		, Memory(static_cast<uint8*>(platform::ReserveVirtual(Committed + platform::GetPageSize())))
	{
		bReady = Memory != nullptr && platform::CommitVirtual(Memory, Committed);
	}

	~CGuardedFile () { platform::ReleaseVirtual(Memory, Committed + platform::GetPageSize()); }
	CGuardedFile (const CGuardedFile&) = delete;
	CGuardedFile& operator= (const CGuardedFile&) = delete;

	[[nodiscard]] std::span<const uint8> Put (const std::vector<uint8>& File)
	{
		const uint64 aligned = (Size + cooked_registry::SectionAlignment - 1u) / cooked_registry::SectionAlignment
			* cooked_registry::SectionAlignment;
		uint8* const begin = Memory + (Committed - aligned);
		std::memcpy(begin, File.data(), Size);
		return { begin, Size };
	}

	bool bReady = false;

private:
	size_t Size;
	uint64 Committed;
	uint8* Memory;
};


// Whether the mounted file's view points into its own sections alone.
[[nodiscard]] bool LiesInItsSections (const SCatalogView& View, std::span<const uint8> File)
{
	const auto inside = [&File] (auto Values, ECookedSection Section)
	{
		const std::span<const uint8> section = SectionOf(File, Section);
		const uint8* const begin = reinterpret_cast<const uint8*>(Values.data());
		return begin >= section.data() && begin + Values.size_bytes() <= section.data() + section.size();
	};
	for (const std::span<const SCatalogTable> tables : { View.Types, View.Rows })
	{
		for (const SCatalogTable& table : tables)
		{
			const ECookedSection section =
				table.Owner.IsValid() ? ECookedSection::RowTables : ECookedSection::TypeTables;
			if (!inside(table.Ids, section)
				|| (table.Owner.IsValid() ? !inside(table.KeyIds, section) : !inside(table.SubAssets, section)))
			{
				return false;
			}
			for (const SCatalogColumn& column : table.Columns)
			{
				if (!inside(column.Cells, section) || !inside(column.Present, section)
					|| (column.bMultiValue && (!inside(column.Ranges, section) || !inside(column.Pool, section))))
				{
					return false;
				}
			}
		}
	}
	return inside(View.Strings, ECookedSection::Strings);
}

// Source's records with what it does not give them, so that no section is empty: a former path, a second chunk, a dependency on
// a row, and aliases - an asset's, a table's and a row's.
SCookedRegistryDesc MakeHostileSource (const CQueryableRegistry& Source)
{
	SCookedRegistryDesc desc = Source.Desc;
	for (SCookedRecordDesc& record : desc.Records)
	{
		record.Paths.push_back(
			FString::Format("/Project/Старе{}", record.Paths.front().View().RightChop(FStringView("/Project").Len())));
		record.Chunks.push_back(SCookedChunkDesc {
			EIoChunkKind::Raw, EChunkCodec::Zstd, LooseChunkAlignment, 50u, 4000u,
			hash::HashContent(record.DebugName.View().AsBytes())
		});
	}
	desc.Records.front().HardDependencies.emplace_back(MakeAssetId64(CQueryableRegistry::TableOf(0u)), true);
	desc.Aliases = {
		{ MakeAssetId64(SAssetId { MakeTestGuid(1u, 0xA11Au), 0u }), MakeAssetId64(CQueryableRegistry::RelicOf(1u)) },
		{ MakeAssetId64(SAssetId { MakeTestGuid(2u, 0xA11Au), 0u }), MakeAssetId64(CQueryableRegistry::TableOf(0u)) },
		{
			MakeAssetId64(SAssetId { MakeTestGuid(2u, 0xA11Au), 1000u }),
			MakeAssetId64(SAssetId { CQueryableRegistry::TableOf(0u).Guid, 1000u })
		}
	};
	return desc;
}


// Mounts hostile files and reads all that a game or a tool can ask of the ones that mount.
class CHostileReader
{
public:
	explicit CHostileReader (size_t FileSize)
		: Guarded(FileSize)
	{
		for (const FStringView text : {
			FStringView("type:CatalogTest.Relic Title:корона order:Power desc"),
			FStringView("type:CatalogTest.Gear Vendor!=smithy order:Vendor"),
			FStringView("type:CatalogTest.Relic Traits:bright order:$PrimaryName"),
			FStringView("rows type:CatalogTest.StatRow Points>=3 order:Title")
		})
		{
			Queries.push_back(*SAssetQuery::Parse(text));
		}
	}

	void Read (const std::vector<uint8>& File)
	{
		ASSERT_TRUE(Guarded.bReady);
		CCookedRegistry registry;
		SCookedMountOptions options;
		options.Target = GetCurrentTarget();
		SDiagnostic error;
		const std::span<const uint8> bytes = Guarded.Put(File);
		if (!registry.MountMemory(bytes, options, "hostile.bin", &error))
		{
			ASSERT_EQ(error.Code, Load005);
			++Refused;
			return;
		}
		++Mounted;
		ASSERT_TRUE(LiesInItsSections(*registry.GetView(), bytes));
		ReadRecords(registry, bytes);
		if (::testing::Test::HasFatalFailure())
		{
			return;
		}
		SDiagnostic ignored;
		for (const SAssetQuery& query : Queries)
		{
			std::vector<SAssetId64> ids;
			std::vector<SRowKey> rows;
			bAnswered = query.Records == ERecordScope::Rows
				? RunCatalogQuery(*registry.GetView(), registry, query, rows, ignored)
				: RunCatalogQuery(*registry.GetView(), registry, query, ids, ignored);
			Answers += ids.size() + rows.size();
			ASSERT_TRUE(Mounted > 1u || (bAnswered && ids.size() + rows.size() > 0u))
				<< "the good file: " << ignored.Message.CStr();
		}
		registry.ForEachPrimary(
			"TestRelic", [&] (FStringView Name, SAssetId64 Id) { Answers += Name.Len() + Id.Value % 2u; });
		for (const uint64 id : registry.GetIds())
		{
			SPrimaryAssetId primary;
			Answers += registry.GetPrimaryId(SAssetId64 { id }, primary) ? primary.Name.Len() : 0u;
			registry.ForEachBundleMember(
				SAssetId64 { id }, "UI", [&] (SAssetId64 Member) { Answers += Member.Value % 2u; });
			Answers += registry.ResolveRow(SAssetId64 { id }, "Row_7").has_value() ? 1u : 0u;
		}
		if (Mounted % 8u == 1u)
		{
			FString dump;
			registry.DumpText(dump);
			Answers += dump.Len();
		}
	}

	uint32 Refused = 0u;
	uint32 Mounted = 0u;
	uint64 Answers = 0u;   // so that nothing read is optimized away
	bool bAnswered = false;

private:
	// What IDS, RECORDS, CHUNKS, HARDDEPS, ALIASES, PATHS and NAMES answer: a record's chunks, dependencies and name lie in what
	// was read, and are the record's alone, whatever ids they hold.
	void ReadRecords (const CCookedRegistry& Registry, std::span<const uint8> File)
	{
		const std::span<const SCookedChunk> chunks = Registry.GetChunks();
		const std::span<const uint8> names = SectionOf(File, ECookedSection::Names);
		const CLooseChunkSource source(Registry, FStringView("C:/Пакунок/Content").ToPath());
		uint64 chunkCount = 0u;
		uint64 dependencyCount = 0u;
		for (uint32 r = 0u; r < Registry.GetRecordCount(); ++r)
		{
			const SAssetId64 id { Registry.GetIds()[r] };
			const std::optional<SCatalogEntry> entry = Registry.Find(id);
			const std::optional<SAssetId> asset = Registry.FindAssetId(id);
			ASSERT_TRUE(
				entry && entry->Index == r && asset && MakeAssetId64(*asset) == id && Registry.ResolveAlias(id) == id)
				<< "record " << r;
			const auto [first, count] = Registry.GetChunkRange(r);
			ASSERT_TRUE(count <= chunks.size() && first <= chunks.size() - count)
				<< "record " << r << ": chunks " << first << ", " << count;
			for (uint32 c = first; c < first + count; ++c)
			{
				SIoChunkLocation location;
				ASSERT_TRUE(
					chunks[c].Id.GetAssetId() == id && Registry.FindChunk(chunks[c].Id) == std::optional<uint32>(c))
					<< "chunk " << c;
				ASSERT_TRUE(source.Resolve(chunks[c].Id, location) && location.FileIndex == first) << "chunk " << c;
			}
			chunkCount += count;
			Registry.ForEachHardDependency(id, [&] (SAssetId64 Target, bool bRow)
			{
				++dependencyCount;
				Answers += Registry.Find(Registry.ResolveAlias(Target)) ? 1u : bRow ? 2u : 0u;
			});
			const FStringView name = Registry.GetDebugNameOf(r);
			const uint8* const text = reinterpret_cast<const uint8*>(name.GetData());
			ASSERT_TRUE(name.IsEmpty() || (text >= names.data() && text + name.Len() <= names.data() + names.size()))
				<< "the name of record " << r;
			FString copy;
			Registry.GetDebugName(id, copy);
			Answers += copy.Len();
		}
		ASSERT_EQ(chunkCount, chunks.size());
		ASSERT_EQ(dependencyCount, Registry.GetHardDependencyCount());
		for (uint32 i = 0u; i < Registry.GetAliasCount(); ++i)
		{
			const auto [alias, canonical] = Registry.GetAlias(i);
			ASSERT_EQ(Registry.ResolveAlias(alias), Registry.FindRecord(alias) ? alias : canonical);
			Answers += Registry.Find(canonical) ? 1u : 0u;
			Answers += Registry.ResolveRow(alias, "Row_7") ? 1u : 0u;
		}
		for (uint32 i = 0u; i < Registry.GetPathCount(); ++i)
		{
			Answers += Registry.Find(Registry.GetPath(i).second) ? 1u : 0u;
		}
		for (const FStringView path : {
			FStringView("/Project/Реліквії/Корона 1.frt"), FStringView("/Project/Старе/Реліквії/Корона 2.frt"),
			FStringView("/Project/Спорядження/Обладунок 0.frt#part:Handle"),
			FStringView("/Project/Спорядження/Обладунок 0.frt#PART:handle"),
			FStringView("/Project/Таблиці/Таблиця 0.frt#Row_7"),
			FStringView("/Project/Старе/Таблиці/Таблиця 0.frt#Row_8")
		})
		{
			const std::optional<SAssetId64> found = Registry.ResolvePath(path);
			Answers += found && Registry.Find(*found) ? 1u : 0u;
			ASSERT_TRUE(Mounted > 1u || found) << "the good file: " << FString(path).CStr();
		}
	}

	CGuardedFile Guarded;
	std::vector<SAssetQuery> Queries;
};


constexpr ECookedSection HostileSections[] = {
	ECookedSection::Ids, ECookedSection::Records, ECookedSection::Chunks, ECookedSection::HardDeps,
	ECookedSection::Aliases, ECookedSection::Paths, ECookedSection::Names, ECookedSection::Bundles,
	ECookedSection::Types, ECookedSection::TypeTables, ECookedSection::RowTables, ECookedSection::Primary,
	ECookedSection::Strings
};
}


TEST(CookedRegistryTest, AFileWithAnyOffsetOrCountChangedIsRefusedOrReadWithinItsBytes)
{
	const CQueryableRegistry source(6u);
	ASSERT_TRUE(source.Types.IsRegistered());
	const std::vector<uint8> good = Write(MakeHostileSource(source));
	ASSERT_FALSE(good.empty());
	CHostileReader reader(good.size());
	reader.Read(good);
	ASSERT_EQ(reader.Mounted, 1u);
	const auto change = [&] (size_t At, ECookedSection Section, bool bHeader, uint32 Width = 4u)
	{
		uint32 value = 0u;
		std::memcpy(&value, good.data() + At, Width);
		for (uint32 other : {
			0u, 1u, 7u, value + 1u, value - 1u, value + 8u, value - 8u, value + 48u, value * 2u, 0x7FFFFFFFu,
			0x80000000u, 0xFFFFFFF8u, 0xFFFFFFFFu, static_cast<uint32>(good.size())
		})
		{
			other &= Width == 2u ? 0xFFFFu : 0xFFFFFFFFu;
			if (other == value)
			{
				continue;
			}
			std::vector<uint8> bytes = good;
			std::memcpy(bytes.data() + At, &other, Width);
			if (Section == ECookedSection::Chunks)
			{
				FixCookId(bytes);
			}
			bHeader ? FixHeaderHash(bytes) : FixSectionHash(bytes, Section);
			reader.Read(bytes);
			if (::testing::Test::HasFatalFailure())
			{
				ADD_FAILURE() << "byte " << At << " of the file, " << Width << " bytes, " << value << " -> " << other;
				return;
			}
		}
	};
	// Every u32 of the records, their columns, chunks, dependencies, aliases and paths (an id or a hash is two), of the tables'
	// entries and columns (an offset is two), of the bundles' members, the types and the primary names, and every string's length.
	for (const ECookedSection kind : HostileSections)
	{
		const std::span<const uint8> section = SectionOf(good, kind);
		const size_t begin = static_cast<size_t>(section.data() - good.data());
		ASSERT_FALSE(section.empty()) << "section " << static_cast<uint32>(kind);
		if (kind == ECookedSection::Strings || kind == ECookedSection::Names)
		{
			for (size_t at = 0u; at + 4u <= section.size();)
			{
				change(begin + at, kind, false);
				uint32 length = 0u;
				std::memcpy(&length, section.data() + at, 4u);
				at += 4u + length;
				ASSERT_FALSE(HasFatalFailure());
			}
			continue;
		}
		size_t size = section.size();
		if (kind == ECookedSection::TypeTables || kind == ECookedSection::RowTables)
		{
			// Up to the first array, which the first table's IdsAt names.
			const size_t entry = kind == ECookedSection::RowTables ? 32u : 24u;
			std::memcpy(&size, section.data() + entry, 8u);
			ASSERT_LT(size, section.size());
		}
		for (size_t at = 0u; at + 4u <= size; at += 4u)
		{
			change(begin + at, kind, false);
			ASSERT_FALSE(HasFatalFailure());
		}
		for (size_t at = 0u; kind == ECookedSection::Records && at + 2u <= size; at += 2u)
		{
			change(begin + at, kind, false, 2u);   // its types, flags and chunk counts are u16
			ASSERT_FALSE(HasFatalFailure());
		}
	}
	// The section table: counts, offsets, sizes.
	for (size_t at = cooked_registry::HeaderFixedBytes; at < cooked_registry::HeaderBytes; at += 4u)
	{
		if ((at - cooked_registry::HeaderFixedBytes) % cooked_registry::SectionEntryBytes < 24u)
		{
			change(at, ECookedSection::Ids, true);
		}
	}
	// The records' and the chunks' counts as the header and the sections have them, which agree: the sections' sizes are left to
	// say that there are no more.
	for (const auto& [fixed, first, last] : {
		std::tuple(72u, ECookedSection::Ids, ECookedSection::Records),
		std::tuple(80u, ECookedSection::Chunks, ECookedSection::Chunks)
	})
	{
		uint32 value = 0u;
		std::memcpy(&value, good.data() + fixed, 4u);
		for (const uint32 other :
			{ 0u, value - 1u, value + 1u, value + 2u, value * 2u, 0x10000000u, 0x7FFFFFFFu, 0xFFFFFFFFu })
		{
			std::vector<uint8> bytes = good;
			std::memcpy(bytes.data() + fixed, &other, 4u);
			for (const ECookedSection kind : { first, last })
			{
				std::memcpy(
					bytes.data() + cooked_registry::HeaderFixedBytes
						+ static_cast<uint32>(kind) * cooked_registry::SectionEntryBytes + 4u,
					&other, 4u);
			}
			FixHeaderHash(bytes);
			reader.Read(bytes);
			ASSERT_FALSE(HasFatalFailure())
				<< "the header's u32 at " << fixed << " and its sections': " << value << " -> " << other;
		}
	}
	std::printf(
		"[hostile] %u changed fields: %u refused, %u read\n", reader.Refused + reader.Mounted, reader.Refused,
		reader.Mounted);
	EXPECT_GT(reader.Refused, reader.Mounted);
	EXPECT_NE(reader.Answers, 0u);
}

TEST(CookedRegistryTest, TenThousandRandomByteFlipsAreRefusedOrReadWithinTheFile)
{
	const CQueryableRegistry source(6u);
	ASSERT_TRUE(source.Types.IsRegistered());
	const std::vector<uint8> good = Write(MakeHostileSource(source));
	ASSERT_FALSE(good.empty());
	CHostileReader reader(good.size());
	reader.Read(good);
	ASSERT_FALSE(HasFatalFailure());
	constexpr uint32 seed = 0x20261224u;
	std::mt19937 random(seed);
	std::vector<uint8> bytes = good;
	for (uint32 i = 0u; i < 10000u; ++i)
	{
		const ECookedSection kind = HostileSections[random() % std::size(HostileSections)];
		const std::span<const uint8> section = SectionOf(good, kind);
		const size_t at = static_cast<size_t>(section.data() - good.data()) + random() % section.size();
		bytes[at] ^= static_cast<uint8>(1u + random() % 255u);
		if (kind == ECookedSection::Chunks)
		{
			FixCookId(bytes);
		}
		FixSectionHash(bytes, kind);
		reader.Read(bytes);
		ASSERT_FALSE(HasFatalFailure()) << "seed " << seed << ", flip " << i << ", byte " << at;
		std::memcpy(bytes.data(), good.data(), cooked_registry::HeaderBytes);
		bytes[at] = good[at];
	}
	std::printf("[hostile] 10000 flips: %u refused, %u read\n", reader.Refused, reader.Mounted);
	EXPECT_GT(reader.Refused, 1000u);
	EXPECT_GT(reader.Mounted, 1000u);
}

// A cooked sub-asset - a texture's `variant:Linear` - is a record like any other (its SubId, its own chunks, its own PATHS
// entries): beside its texture it mounts, Find answers it as an frt.Texture, its chunks are its own (the loose chunk source
// names its own chunk file), its "file#label" path resolves to it under the fold, its file's former path with the label too,
// a label the cook has no record of resolves to nothing (never to a row of the file), and the dump shows its SubId.
TEST(CookedRegistryTest, ACookedSubAssetIsARecordWithItsOwnChunksAndItsOwnFileHashLabelPaths)
{
	constexpr FStringLiteral File = "/Project/Текстури/Камінь Rock.png";
	constexpr FStringLiteral Former = "/Project/Старі/Камінь.png";
	const SAssetId texture { MakeTestGuid(1u, 0x7E57u), 0u };
	const SAssetId variant { texture.Guid, MakeSubId("variant:Linear") };
	SCookedRegistryDesc desc = MakeSyntheticRegistry(3u);
	desc.Types.push_back(*DescribeCookedAssetType(EAssetTypeIndex::Texture));
	const std::optional<SCookedTypeDesc> reflected =
		DescribeCookedReflectedType(GetReflectedTypeOf(EAssetTypeIndex::Texture));
	ASSERT_TRUE(reflected.has_value());
	desc.Types.push_back(*reflected);
	const auto add = [&] (const SAssetId& Id, std::vector<FString> Paths, FStringView Header, FStringView Bulk)
	{
		SCookedRecordDesc& record = desc.Records.emplace_back();
		record.Id = Id;
		record.AssetType = "frt.Texture";
		record.Type = reflected->Name;
		record.DebugName = Paths.front();
		record.Paths = std::move(Paths);
		record.Chunks.push_back(SCookedChunkDesc {
			EIoChunkKind::Header, EChunkCodec::None, 0u, Header.Len(), Header.Len(), hash::HashContent(Header.AsBytes())
		});
		record.Chunks.push_back(SCookedChunkDesc {
			EIoChunkKind::Bulk, EChunkCodec::None, LooseChunkAlignment, Bulk.Len(), Bulk.Len(),
			hash::HashContent(Bulk.AsBytes())
		});
	};
	// The variant listed first: the writer orders records by id, whatever the description's order.
	add(variant, { FString::Format("{}#variant:Linear", File), FString::Format("{}#variant:Linear", Former) },
		"variant header", "variant mips");
	add(texture, { FString(File), FString(Former) }, "texture header", "texture mips");
	const std::vector<uint8> bytes = Write(desc);
	ASSERT_FALSE(bytes.empty());

	CCookedRegistry registry;
	SCookedMountOptions options;
	options.Target = GetCurrentTarget();
	SDiagnostic error;
	ASSERT_TRUE(registry.MountBytes(bytes, options, "test.bin", &error)) << error.Message.CStr();
	ASSERT_EQ(registry.GetRecordCount(), 5u);
	const SAssetId64 textureId = MakeAssetId64(texture);
	const SAssetId64 variantId = MakeAssetId64(variant);
	ASSERT_NE(textureId, variantId);
	for (const SAssetId64 id : { textureId, variantId })
	{
		const std::optional<SCatalogEntry> entry = registry.Find(id);
		ASSERT_TRUE(entry.has_value());
		EXPECT_EQ(entry->AssetType, EAssetTypeIndex::Texture);
		EXPECT_EQ(registry.GetRecordFlags(*registry.FindRecord(id)), 0u);
	}
	EXPECT_EQ(registry.GetAssetId(*registry.FindRecord(variantId)), variant) << "its SubId, as written";

	// Its own chunks, in its own chunk file.
	CLooseChunkSource source(registry, FStringView("C:/Пакунок/Content").ToPath());
	EXPECT_EQ(source.GetChunkCount(variantId), 2u);
	SIoChunkLocation header;
	SIoChunkLocation mips;
	ASSERT_TRUE(source.Resolve(SIoChunkId::Make(variantId, 0u, EIoChunkKind::Header), header));
	ASSERT_TRUE(source.Resolve(SIoChunkId::Make(variantId, 1u, EIoChunkKind::Bulk), mips));
	EXPECT_EQ(mips.RawHash, hash::HashContent(FStringView("variant mips").AsBytes()));
	FString variantFile;
	FString textureFile;
	SIoChunkLocation textureHeader;
	ASSERT_TRUE(source.Resolve(SIoChunkId::Make(textureId, 0u, EIoChunkKind::Header), textureHeader));
	ASSERT_TRUE(source.OpenFile(header.FileIndex, variantFile));
	ASSERT_TRUE(source.OpenFile(textureHeader.FileIndex, textureFile));
	EXPECT_NE(variantFile, textureFile);
	EXPECT_TRUE(variantFile.View().EndsWith(FString::Format("{:016x}.chunk", variantId.Value).View()))
		<< variantFile.CStr();

	// PATHS: "file#label" (the fold too) and a former path with the label; the file itself; a label it does not have, or a
	// row key's form, resolves to nothing - a texture is no table.
	EXPECT_EQ(registry.ResolvePath(FString::Format("{}#variant:Linear", File).View()), variantId);
	EXPECT_EQ(registry.ResolvePath(FString::Format("{}#variant:Linear", File).FoldCase().View()), variantId);
	EXPECT_EQ(registry.ResolvePath(FString::Format("{}#variant:Linear", Former).View()), variantId);
	EXPECT_EQ(registry.ResolvePath(File), textureId);
	EXPECT_FALSE(registry.ResolvePath(FString::Format("{}#variant:Normal", File).View()).has_value());
	EXPECT_FALSE(registry.ResolvePath(FString::Format("{}#Linear", File).View()).has_value());

	FString dump;
	registry.DumpText(dump);
	EXPECT_TRUE(dump.Contains(
		FString::Format("{:016x} {{{}}}#{:016x} frt.Texture", variantId.Value, variant.Guid.ToString(), variant.SubId)
			.View()))
		<< dump.CStr();
	EXPECT_TRUE(dump.Contains("cooked registry: format 3, ")) << dump.CStr();
}

// "file#label" finds the sub-asset whose id the label gives before it reads the text's own PATHS entry: so labels that are equal
// under the fold, which have no entry, resolve as they are written, and a renamed one by the label it had before too. A '#' in a
// label splits no path, though the part before it is another sub-asset's. A file whose own asset does not ship has no entry, and
// there the sub-asset's entry answers alone.
TEST(CookedRegistryTest, ASubAssetsPathResolvesByTheIdItsLabelGivesAndThenByItsOwnEntry)
{
	constexpr FStringLiteral File = "/Project/Моделі/Дуб Oak.gltf";
	constexpr FStringLiteral Alone = "/Project/Моделі/Кора.gltf";
	const SGuid file = MakeTestGuid(1u, 0x5AB5u);
	const SGuid alone = MakeTestGuid(2u, 0x5AB5u);
	SCookedRegistryDesc desc = MakeSyntheticRegistry(3u);
	desc.Types.push_back(*DescribeCookedAssetType(EAssetTypeIndex::Texture));
	const std::optional<SCookedTypeDesc> reflected =
		DescribeCookedReflectedType(GetReflectedTypeOf(EAssetTypeIndex::Texture));
	ASSERT_TRUE(reflected.has_value());
	desc.Types.push_back(*reflected);
	const auto add = [&] (const SGuid& Guid, FStringView IdLabel, std::vector<FString> Paths)
	{
		SCookedRecordDesc& record = desc.Records.emplace_back();
		record.Id = SAssetId { Guid, IdLabel.IsEmpty() ? 0u : MakeSubId(IdLabel) };
		record.AssetType = "frt.Texture";
		record.Type = reflected->Name;
		record.Paths = std::move(Paths);
		return std::optional<SAssetId64>(MakeAssetId64(record.Id));
	};
	const std::optional<SAssetId64> none;
	const std::optional<SAssetId64> whole = add(file, {}, { FString(File) });
	const std::optional<SAssetId64> oak = add(file, "material:Oak", { FString::Format("{}#material:Oak", File) });
	const std::optional<SAssetId64> secondOak = add(file, "material:Oak#2", {});
	const std::optional<SAssetId64> secondSmallOak = add(file, "material:oak#2", {});
	const std::optional<SAssetId64> renamed =
		add(file, "material:Before", { FString::Format("{}#material:Now", File) });
	const std::optional<SAssetId64> bark = add(alone, "material:Bark", { FString::Format("{}#material:Bark", Alone) });
	const std::optional<SAssetId64> renamedBark =
		add(alone, "material:Before", { FString::Format("{}#material:Now", Alone) });
	const std::vector<uint8> bytes = Write(desc);
	ASSERT_FALSE(bytes.empty());
	CCookedRegistry registry;
	SCookedMountOptions options;
	options.Target = GetCurrentTarget();
	SDiagnostic error;
	ASSERT_TRUE(registry.MountBytes(bytes, options, "test.bin", &error)) << error.Message.CStr();
	const auto expect = [&registry] (FStringView File, FStringView Label, const std::optional<SAssetId64>& Expected)
	{
		const FString path = Label.IsEmpty() ? FString(File) : FString::Format("{}#{}", File, Label);
		EXPECT_EQ(registry.ResolvePath(path), Expected) << path.CStr();
	};
	const FString otherSpelling = FString(File).FoldCase();
	for (const FStringView path : { FStringView(File), otherSpelling.View() })
	{
		expect(path, {}, whole);
		expect(path, "material:Oak", oak);
		expect(path, "material:OAK", oak);
		expect(path, "material:Oak#2", secondOak);
		expect(path, "material:oak#2", secondSmallOak);
		expect(path, "material:OAK#2", none);
		expect(path, "material:Oak#3", none);
		expect(path, "material:Before", renamed);
		expect(path, "material:before", none);
		expect(path, "material:Now", renamed);
		expect(path, "material:NOW", renamed);
		expect(path, "Oak", none);
	}
	expect(Alone, {}, none);
	expect(Alone, "material:Bark", bark);
	expect(Alone, "material:BARK", bark);
	expect(Alone, "material:Now", renamedBark);
	expect(Alone, "material:Before", none);
	expect(Alone, "material:Bark#2", none);
}

TEST(CookedRegistryTest, ARegistryOfAnotherFormatIsRefusedWithLoad005NamingFrtBatPackage)
{
	std::vector<uint8> bytes = Write(MakeSyntheticRegistry(4u));
	ASSERT_FALSE(bytes.empty());
	uint32 version = 0u;
	std::memcpy(&version, bytes.data() + 8, 4u);
	ASSERT_EQ(version, 3u) << "the writer writes format 3";
	for (const uint32 older : { 1u, 2u })
	{
		std::memcpy(bytes.data() + 8, &older, 4u);
		FixHeaderHash(bytes);
		EXPECT_TRUE(Refuses(
			bytes, FString::Format("has format version {}, an older cook's; this executable reads version 3", older)));
		EXPECT_TRUE(Refuses(bytes, "(FRT.bat package)"));
	}
	// A newer format is refused too, without the advice: this executable is the older one.
	const uint32 newer = 4u;
	std::memcpy(bytes.data() + 8, &newer, 4u);
	FixHeaderHash(bytes);
	EXPECT_TRUE(Refuses(bytes, "has format version 4; this executable reads version 3"));
}


namespace
{
// "Core-Test --frt-test-child=cooked-registry-remap <file>": registers CookTest.Remapped alone (so its TypeId is not the
// cooking process's), mounts <file> for this build's target and prints "type=<its TypeId> found=<the first record's
// remapped type>"; exit 0 when it mounted, 3 (the diagnostic printed) when it was refused.
int RunCookedRegistryRemap (std::span<const FString> Arguments)
{
	if (Arguments.size() != 1u)
	{
		return 2;
	}
	const test::CScopedTestTypes types { test::TypeDescOf<cookedregistrytest::SRemapped>() };
	if (!types.IsRegistered())
	{
		return 4;
	}
	const std::filesystem::path file = Arguments[0].ToPath();
	CCookedRegistry registry;
	SDiagnostic error;
	if (!registry.Mount(file.parent_path(), GetCurrentTarget(), &error))
	{
		std::printf("%s %s\n", FormatDiagnosticCode(error.Code).CStr(), error.Message.CStr());
		return 3;
	}
	const std::optional<SCatalogEntry> entry = registry.Find(SAssetId64 { registry.GetIds()[0] });
	std::printf(
		"type=%u found=%u\n", static_cast<unsigned>(test::CScopedTestTypes::Find<cookedregistrytest::SRemapped>()),
		static_cast<unsigned>(entry ? entry->Type : reflect::InvalidTypeId));
	return 0;
}

const bool GRemapChildRegistered = test::RegisterChildMode("cooked-registry-remap", &RunCookedRegistryRemap);
}


TEST(CookedRegistryTest, AMountInAChildProcessRemapsTypesByNameAndRefusesAChangedSchemaHash)
{
	ASSERT_TRUE(GRemapChildRegistered);
	// The cooking process: a dev-only type first, so CookTest.Remapped's TypeId here differs from the child's.
	const test::CScopedTestTypes types {
		test::TypeDescOf<cookedregistrytest::SDevOnly>(), test::TypeDescOf<cookedregistrytest::SRemapped>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId cookType = test::CScopedTestTypes::Find<cookedregistrytest::SRemapped>();
	ASSERT_NE(cookType, reflect::InvalidTypeId);

	SCookedRegistryDesc desc;
	desc.Target = GetCurrentTarget();
	desc.Types.push_back(*DescribeCookedAssetType(EAssetTypeIndex::DataAsset));
	desc.Types.push_back(*DescribeCookedReflectedType(cookType));
	for (uint32 i = 0u; i < 3u; ++i)
	{
		SCookedRecordDesc& record = desc.Records.emplace_back();
		record.Id = SAssetId { MakeTestGuid(i, 0xC41Du), 0u };
		record.AssetType = "frt.DataAsset";
		record.Type = "CookTest.Remapped";
		record.Chunks.push_back(SCookedChunkDesc {
			EIoChunkKind::Header, EChunkCodec::None, 0u, 8u, 8u, hash::HashContent(FString("payload!").View().AsBytes())
		});
	}
	const std::filesystem::path dir = MakeTempDir("перепризначення");
	const std::filesystem::path good = dir / "Good" / CookedRegistryFileName.ToPath();
	const std::filesystem::path changed = dir / "Changed" / CookedRegistryFileName.ToPath();
	ASSERT_TRUE(platform::WriteFileBytes(good, Write(desc)));
	desc.Types[1].SchemaHash.Bytes[7] ^= 0x10u;
	ASSERT_TRUE(platform::WriteFileBytes(changed, Write(desc)));

	const std::filesystem::path self = platform::GetExecutablePath();
	const test::SProcessResult remapped = test::RunProcess(
		self,
		std::vector<FString> { FString(test::ChildModeSwitch) + "cooked-registry-remap", FString::FromPath(good) }, {},
		std::chrono::seconds(60));
	ASSERT_EQ(remapped.ExitCode, 0) << remapped.Output.CStr() << remapped.Errors.CStr();
	// "type=<n> found=<m>".
	const FStringView output = remapped.Output.View().TrimStartAndEnd();
	const uint32 space = output.Find(' ');
	ASSERT_TRUE(
		output.StartsWith("type=") && space != FStringView::NotFound
		&& output.RightChop(space + 1u).StartsWith("found="))
		<< remapped.Output.CStr();
	const unsigned childType = static_cast<unsigned>(output.Mid(5u, space - 5u).ToInt64().value_or(-1));
	const unsigned found = static_cast<unsigned>(output.RightChop(space + 7u).ToInt64().value_or(-2));
	EXPECT_NE(childType, static_cast<unsigned>(cookType))
		<< "the child must assign another TypeId, or the remap proves nothing";
	EXPECT_EQ(found, childType) << "TYPES remapped by name onto the child's own TypeId";

	const test::SProcessResult refused = test::RunProcess(
		self,
		std::vector<FString> { FString(test::ChildModeSwitch) + "cooked-registry-remap", FString::FromPath(changed) },
		{}, std::chrono::seconds(60));
	EXPECT_EQ(refused.ExitCode, 3) << refused.Output.CStr() << refused.Errors.CStr();
	EXPECT_TRUE(refused.Output.Contains("LOAD005")) << refused.Output.CStr();
	EXPECT_TRUE(refused.Output.Contains("CookTest.Remapped")) << refused.Output.CStr();
	EXPECT_TRUE(refused.Output.Contains("SchemaHash")) << refused.Output.CStr();

	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
}


namespace
{
/**
 * The mount benchmark's file: MakeSyntheticRegistry's records as Count assets of a type with six cooked keys, one bundle a
 * record, and Rows rows of a row type with six in tables of 500; its view made of a registry, as a cook makes it.
 */
std::vector<uint8> WriteBenchmarkRegistry (uint32 Count, uint32 Rows, uint32& OutRecords)
{
	constexpr uint32 RowsPerTable = 500u;
	const reflect::TypeId item = test::CScopedTestTypes::Find<cookedregistrytest::SBenchItem>();
	const reflect::TypeId row = test::CScopedTestTypes::Find<cookedregistrytest::SBenchItemRow>();
	const reflect::TypeId tableType = GetReflectedTypeOf(EAssetTypeIndex::DataTable);
	SCookedRegistryDesc desc = MakeSyntheticRegistry(Count);
	desc.Types.clear();
	for (const EAssetTypeIndex type : { EAssetTypeIndex::DataAsset, EAssetTypeIndex::DataTable })
	{
		desc.Types.push_back(*DescribeCookedAssetType(type));
	}
	for (const reflect::TypeId type : { item, row, tableType })
	{
		desc.Types.push_back(*DescribeCookedReflectedType(type));
	}
	SRegistryDelta delta;
	delta.Mounts.push_back(SMountUpsert { "Engine", false, EngineMountId });
	delta.Mounts.push_back(SMountUpsert { "Project", false, ProjectMountId });
	const auto tags = [] (uint32 I)
	{
		return std::vector<STagDecl> {
			{ "Level", STagValue::FromInt64(I % 100u) },
			{ "Price", STagValue::FromInt64(I * 7) },
			{ "Weight", STagValue::FromDouble(0.5 * I) },
			{ "bRare", STagValue::FromBool(I % 5u == 0u) },
			{ "Title", STagValue::FromString(FString::Format("Item of kind {}", I % 200u)) },
			{ "Maker", STagValue::FromName(FString::Format("Maker{}", I % 20u)) }
		};
	};
	const auto add = [&delta] (const FString& Path, const SGuid& Guid, reflect::TypeId Type) -> SRecordUpsert&
	{
		delta.FileUpserts.push_back(query_test::MakeFile(Path, 100u));
		SRecordUpsert& record = delta.RecordUpserts.emplace_back(query_test::MakeRecord(Path, Type, "Test"));
		record.Guid = Guid;
		return record;
	};
	for (uint32 i = 0u; i < Count; ++i)
	{
		desc.Records[i].AssetType = "frt.DataAsset";
		desc.Records[i].Type = "CookTest.BenchItem";
		desc.Records[i].Bundles = { { "UI", { IdOf(i / 2u), IdOf(i / 3u) } } };
		add(FString::Format("/Project/Items/Item_{:05}.frt", i), MakeTestGuid(i), item).Tags = tags(i);
	}
	for (uint32 t = 0u; t < (Rows + RowsPerTable - 1u) / RowsPerTable; ++t)
	{
		SCookedRecordDesc& table = desc.Records.emplace_back(SCookedRecordDesc(desc.Records[1]));
		table.Id = SAssetId { MakeTestGuid(t, 0x7AB1Eu), 0u };
		table.AssetType = "frt.DataTable";
		table.Type = FString(GetTypeName(tableType));
		table.RowType = "CookTest.BenchItemRow";
		table.Paths = { FString::Format("/Project/Tables/Table_{:03}.frt", t) };
		SRecordUpsert& record = add(table.Paths[0], table.Id.Guid, tableType);
		for (uint32 r = 0u; r < (std::min)(RowsPerTable, Rows - t * RowsPerTable); ++r)
		{
			const FString key = FString::Format("Row_{:03}", r);
			record.SubEntries.emplace_back(SSubEntryDecl { key, MakeRowId(key), row }).Tags =
				tags(t * RowsPerTable + r);
		}
	}
	CRegistryStore store;
	store.Commit(std::move(delta));
	const std::shared_ptr<const CRegistryView> registry = store.Acquire();
	const test::rules::CRulesTree tree("cooked registry mount benchmark");
	const CMountTable mounts = tree.Resolve();
	CRulesEngine rules(mounts);
	rules.LoadMountRules();
	CStoredCookRules cookRules(rules, GetCurrentTarget());
	CCookMembers members(*registry, cookRules, false);
	SCatalogViewData view;
	BuildCatalogView(*registry, members, MakeCookedKeys({}), view);
	EXPECT_TRUE(view.Errors.empty());
	desc.View = &view.View;
	OutRecords = static_cast<uint32>(desc.Records.size());
	return Write(desc);
}

// The cooked-registry mount at start-up (§8.1 step 6): Mount (the file read whole, every check, the TYPES remap, the view)
// timed, median of five. GuardMs < 0: a design target only.
void RunMountBenchmark (
	uint32 NominalAssets,
	uint32 NominalRows,
	const char* Name,
	double SpecMs,
	double GuardMs = -1.0)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<cookedregistrytest::SBenchItem>(), test::TypeDescOf<cookedregistrytest::SBenchItemRow>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const uint32 count = bench::FixtureSize(NominalAssets);
	const uint32 rows = bench::FixtureSize(NominalRows);
	const std::filesystem::path dir = MakeTempDir(FString::Format("кріплення {}", count));
	const std::filesystem::path content = dir / "Content";
	uint32 records = 0u;
	const std::vector<uint8> bytes = WriteBenchmarkRegistry(count, rows, records);
	ASSERT_TRUE(platform::WriteFileBytes(content / CookedRegistryFileName.ToPath(), bytes));
	std::vector<double> times;
	for (uint32 run = 0u; run < 5u; ++run)
	{
		CCookedRegistry registry;
		const auto start = std::chrono::steady_clock::now();
		SDiagnostic error;
		const bool bMounted = registry.Mount(content, GetCurrentTarget(), &error);
		times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
		ASSERT_TRUE(bMounted) << error.Message.CStr();
		ASSERT_EQ(registry.GetRecordCount(), records);
		ASSERT_EQ(registry.GetView()->Rows.size(), records - count);
	}
	std::sort(times.begin(), times.end());
	bench::CheckBudget(
		"[i6]", Name, times[times.size() / 2u],
		bench::SBudget { .Spec = SpecMs, .Release = GuardMs, .Development = GuardMs }, "ms",
		FString::Format("({} records, {} rows, {} bytes)", records, rows, bytes.size()).CStr());
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
}
}


TEST(CookedRegistryTest, ThousandRecordsMountWithinTheDesignTarget)
{
	// The guard, by the everyday guards' rule: 2x the largest reading of a process of its own, on an otherwise idle machine, is
	// 2.8 ms (1.12-1.40 ms in Development, 1.05-1.42 ms in Release, unpinned and on CCD1). Half of that time reads the file of
	// 3.7 MB, most of it the 50,000 rows. §5.11's 0.5 ms stays the design target, printed met or MISSED.
	RunMountBenchmark(1000u, 50000u, "CookedRegistryMountMs1k", 0.5, 2.8);
}

TEST(CookedRegistryTest, DISABLED_TenThousandRecordsMountWithinTheDesignTarget)
{
	RunMountBenchmark(10000u, 50000u, "CookedRegistryMountMs10k", 5.0);
}
