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
// - raw records (format 2, M7 decision 11; piece I7): a record flagged RecordFlagRaw has no chunk, its asset and reflected
//   types, its mount path in NAMES even in a cook without debug names (a sub-asset's "file#label") and its own PATHS entry;
//   FindRawMountPath answers it for the raw record's id alone - not for a cooked record, an alias or an unknown id; the
//   writer refuses a raw record with a chunk or without its mount path, and so does the mount (LOAD005); the dump marks it.
//   Since M8 its kinds are those still copied raw: textures are cooked, and from M9a models and meshes, so the cooker writes
//   raw records only for input maps and actions; the format still holds a sub-asset's raw record, which a mesh's exercises;
// - a cooked sub-asset (M8 decision 29, piece I8: a texture's variant) is a format-2 record with its own chunks and
//   "file#label" paths (its file's former path with the label too): format 2 holds it, so the version stays 2;
// - a registry of format 1 (an older cook's) is refused with LOAD005 naming FRT.bat package;
// - N synthetic records mount within the design target (5 ms at 10k; FixtureSize(1000) in the normal suite, the 10k
//   fixture DISABLED_ for the nightly).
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
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Cook/CookedRegistryWriter.h"
#include "Assets/Io/LooseChunkSource.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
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
		record.Chunks.push_back(SCookedChunkDesc { EIoChunkKind::Header, EChunkCodec::None, 0u, header.Len(), header.Len(),
			hash::HashContent(header.View().AsBytes()) });
		record.Chunks.push_back(SCookedChunkDesc { EIoChunkKind::Raw, EChunkCodec::Zstd, LooseChunkAlignment, 50u + i % 7u, 4000u + i,
			hash::HashContent(FString::Format("data {}", i).View().AsBytes()) });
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
	const uint8* entry = File.data() + cooked_registry::HeaderFixedBytes + static_cast<uint32>(Section) * cooked_registry::SectionEntryBytes;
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
	uint8* entry = File.data() + cooked_registry::HeaderFixedBytes + static_cast<uint32>(Section) * cooked_registry::SectionEntryBytes;
	const std::span<const uint8> bytes = SectionOf(File, Section);
	const uint64 hash = hash::Xxh3_64(bytes);
	std::memcpy(entry + 24, &hash, 8u);
	FixHeaderHash(File);
}

// Where record Index's u16 Flags lie in RECORDS (the columns Guid 16, SubId 8, FirstChunk 4, DebugName 4, AssetType 2, Type 2,
// RowType 2, then Flags 2, each column starting at a multiple of 16 from the section's start).
size_t RecordFlagsOffset (std::span<const uint8> File, uint32 Count, uint32 Index)
{
	const auto align = [] (size_t Value) { return (Value + 15u) / 16u * 16u; };
	size_t offset = 0u;
	for (const size_t size : { 16u, 8u, 4u, 4u, 2u, 2u, 2u })
	{
		offset = align(offset) + size * Count;
	}
	const std::span<const uint8> records = SectionOf(File, ECookedSection::Records);
	return static_cast<size_t>(records.data() - File.data()) + align(offset) + 2u * Index;
}

// The raw records of the raw-record tests: a project input map, an engine input action and a model's mesh, beside Count
// frt.Raw records (MakeSyntheticRegistry), in a cook without debug names. The registry is written directly, not cooked: M7's
// textures are cooked from M8 (decision 29) and models and meshes from M9a (decision 38), so the cooker writes raw records
// for input maps and actions alone, but the format holds any asset type's, and the mesh's is the case of a sub-asset's
// "file#label" raw record.
constexpr FStringLiteral RawMapPath = "/Project/Input/IAM_Камінь Rock.frtinputmap";
constexpr FStringLiteral RawEngineActionPath = "/Engine/Input/IA_Шум.frtinputaction";
constexpr FStringLiteral RawModelPath = "/Project/Моделі/Герой.gltf";

SAssetId RawMapId () { return SAssetId { MakeTestGuid(1u, 0x7E47u), 0u }; }
SAssetId RawEngineActionId () { return SAssetId { MakeTestGuid(2u, 0x7E47u), 0u }; }
SAssetId RawMeshId () { return SAssetId { MakeTestGuid(3u, 0x7E47u), MakeSubId("mesh:Body") }; }

SCookedRegistryDesc MakeRawRegistry (uint32 Count)
{
	SCookedRegistryDesc desc = MakeSyntheticRegistry(Count);
	desc.bDebugNames = false;
	for (const EAssetTypeIndex type : { EAssetTypeIndex::InputActionMap, EAssetTypeIndex::InputAction, EAssetTypeIndex::Mesh })
	{
		desc.Types.push_back(*DescribeCookedAssetType(type));
		if (const std::optional<SCookedTypeDesc> reflected = DescribeCookedReflectedType(GetReflectedTypeOf(type)))
		{
			desc.Types.push_back(*reflected);
		}
	}
	const auto add = [&] (SAssetId Id, EAssetTypeIndex Type, FString MountPath)
	{
		SCookedRecordDesc& record = desc.Records.emplace_back();
		record.Id = Id;
		record.AssetType = FString(CAssetTypeRegistry::Get().Get(Type).Name);
		const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(GetReflectedTypeOf(Type));
		record.Type = info != nullptr ? FString(info->Name) : FString();
		record.Flags = cooked_registry::RecordFlagRaw;
		record.DebugName = MountPath;
		record.Paths = { std::move(MountPath) };
	};
	add(RawMapId(), EAssetTypeIndex::InputActionMap, FString(RawMapPath));
	add(RawEngineActionId(), EAssetTypeIndex::InputAction, FString(RawEngineActionPath));
	add(RawMeshId(), EAssetTypeIndex::Mesh, FString::Format("{}#mesh:Body", RawModelPath));
	// An alias of the project input map (a consolidated GUID), as the cooker keeps a raw record's live aliases.
	desc.Aliases.emplace_back(MakeAssetId64(SAssetId { MakeTestGuid(4u, 0x7E47u), 0u }), MakeAssetId64(RawMapId()));
	return desc;
}

// A refusal: LOAD005, a message containing Expected, and nothing mounted.
::testing::AssertionResult Refuses (std::vector<uint8> Bytes, FStringView Expected, std::optional<ETarget> Target = GetCurrentTarget())
{
	CCookedRegistry registry;
	SCookedMountOptions options;
	options.Target = Target;
	SDiagnostic error;
	if (registry.MountBytes(std::move(Bytes), options, "test.bin", &error))
	{
		return ::testing::AssertionFailure() << "it mounted";
	}
	if (error.Code != Load005 || !error.Message.View().Contains(Expected) || registry.IsMounted() || registry.GetRecordCount() != 0u)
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
		registry.ForEachHardDependency(IdOf(i), [&] (SAssetId64 Target, bool bRow) { dependencies.emplace_back(Target, bRow); });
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
	ASSERT_TRUE(source.Resolve(SIoChunkId::Make(IdOf(9u), 1u, EIoChunkKind::Bulk), data)) << "identity ignores the kind hint";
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
	EXPECT_EQ(relativePath, FString::FromPath((std::filesystem::current_path() / relativeContent / GetLooseChunkPath(IdOf(9u)).ToPath()).make_preferred()));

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
	// A table beside three Raw records: Підлога derived, Стіна renamed from Колона (it keeps Колона's id), Двері pinned to
	// Вікно's derived id while Вікно itself is pinned elsewhere, and an imported sub-asset's label.
	const SGuid tableGuid = MakeTestGuid(100u);
	const uint64 wallOld = MakeSubId("row:Колона");
	const std::vector<std::pair<FString, uint64>> rows = { { "Підлога", MakeSubId("row:Підлога") }, { "Стіна", wallOld },
		{ "Вікно", 0x0123456789ABCDEFull }, { "Двері", MakeSubId("row:Вікно") }, { "mip:0", MakeSubId("mip:0") } };
	std::vector<std::pair<SAssetId64, SAssetId64>> aliases;
	AppendRowKeyAliases(tableGuid, rows, aliases);
	const auto rowId = [&] (uint64 SubId) { return MakeAssetId64(SAssetId { tableGuid, SubId }); };
	const std::vector<std::pair<SAssetId64, SAssetId64>> expected = {
		{ rowId(MakeSubId("row:Стіна")), rowId(wallOld) },
		{ rowId(MakeSubId("row:Двері")), rowId(MakeSubId("row:Вікно")) } };
	EXPECT_EQ(aliases, expected) << "a derived row, a ':' label and a key whose derived id is another row's id get none";

	SCookedRegistryDesc desc = MakeSyntheticRegistry(3u);
	desc.Types.push_back(*DescribeCookedAssetType(EAssetTypeIndex::DataTable));
	SCookedRecordDesc& table = desc.Records.emplace_back();
	table.Id = SAssetId { tableGuid, 0u };
	table.AssetType = FString(CAssetTypeRegistry::Get().Get(EAssetTypeIndex::DataTable).Name);
	table.Paths = { "/Project/Дані/Таблиця.frt" };
	const SAssetId64 tableId = MakeAssetId64(table.Id);
	desc.Aliases.insert(desc.Aliases.end(), aliases.begin(), aliases.end());
	CCookedRegistry registry;
	SCookedMountOptions options;
	options.Target = GetCurrentTarget();
	SDiagnostic error;
	ASSERT_TRUE(registry.MountBytes(Write(desc), options, "test.bin", &error)) << error.Message.CStr();

	EXPECT_EQ(registry.ResolveRow(tableId, "Підлога"), rowId(MakeSubId("row:Підлога")));
	EXPECT_EQ(registry.ResolveRow(tableId, "Стіна"), rowId(wallOld)) << "a renamed or pinned row by its key, as FindTableRow finds it";
	EXPECT_EQ(registry.ResolveRow(tableId, "Двері"), rowId(MakeSubId("row:Вікно")));
	EXPECT_NE(registry.ResolveRow(tableId, "підлога"), rowId(MakeSubId("row:Підлога"))) << "row keys are case-sensitive";
	EXPECT_FALSE(registry.ResolveRow(tableId, "mip:0").has_value()) << "a ':' label is no row key";
	EXPECT_FALSE(registry.ResolveRow(tableId, "").has_value());
	EXPECT_FALSE(registry.ResolveRow(IdOf(1u), "Підлога").has_value()) << "a Raw record has no rows";

	// "path#key": the file part under the fold, the key through ResolveRow; nothing for a sub-asset label, a file that is no
	// table, or a file no record has.
	EXPECT_EQ(registry.ResolvePath("/Project/Дані/Таблиця.frt"), tableId);
	EXPECT_EQ(registry.ResolvePath("/project/ДАНІ/таблиця.FRT#Стіна"), rowId(wallOld));
	EXPECT_EQ(registry.ResolvePath("/Project/Дані/Таблиця.frt#Підлога"), rowId(MakeSubId("row:Підлога")));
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
		EXPECT_TRUE(anyTarget.MountBytes(Write(other), SCookedMountOptions {}, "test.bin")) << "a tool that names no target mounts either";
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
		EXPECT_TRUE(registry.MountBytes(Write(changed), names, "test.bin")) << "a dump reads the names without remapping";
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

TEST(CookedRegistryTest, ARawRecordHasNoChunkItsMountPathInNamesWithoutDebugNamesAndItsOwnPath)
{
	constexpr uint32 Count = 5u;
	const SCookedRegistryDesc desc = MakeRawRegistry(Count);
	const std::vector<uint8> bytes = Write(desc);
	ASSERT_FALSE(bytes.empty());
	EXPECT_EQ(Write(desc), bytes) << "deterministic";
	CCookedRegistry registry;
	SCookedMountOptions options;
	options.Target = GetCurrentTarget();
	SDiagnostic error;
	ASSERT_TRUE(registry.MountBytes(bytes, options, "test.bin", &error)) << error.Message.CStr();
	EXPECT_FALSE(registry.HasDebugNames());
	ASSERT_EQ(registry.GetRecordCount(), Count + 3u);

	const SAssetId64 map = MakeAssetId64(RawMapId());
	const SAssetId64 engineAction = MakeAssetId64(RawEngineActionId());
	const SAssetId64 mesh = MakeAssetId64(RawMeshId());
	EXPECT_EQ(registry.FindRawMountPath(map), std::optional<FStringView>(RawMapPath));
	EXPECT_EQ(registry.FindRawMountPath(engineAction), std::optional<FStringView>(RawEngineActionPath));
	const FString meshPath = FString::Format("{}#mesh:Body", RawModelPath);
	EXPECT_EQ(registry.FindRawMountPath(mesh), std::optional<FStringView>(meshPath.View())) << "a sub-asset's mount path: file#label";
	for (const SAssetId64 id : { map, engineAction, mesh })
	{
		const std::optional<uint32> record = registry.FindRecord(id);
		ASSERT_TRUE(record.has_value());
		EXPECT_EQ(registry.GetRecordFlags(*record), cooked_registry::RecordFlagRaw);
		EXPECT_EQ(registry.GetChunkRange(*record).second, 0u) << "no chunk: the packager ships the file raw";
		const std::optional<SCatalogEntry> entry = registry.Find(id);
		ASSERT_TRUE(entry.has_value());
		EXPECT_EQ(entry->AssetType, id == mesh ? EAssetTypeIndex::Mesh : id == map ? EAssetTypeIndex::InputActionMap : EAssetTypeIndex::InputAction)
			<< "its asset type, remapped";
		EXPECT_EQ(entry->Type, GetReflectedTypeOf(entry->AssetType)) << "and its reflected type";
	}
	// Its own PATHS entry, under the fold, a sub-asset's whole "file#label" included.
	EXPECT_EQ(registry.ResolvePath(RawMapPath), map);
	EXPECT_EQ(registry.ResolvePath(FString(RawMapPath).FoldCase().View()), map);
	EXPECT_EQ(registry.ResolvePath(RawEngineActionPath), engineAction);
	EXPECT_EQ(registry.ResolvePath(meshPath.View()), mesh);
	EXPECT_FALSE(registry.ResolvePath(RawModelPath).has_value()) << "the model itself is no record of this cook";
	// Only a raw record's own id: not a cooked record (no debug names here, so it has no NAMES entry at all), not an alias of
	// the raw record (ResolveAlias first), not an unknown or invalid id.
	EXPECT_FALSE(registry.FindRawMountPath(IdOf(2u)).has_value());
	EXPECT_TRUE(registry.GetDebugNameOf(*registry.FindRecord(IdOf(2u))).IsEmpty());
	const SAssetId64 alias = MakeAssetId64(SAssetId { MakeTestGuid(4u, 0x7E47u), 0u });
	EXPECT_FALSE(registry.FindRawMountPath(alias).has_value());
	EXPECT_EQ(registry.ResolveAlias(alias), map);
	EXPECT_FALSE(registry.FindRawMountPath(SAssetId64 { 12345u }).has_value());
	EXPECT_FALSE(registry.FindRawMountPath(SAssetId64 {}).has_value());
	FString name;
	registry.GetDebugName(map, name);
	EXPECT_EQ(name, RawMapPath);

	FString dump;
	registry.DumpText(dump);
	EXPECT_TRUE(dump.Contains(FString::Format("cooked registry: format 2, target {}", GetTargetDesc(GetCurrentTarget()).Name).View())) << dump.CStr();
	EXPECT_TRUE(dump.Contains(FString::Format("{} records (3 raw)", Count + 3u).View())) << dump.CStr();
	EXPECT_TRUE(dump.Contains(FString::Format("flags 4 raw {}\n", RawMapPath).View())) << dump.CStr();
	EXPECT_TRUE(dump.Contains(FString::Format("flags 4 raw {}\n", meshPath).View())) << dump.CStr();
}

TEST(CookedRegistryTest, TheWriterAndTheMountRefuseARawRecordWithAChunkOrWithoutItsMountPath)
{
	std::vector<uint8> bytes;
	FString error;
	{
		SCookedRegistryDesc desc = MakeRawRegistry(2u);
		desc.Records.back().Chunks.push_back(SCookedChunkDesc { EIoChunkKind::Header, EChunkCodec::None, 0u, 4u, 4u,
			hash::HashContent(FString("head").View().AsBytes()) });
		EXPECT_FALSE(WriteCookedRegistry(desc, bytes, nullptr, &error));
		EXPECT_TRUE(error.Contains("has a chunk or no mount path")) << error.CStr();
	}
	{
		SCookedRegistryDesc desc = MakeRawRegistry(2u);
		desc.Records.back().DebugName.Clear();
		EXPECT_FALSE(WriteCookedRegistry(desc, bytes, nullptr, &error));
		EXPECT_TRUE(error.Contains("has a chunk or no mount path")) << error.CStr();
	}
	// The mount's own check: a cooked record (it has chunks, and no NAMES entry without debug names) flagged raw in the bytes,
	// the section's and the header's checksums written anew so that only this check can refuse it.
	const SCookedRegistryDesc desc = MakeRawRegistry(2u);
	const std::vector<uint8> good = Write(desc);
	ASSERT_FALSE(good.empty());
	CCookedRegistry probe;
	SCookedMountOptions names;
	names.bRemapTypes = false;
	ASSERT_TRUE(probe.MountBytes(good, names, "test.bin"));
	const uint32 cooked = *probe.FindRecord(IdOf(1u));
	ASSERT_EQ(probe.GetRecordFlags(cooked), 0u);
	std::vector<uint8> flagged = good;
	const size_t flags = RecordFlagsOffset(flagged, probe.GetRecordCount(), cooked);
	flagged[flags] = static_cast<uint8>(cooked_registry::RecordFlagRaw);
	FixSectionHash(flagged, ECookedSection::Records);
	EXPECT_TRUE(Refuses(flagged, FString::Format("raw record {:016x} has a chunk or no mount path in NAMES", IdOf(1u).Value)));
	// The same bytes with the flag back: the patch touched nothing else.
	flagged[flags] = 0u;
	FixSectionHash(flagged, ECookedSection::Records);
	EXPECT_EQ(flagged, good);
}

// M8 (decision 29, piece I8): a cooked sub-asset - a texture's `variant:Linear` - is a record like any other in format 2,
// whose layout already holds it (its SubId, its own chunks, its own PATHS entries), so the format stays 2: beside its
// texture it mounts, Find answers it as an frt.Texture, its chunks are its own (the loose chunk source names its own chunk
// file), its "file#label" path resolves to it under the fold, its file's former path with the label too, a label the cook
// has no record of resolves to nothing (never to a row of the file), and the dump shows its SubId.
TEST(CookedRegistryTest, ACookedSubAssetIsAFormatTwoRecordWithItsOwnChunksAndItsOwnFileHashLabelPaths)
{
	constexpr FStringLiteral File = "/Project/Текстури/Камінь Rock.png";
	constexpr FStringLiteral Former = "/Project/Старі/Камінь.png";
	const SAssetId texture { MakeTestGuid(1u, 0x7E57u), 0u };
	const SAssetId variant { texture.Guid, MakeSubId("variant:Linear") };
	SCookedRegistryDesc desc = MakeSyntheticRegistry(3u);
	desc.Types.push_back(*DescribeCookedAssetType(EAssetTypeIndex::Texture));
	const std::optional<SCookedTypeDesc> reflected = DescribeCookedReflectedType(GetReflectedTypeOf(EAssetTypeIndex::Texture));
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
		record.Chunks.push_back(SCookedChunkDesc { EIoChunkKind::Header, EChunkCodec::None, 0u, Header.Len(), Header.Len(), hash::HashContent(Header.AsBytes()) });
		record.Chunks.push_back(SCookedChunkDesc { EIoChunkKind::Bulk, EChunkCodec::None, LooseChunkAlignment, Bulk.Len(), Bulk.Len(),
			hash::HashContent(Bulk.AsBytes()) });
	};
	// The variant listed first: the writer orders records by id, whatever the description's order.
	add(variant, { FString::Format("{}#variant:Linear", File), FString::Format("{}#variant:Linear", Former) }, "variant header", "variant mips");
	add(texture, { FString(File), FString(Former) }, "texture header", "texture mips");
	const std::vector<uint8> bytes = Write(desc);
	ASSERT_FALSE(bytes.empty());
	uint32 version = 0u;
	std::memcpy(&version, bytes.data() + 8, 4u);
	EXPECT_EQ(version, 2u) << "sub-asset records need no new format";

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
		EXPECT_EQ(registry.GetRecordFlags(*registry.FindRecord(id)), 0u) << "cooked, not raw";
		EXPECT_FALSE(registry.FindRawMountPath(id).has_value());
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
	EXPECT_TRUE(variantFile.View().EndsWith(FString::Format("{:016x}.chunk", variantId.Value).View())) << variantFile.CStr();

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
	EXPECT_TRUE(dump.Contains(FString::Format("{:016x} {{{}}}#{:016x} frt.Texture", variantId.Value, variant.Guid.ToString(), variant.SubId).View()))
		<< dump.CStr();
	EXPECT_TRUE(dump.Contains("cooked registry: format 2, ")) << dump.CStr();
}

TEST(CookedRegistryTest, ARegistryOfFormatOneIsRefusedWithLoad005NamingFrtBatPackage)
{
	std::vector<uint8> bytes = Write(MakeSyntheticRegistry(4u));
	ASSERT_FALSE(bytes.empty());
	uint32 version = 0u;
	std::memcpy(&version, bytes.data() + 8, 4u);
	ASSERT_EQ(version, 2u) << "the writer writes format 2";
	const uint32 older = 1u;
	std::memcpy(bytes.data() + 8, &older, 4u);
	FixHeaderHash(bytes);
	EXPECT_TRUE(Refuses(bytes, "has format version 1, an older cook's; this executable reads version 2"));
	EXPECT_TRUE(Refuses(bytes, "(FRT.bat package)"));
	// A newer format is refused too, without the advice: this executable is the older one.
	const uint32 newer = 3u;
	std::memcpy(bytes.data() + 8, &newer, 4u);
	FixHeaderHash(bytes);
	EXPECT_TRUE(Refuses(bytes, "has format version 3; this executable reads version 2"));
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
	std::printf("type=%u found=%u\n", static_cast<unsigned>(test::CScopedTestTypes::Find<cookedregistrytest::SRemapped>()),
		static_cast<unsigned>(entry ? entry->Type : reflect::InvalidTypeId));
	return 0;
}

const bool GRemapChildRegistered = test::RegisterChildMode("cooked-registry-remap", &RunCookedRegistryRemap);
}

TEST(CookedRegistryTest, AMountInAChildProcessRemapsTypesByNameAndRefusesAChangedSchemaHash)
{
	ASSERT_TRUE(GRemapChildRegistered);
	// The cooking process: a dev-only type first, so CookTest.Remapped's TypeId here differs from the child's.
	const test::CScopedTestTypes types { test::TypeDescOf<cookedregistrytest::SDevOnly>(), test::TypeDescOf<cookedregistrytest::SRemapped>() };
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
		record.Chunks.push_back(SCookedChunkDesc { EIoChunkKind::Header, EChunkCodec::None, 0u, 8u, 8u, hash::HashContent(FString("payload!").View().AsBytes()) });
	}
	const std::filesystem::path dir = MakeTempDir("перепризначення");
	const std::filesystem::path good = dir / "Good" / CookedRegistryFileName.ToPath();
	const std::filesystem::path changed = dir / "Changed" / CookedRegistryFileName.ToPath();
	ASSERT_TRUE(platform::WriteFileBytes(good, Write(desc)));
	desc.Types[1].SchemaHash.Bytes[7] ^= 0x10u;
	ASSERT_TRUE(platform::WriteFileBytes(changed, Write(desc)));

	const std::filesystem::path self = platform::GetExecutablePath();
	const test::SProcessResult remapped = test::RunProcess(self, std::vector<FString> { FString(test::ChildModeSwitch) + "cooked-registry-remap",
		FString::FromPath(good) }, {}, std::chrono::seconds(60));
	ASSERT_EQ(remapped.ExitCode, 0) << remapped.Output.CStr() << remapped.Errors.CStr();
	// "type=<n> found=<m>".
	const FStringView output = remapped.Output.View().TrimStartAndEnd();
	const uint32 space = output.Find(' ');
	ASSERT_TRUE(output.StartsWith("type=") && space != FStringView::NotFound && output.RightChop(space + 1u).StartsWith("found="))
		<< remapped.Output.CStr();
	const unsigned childType = static_cast<unsigned>(output.Mid(5u, space - 5u).ToInt64().value_or(-1));
	const unsigned found = static_cast<unsigned>(output.RightChop(space + 7u).ToInt64().value_or(-2));
	EXPECT_NE(childType, static_cast<unsigned>(cookType)) << "the child must assign another TypeId, or the remap proves nothing";
	EXPECT_EQ(found, childType) << "TYPES remapped by name onto the child's own TypeId";

	const test::SProcessResult refused = test::RunProcess(self, std::vector<FString> { FString(test::ChildModeSwitch) + "cooked-registry-remap",
		FString::FromPath(changed) }, {}, std::chrono::seconds(60));
	EXPECT_EQ(refused.ExitCode, 3) << refused.Output.CStr() << refused.Errors.CStr();
	EXPECT_TRUE(refused.Output.Contains("LOAD005")) << refused.Output.CStr();
	EXPECT_TRUE(refused.Output.Contains("CookTest.Remapped")) << refused.Output.CStr();
	EXPECT_TRUE(refused.Output.Contains("SchemaHash")) << refused.Output.CStr();

	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
}


namespace
{
// The cooked-registry mount at start-up (§8.1 step 6): N synthetic records written straight through the writer, then
// Mount (the file read whole, every check, the TYPES remap) timed, median of five. GuardMs < 0: a design target only.
void RunMountBenchmark (uint32 Nominal, const char* Name, double SpecMs, double GuardMs = -1.0)
{
	const uint32 count = bench::FixtureSize(Nominal);
	const std::filesystem::path dir = MakeTempDir(FString::Format("кріплення {}", count));
	const std::filesystem::path content = dir / "Content";
	const std::vector<uint8> bytes = Write(MakeSyntheticRegistry(count));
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
		ASSERT_EQ(registry.GetRecordCount(), count);
	}
	std::sort(times.begin(), times.end());
	bench::CheckBudget("[i6]", Name, times[times.size() / 2u],
		bench::SBudget { .Spec = SpecMs, .Release = GuardMs, .Development = GuardMs }, "ms",
		FString::Format("({} records, {} bytes)", count, bytes.size()).CStr());
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
}
}

TEST(CookedRegistryTest, ThousandRecordsMountWithinTheDesignTarget)
{
	// The guard, by the everyday guards' rule (0762326), from the orchestrator's runs at M6's end (4a8955c, the machine
	// otherwise idle): whole Core-Test runs 0.10-0.15 ms (Development) and 0.11 ms (Release); alone, unpinned and on
	// CCD1, 0.20-0.28 ms (Development) and 0.20-0.30 ms (Release) - a process of its own starts colder - so 0.6 ms is 2x
	// the largest alone reading. §5.11's 0.5 ms stays the design target, printed met or MISSED.
	RunMountBenchmark(1000u, "CookedRegistryMountMs1k", 0.5, 0.6);
}

TEST(CookedRegistryTest, DISABLED_TenThousandRecordsMountWithinTheDesignTarget)
{
	RunMountBenchmark(10000u, "CookedRegistryMountMs10k", 5.0);
}
