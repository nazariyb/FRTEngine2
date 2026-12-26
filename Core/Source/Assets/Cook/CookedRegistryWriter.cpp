#include "Assets/Cook/CookedRegistryWriter.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <map>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "Assets/AssetTypes.h"
#include "Assets/ByteStream.h"
#include "Functional/FunctionRef.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
std::optional<SCookedTypeDesc> DescribeCookedAssetType (EAssetTypeIndex AssetType)
{
	const CAssetTypeRegistry& registry = CAssetTypeRegistry::Get();
	if (!registry.IsValid(AssetType))
	{
		return std::nullopt;
	}
	const SAssetTypeEntry& entry = registry.Get(AssetType);
	SCookedTypeDesc out;
	out.Kind = ECookedTypeKind::AssetType;
	out.Name = FString(entry.Name);
	for (const FStringView former : entry.FormerNames)
	{
		out.FormerNames.emplace_back(former);
	}
	out.TypeVersion = entry.TypeVersion;
	return out;
}

std::optional<SCookedTypeDesc> DescribeCookedReflectedType (reflect::TypeId Type)
{
	const reflect::STypeInfo* const info =
		Type != reflect::InvalidTypeId ? reflect::CTypeRegistry::Get().Get(Type) : nullptr;
	if (info == nullptr || !info->bBound || info->bRefused)
	{
		return std::nullopt;
	}
	SCookedTypeDesc out;
	out.Kind = ECookedTypeKind::Reflected;
	out.Name = FString(info->Name);
	for (const FStringView former : info->FormerTypeNames)
	{
		out.FormerNames.emplace_back(former);
	}
	out.TypeVersion = info->Version;
	out.SchemaHash = info->Schema.SchemaHashCook;
	out.DefaultsHash = info->Schema.DefaultsHash;
	out.LayoutHash = info->Schema.LayoutHash;
	return out;
}


namespace
{
using namespace cooked_registry;

void PutU16 (std::vector<uint8>& Out, uint64 Value)
{
	binary::AppendLittleEndian(Out, Value, 2u);
}

void PutU32 (std::vector<uint8>& Out, uint64 Value)
{
	binary::AppendLittleEndian(Out, Value, 4u);
}

void PutU64 (std::vector<uint8>& Out, uint64 Value)
{
	binary::AppendLittleEndian(Out, Value, 8u);
}

void PutHash (std::vector<uint8>& Out, const hash::SContentHash& Hash)
{
	Out.insert(Out.end(), Hash.Bytes, Hash.Bytes + hash::SContentHash::Size);
}

// Zero bytes up to the next multiple of Alignment of Out's size.
void PadTo (std::vector<uint8>& Out, uint64 Alignment)
{
	while (Out.size() % Alignment != 0u)
	{
		Out.push_back(0u);
	}
}


// The file's counts and offsets are u32. One that does not fit (~0 stands for none) fails the whole write, which asks once,
// at its end.
class CNarrow
{
public:
	uint32 operator() (uint64 Value) noexcept
	{
		bLost = bLost || Value >= NoString;
		return static_cast<uint32>(Value);
	}

	bool bLost = false;
};


// A pool of { u32 Length; bytes }, deduplicated: the offset of each distinct text.
class CPool
{
public:
	explicit CPool (CNarrow& InAsU32) noexcept
		: AsU32(InAsU32)
	{}

	// Begins with another pool's bytes as they are, so that its offsets are this one's too. False: Pool is not one.
	[[nodiscard]] bool Start (std::span<const char> Pool)
	{
		frt_assert(Bytes.empty());
		for (size_t at = 0u; at < Pool.size(); ++Count)
		{
			uint32 length = 0u;
			if (Pool.size() - at < sizeof(length))
			{
				return false;
			}
			std::memcpy(&length, Pool.data() + at, sizeof(length));
			if (Pool.size() - at - sizeof(length) < length)
			{
				return false;
			}
			Offsets.emplace(FString(FStringView(Pool.data() + at + sizeof(length), length)), AsU32(at));
			at += sizeof(length) + length;
		}
		Bytes.assign(Pool.begin(), Pool.end());
		return true;
	}

	uint32 Add (FStringView Text)
	{
		if (const auto it = Offsets.find(FString(Text)); it != Offsets.end())
		{
			return it->second;
		}
		const uint32 offset = AsU32(Bytes.size());
		PutU32(Bytes, Text.Len());
		Bytes.insert(
			Bytes.end(), reinterpret_cast<const uint8*>(Text.GetData()),
			reinterpret_cast<const uint8*>(Text.GetData()) + Text.Len());
		Offsets.emplace(FString(Text), offset);
		++Count;
		return offset;
	}

	std::vector<uint8> Bytes;
	uint64 Count = 0u;

private:
	CNarrow& AsU32;
	std::unordered_map<FString, uint32> Offsets;
};


// Whether the arrays of a table are as long as its rows say; what they hold is the reader's to check.
[[nodiscard]] bool HasWholeArrays (const SCatalogTable& Table, bool bRowTable) noexcept
{
	const size_t words = (Table.Ids.size() + 63u) / 64u;
	return (bRowTable || Table.SubAssets.size() == words)
		&& std::all_of(Table.Columns.begin(), Table.Columns.end(), [&] (const SCatalogColumn& Column)
	{
		return Column.Cells.size() == Table.Ids.size() && Column.Present.size() == words
			&& (Column.bMultiValue
				? Column.Ranges.size() == Table.Ids.size() + 1u
				: Column.Ranges.empty() && Column.Pool.empty());
	});
}

// TYPETABLES or ROWTABLES: the entries, the columns of all tables, then the arrays, each at a multiple of 8.
[[nodiscard]] std::vector<uint8> MakeTables (
	std::span<const SCatalogTable> Tables,
	bool bRowTables,
	TFunctionRef<uint16(reflect::TypeId Type)> TypeIndex,
	CPool& Strings,
	CNarrow& AsU32)
{
	uint64 columnCount = 0u;
	for (const SCatalogTable& table : Tables)
	{
		columnCount += table.Columns.size();
	}
	uint64 columnsAt = Tables.size() * (bRowTables ? RowTableEntryBytes : TypeTableEntryBytes);
	const uint64 arraysAt = columnsAt + columnCount * TableColumnBytes;
	std::vector<uint8> entries;
	std::vector<uint8> columns;
	std::vector<uint8> arrays;
	const auto put = [&] (const auto& Values) -> uint64
	{
		const uint64 at = arraysAt + arrays.size();
		const uint8* const bytes = reinterpret_cast<const uint8*>(Values.data());
		arrays.insert(arrays.end(), bytes, bytes + Values.size_bytes());
		PadTo(arrays, TableArrayAlignment);
		return at;
	};
	for (const SCatalogTable& table : Tables)
	{
		if (bRowTables)
		{
			PutU64(entries, table.Owner.Value);
		}
		PutU32(entries, TypeIndex(table.Type));
		PutU32(entries, AsU32(table.Ids.size()));
		PutU32(entries, AsU32(table.Columns.size()));
		PutU32(entries, bRowTables ? AsU32(table.KeyIds.size()) : 0u);
		PutU64(entries, columnsAt);
		PutU64(entries, put(table.Ids));
		PutU64(entries, bRowTables ? put(table.KeyIds) : put(table.SubAssets));
		columnsAt += table.Columns.size() * TableColumnBytes;
		for (const SCatalogColumn& column : table.Columns)
		{
			PutU32(columns, Strings.Add(column.Name));
			columns.push_back(static_cast<uint8>(column.Type));
			columns.push_back(column.bMultiValue ? ColumnFlagMultiValue : uint8 { 0u });
			PutU16(columns, 0u);
			PutU64(columns, put(column.Cells));
			PutU64(columns, put(column.Present));
			PutU64(columns, column.bMultiValue ? put(column.Ranges) : 0u);
			PutU64(columns, column.bMultiValue ? put(column.Pool) : 0u);
			PutU32(columns, AsU32(column.Pool.size()));
			PutU32(columns, 0u);
		}
	}
	entries.insert(entries.end(), columns.begin(), columns.end());
	entries.insert(entries.end(), arrays.begin(), arrays.end());
	return entries;
}


struct STypeKey
{
	ECookedTypeKind Kind = ECookedTypeKind::AssetType;
	FString Name;

	[[nodiscard]] bool operator< (const STypeKey& Other) const noexcept
	{
		if (Kind != Other.Kind)
		{
			return Kind < Other.Kind;
		}
		return binary::CompareBytes(Name.View(), Other.Name.View()) < 0;
	}
};
}


void AppendRowKeyAliases (
	const SGuid& Table,
	std::span<const std::pair<FString, uint64>> Rows,
	std::vector<std::pair<SAssetId64, SAssetId64>>& Out)
{
	std::unordered_set<uint64> subIds;
	for (const auto& [key, subId] : Rows)
	{
		subIds.insert(subId);
	}
	for (const auto& [key, subId] : Rows)
	{
		if (key.IsEmpty() || key.Contains(':'))
		{
			continue;
		}
		const uint64 derived = MakeSubId(FString::Format("row:{}", key));
		if (derived != subId && !subIds.contains(derived))
		{
			Out.emplace_back(MakeAssetId64(SAssetId { Table, derived }), MakeAssetId64(SAssetId { Table, subId }));
		}
	}
}

bool WriteCookedRegistry (
	const SCookedRegistryDesc& Desc,
	std::vector<uint8>& Out,
	hash::SContentHash* OutCookId,
	FString* OutError)
{
	const auto fail = [OutError] (FString Why)
	{
		if (OutError != nullptr)
		{
			*OutError = std::move(Why);
		}
		return false;
	};
	Out.clear();
	uint64 (*const hashPath)(FStringView) = Desc.HashPath != nullptr ? Desc.HashPath : &HashCookedText;
	uint64 (*const hashBundle)(FStringView) = Desc.HashBundle != nullptr ? Desc.HashBundle : &HashCookedText;
	const SCatalogView noView;
	const SCatalogView& view = Desc.View != nullptr ? *Desc.View : noView;
	CNarrow asU32;

	// Records, ascending by id.
	std::vector<uint32> order(Desc.Records.size());
	std::vector<uint64> ids(Desc.Records.size());
	for (uint32 i = 0u; i < Desc.Records.size(); ++i)
	{
		const SCookedRecordDesc& record = Desc.Records[i];
		if (!record.Id.IsValid() || record.AssetType.IsEmpty())
		{
			return fail(FString::Format("record {} has no id or no asset type", i));
		}
		if (record.Chunks.size() > 0xFFFFu)
		{
			return fail(FString::Format(
				"record {} has {} chunks, more than 65535", record.Id.Guid.ToString(), record.Chunks.size()));
		}
		order[i] = i;
		ids[i] = MakeAssetId64(record.Id).Value;
	}
	std::sort(order.begin(), order.end(), [&ids] (uint32 A, uint32 B) { return ids[A] < ids[B]; });
	for (uint32 i = 1u; i < order.size(); ++i)
	{
		if (ids[order[i]] == ids[order[i - 1u]])
		{
			return fail(FString::Format(
				"COOK002: two records have the id {:016x} ({{{}}} and {{{}}})", ids[order[i]],
				Desc.Records[order[i - 1u]].Id.Guid.ToString(), Desc.Records[order[i]].Id.Guid.ToString()));
		}
	}
	const std::unordered_set<uint64> recordIds(ids.begin(), ids.end());

	// TYPES: the names the records use, each described once.
	std::map<STypeKey, const SCookedTypeDesc*> described;
	for (const SCookedTypeDesc& type : Desc.Types)
	{
		described.emplace(STypeKey { type.Kind, type.Name }, &type);
	}
	std::map<STypeKey, uint16> used;
	const auto use = [&] (ECookedTypeKind Kind, const FString& Name) -> bool
	{
		if (Name.IsEmpty())
		{
			return true;
		}
		const STypeKey key { Kind, Name };
		if (!described.contains(key))
		{
			return false;
		}
		used.emplace(key, uint16 { 0u });
		return true;
	};
	for (const SCookedRecordDesc& record : Desc.Records)
	{
		if (!use(ECookedTypeKind::AssetType, record.AssetType) || !use(ECookedTypeKind::Reflected, record.Type)
			|| !use(ECookedTypeKind::Reflected, record.RowType))
		{
			return fail(FString::Format(
				"record {{{}}} names a type ({}, {}, {}) that no type description gives", record.Id.Guid.ToString(),
				record.AssetType, record.Type, record.RowType));
		}
	}
	// The view's types besides: one may have no record, only cooked keys, or be the row type of a table without rows.
	std::deque<SCookedTypeDesc> ofView;
	for (const std::span<const SCatalogTable> tables : { view.Types, view.Rows })
	{
		for (const SCatalogTable& table : tables)
		{
			const FString name(GetTypeName(table.Type));
			if (table.Type != reflect::InvalidTypeId
				&& !described.contains(STypeKey { ECookedTypeKind::Reflected, name }))
			{
				std::optional<SCookedTypeDesc> type = DescribeCookedReflectedType(table.Type);
				if (!type)
				{
					return fail(
						FString::Format("the view has a table of {}, which this process does not register", name));
				}
				described.emplace(
					STypeKey { ECookedTypeKind::Reflected, name }, &ofView.emplace_back(std::move(*type)));
			}
			if (table.Type != reflect::InvalidTypeId)
			{
				(void)use(ECookedTypeKind::Reflected, name);
			}
			if (!HasWholeArrays(table, table.Owner.IsValid()))
			{
				return fail(FString::Format("the view's table of {} has an array that does not fit its rows", name));
			}
		}
	}
	if (used.size() > NoTypeIndex)
	{
		return fail(FString::Format("{} types, more than {}", used.size(), NoTypeIndex));
	}
	CPool strings(asU32);
	if (!strings.Start(view.Strings))
	{
		return fail("the view's strings are no pool of strings");
	}
	std::vector<const SCookedTypeDesc*> types;
	{
		std::unordered_map<uint64, FString> nameHashes;
		uint16 index = 0u;
		for (auto& [key, slot] : used)
		{
			slot = index++;
			const SCookedTypeDesc* type = described.at(key);
			const uint64 nameHash = HashTypeName(type->Name);
			if (const auto [it, bAdded] = nameHashes.emplace(nameHash, type->Name); !bAdded && it->second != type->Name)
			{
				return fail(FString::Format(
					"COOK002: the type names {} and {} have one hash {:016x}", it->second, type->Name, nameHash));
			}
			types.push_back(type);
		}
	}
	const auto typeIndex = [&used] (ECookedTypeKind Kind, const FString& Name) -> uint16
	{
		return Name.IsEmpty() ? NoTypeIndex : used.at(STypeKey { Kind, Name });
	};

	// The sections.
	std::vector<uint8> sections[SectionCount];
	uint32 counts[SectionCount] = {};
	const auto section = [&sections] (ECookedSection Section) -> std::vector<uint8>&
	{
		return sections[static_cast<uint32>(Section)];
	};
	const auto setCount = [&] (ECookedSection Section, uint64 Count)
	{
		counts[static_cast<uint32>(Section)] = asU32(Count);
	};

	// TYPES and the strings they name.
	{
		std::vector<uint8>& bytes = section(ECookedSection::Types);
		std::vector<uint32> formerNames;
		for (const SCookedTypeDesc* type : types)
		{
			const uint32 name = strings.Add(type->Name);
			const uint32 formerFirst = asU32(formerNames.size());
			for (const FString& former : type->FormerNames)
			{
				formerNames.push_back(strings.Add(former));
			}
			PutU64(bytes, HashTypeName(type->Name));
			PutU32(bytes, name);
			bytes.push_back(static_cast<uint8>(type->Kind));
			bytes.push_back(0u);
			PutU16(bytes, type->Flags);
			PutU32(bytes, type->TypeVersion);
			PutU32(bytes, formerFirst);
			PutU32(bytes, type->FormerNames.size());
			PutU32(bytes, 0u);
			PutHash(bytes, type->SchemaHash);
			PutHash(bytes, type->DefaultsHash);
			PutHash(bytes, type->LayoutHash);
			PutU32(bytes, 0u);
		}
		for (const uint32 former : formerNames)
		{
			PutU32(bytes, former);
		}
		setCount(ECookedSection::Types, types.size());
	}

	// TYPETABLES and ROWTABLES.
	{
		const auto indexOf = [&] (reflect::TypeId Type)
		{
			return typeIndex(ECookedTypeKind::Reflected, FString(GetTypeName(Type)));
		};
		section(ECookedSection::TypeTables) = MakeTables(view.Types, false, indexOf, strings, asU32);
		setCount(ECookedSection::TypeTables, view.Types.size());
		section(ECookedSection::RowTables) = MakeTables(view.Rows, true, indexOf, strings, asU32);
		setCount(ECookedSection::RowTables, view.Rows.size());
	}

	// IDS, RECORDS, CHUNKS, HARDDEPS, NAMES.
	CPool names(asU32);
	std::vector<uint8>& idBytes = section(ECookedSection::Ids);
	std::vector<uint8> guidColumn, subIdColumn, firstChunkColumn, debugNameColumn, assetTypeColumn, typeColumn,
		rowTypeColumn, flagsColumn, chunkColumn, chunkCountColumn;
	std::vector<uint8>& chunkBytes = section(ECookedSection::Chunks);
	std::vector<uint32> depOffsets { 0u };
	std::vector<uint64> depTargets;
	std::vector<uint8> depFlags;
	uint64 chunkCount = 0u;
	for (const uint32 i : order)
	{
		const SCookedRecordDesc& record = Desc.Records[i];
		const uint64 id = ids[i];
		PutU64(idBytes, id);
		guidColumn.insert(guidColumn.end(), record.Id.Guid.Bytes, record.Id.Guid.Bytes + SGuid::Size);
		PutU64(subIdColumn, record.Id.SubId);
		PutU32(firstChunkColumn, record.Chunks.empty() ? NoChunk : asU32(chunkCount));
		PutU32(
			debugNameColumn, Desc.bDebugNames && !record.DebugName.IsEmpty() ? names.Add(record.DebugName) : NoString);
		PutU16(assetTypeColumn, typeIndex(ECookedTypeKind::AssetType, record.AssetType));
		PutU16(typeColumn, typeIndex(ECookedTypeKind::Reflected, record.Type));
		PutU16(rowTypeColumn, typeIndex(ECookedTypeKind::Reflected, record.RowType));
		PutU16(flagsColumn, record.Flags);
		PutU16(chunkColumn, record.Chunk);
		PutU16(chunkCountColumn, record.Chunks.size());
		for (uint32 c = 0u; c < record.Chunks.size(); ++c)
		{
			const SCookedChunkDesc& chunk = record.Chunks[c];
			if (chunk.Codec == EChunkCodec::None && chunk.StoredSize != chunk.RawSize)
			{
				return fail(FString::Format(
					"chunk {} of {{{}}} is stored without a codec but its sizes differ", c, record.Id.Guid.ToString()));
			}
			const SIoChunkId chunkId = SIoChunkId::Make(SAssetId64 { id }, static_cast<uint16>(c), chunk.Kind);
			PutU32(chunkBytes, chunkId.AssetIdLow);
			PutU32(chunkBytes, chunkId.AssetIdHigh);
			PutU16(chunkBytes, chunkId.Index);
			chunkBytes.push_back(static_cast<uint8>(chunk.Kind));
			chunkBytes.push_back(static_cast<uint8>(chunk.Codec));
			PutU32(chunkBytes, chunk.StoredSize);
			PutU64(chunkBytes, chunk.Offset);
			PutU32(chunkBytes, chunk.RawSize);
			PutU32(chunkBytes, 0u);
			PutHash(chunkBytes, chunk.RawHash);
			PutU32(chunkBytes, 0u);
		}
		chunkCount += record.Chunks.size();
		std::unordered_set<uint64> seen;
		for (const auto& [target, bRow] : record.HardDependencies)
		{
			if (!recordIds.contains(target.Value))
			{
				return fail(FString::Format(
					"{{{}}} has a hard dependency on {:016x}, which is no record of the cook",
					record.Id.Guid.ToString(), target.Value));
			}
			if (seen.insert(target.Value).second)
			{
				depTargets.push_back(target.Value);
				depFlags.push_back(bRow ? HardDepFlagRow : 0u);
			}
		}
		depOffsets.push_back(asU32(depTargets.size()));
	}
	setCount(ECookedSection::Ids, order.size());
	setCount(ECookedSection::Chunks, chunkCount);
	{
		std::vector<uint8>& bytes = section(ECookedSection::Records);
		for (const std::vector<uint8>* column : {
			&guidColumn, &subIdColumn, &firstChunkColumn, &debugNameColumn, &assetTypeColumn, &typeColumn,
			&rowTypeColumn, &flagsColumn, &chunkColumn, &chunkCountColumn
		})
		{
			PadTo(bytes, SectionAlignment);
			bytes.insert(bytes.end(), column->begin(), column->end());
		}
		setCount(ECookedSection::Records, order.size());
	}
	{
		std::vector<uint8>& bytes = section(ECookedSection::HardDeps);
		for (const uint32 offset : depOffsets)
		{
			PutU32(bytes, offset);
		}
		PadTo(bytes, SectionAlignment);
		for (const uint64 target : depTargets)
		{
			PutU64(bytes, target);
		}
		PadTo(bytes, SectionAlignment);
		bytes.insert(bytes.end(), depFlags.begin(), depFlags.end());
		setCount(ECookedSection::HardDeps, depTargets.size());
	}

	// ALIASES.
	{
		std::map<uint64, uint64> aliases;
		for (const auto& [alias, canonical] : Desc.Aliases)
		{
			if (!alias.IsValid() || !canonical.IsValid() || alias == canonical)
			{
				continue;
			}
			if (recordIds.contains(alias.Value))
			{
				return fail(FString::Format("COOK002: the alias {:016x} is the id of a record", alias.Value));
			}
			if (const auto [it, bAdded] = aliases.emplace(alias.Value, canonical.Value);
				!bAdded && it->second != canonical.Value)
			{
				return fail(FString::Format(
					"COOK002: the alias {:016x} resolves to {:016x} and {:016x}", alias.Value, it->second,
					canonical.Value));
			}
		}
		std::vector<uint8>& bytes = section(ECookedSection::Aliases);
		for (const auto& [alias, canonical] : aliases)
		{
			PutU64(bytes, alias);
		}
		PadTo(bytes, SectionAlignment);
		for (const auto& [alias, canonical] : aliases)
		{
			PutU64(bytes, canonical);
		}
		setCount(ECookedSection::Aliases, aliases.size());
	}

	// PATHS.
	if (Desc.bPathLookup)
	{
		std::vector<std::pair<uint64, uint64>> paths;
		std::unordered_map<uint64, std::pair<uint64, FString>> byHash;
		for (const uint32 i : order)
		{
			for (const FString& path : Desc.Records[i].Paths)
			{
				const uint64 key = hashPath(path.View());
				if (const auto [it, bAdded] = byHash.emplace(key, std::pair(ids[i], path));
					!bAdded && it->second.first != ids[i])
				{
					// One text (under the fold) for two records is the caller's to settle (the cooker keeps the one dev
					// resolves it to); only two different texts with one hash are a collision.
					if (FString(it->second.second).FoldCase() == FString(path).FoldCase())
					{
						return fail(FString::Format(
							"the path {} is given to two records, {:016x} and {:016x}", path, it->second.first,
							ids[i]));
					}
					return fail(FString::Format(
						"COOK002: the paths {} and {} have one hash {:016x}", it->second.second, path, key));
				}
				paths.emplace_back(key, ids[i]);
			}
		}
		std::sort(paths.begin(), paths.end());
		paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
		std::vector<uint8>& bytes = section(ECookedSection::Paths);
		for (const auto& [key, id] : paths)
		{
			PutU64(bytes, key);
			PutU64(bytes, id);
		}
		setCount(ECookedSection::Paths, paths.size());
	}

	// PRIMARY. A name an asset had before leads to it like its own, whose text the entry gives.
	{
		struct SPrimary
		{
			uint64 AliasHash, NameHash, Id;
			uint32 Alias, Name;
		};
		std::vector<SPrimary> primary;
		for (const uint32 i : order)
		{
			const SCookedRecordDesc& record = Desc.Records[i];
			if (record.PrimaryAlias.IsEmpty() || record.PrimaryName.IsEmpty())
			{
				continue;
			}
			SPrimary entry {
				HashCookedText(record.PrimaryAlias), HashCookedText(record.PrimaryName), ids[i],
				strings.Add(record.PrimaryAlias), strings.Add(record.PrimaryName)
			};
			primary.push_back(entry);
			for (const FString& former : record.FormerNames)
			{
				entry.NameHash = HashCookedText(former);
				primary.push_back(entry);
			}
		}
		std::sort(primary.begin(), primary.end(), [] (const SPrimary& A, const SPrimary& B)
		{
			return std::tie(A.AliasHash, A.NameHash, A.Id) < std::tie(B.AliasHash, B.NameHash, B.Id);
		});
		primary.erase(std::unique(primary.begin(), primary.end(), [] (const SPrimary& A, const SPrimary& B)
		{
			return A.AliasHash == B.AliasHash && A.NameHash == B.NameHash && A.Id == B.Id;
		}), primary.end());
		for (uint32 i = 1u; i < primary.size(); ++i)
		{
			if (primary[i].AliasHash == primary[i - 1u].AliasHash && primary[i].NameHash == primary[i - 1u].NameHash)
			{
				return fail(FString::Format(
					"COOK002: the primary names of {:016x} and {:016x} have one hash", primary[i - 1u].Id,
					primary[i].Id));
			}
		}
		std::vector<uint8>& bytes = section(ECookedSection::Primary);
		for (const SPrimary& entry : primary)
		{
			PutU64(bytes, entry.AliasHash);
			PutU64(bytes, entry.NameHash);
			PutU64(bytes, entry.Id);
			PutU32(bytes, entry.Alias);
			PutU32(bytes, entry.Name);
		}
		setCount(ECookedSection::Primary, primary.size());
	}

	// BUNDLES.
	{
		struct SBundle
		{
			uint64 Id, NameHash;
			const SCookedBundleDesc* Desc;
		};
		std::vector<SBundle> bundles;
		std::unordered_map<uint64, FString> byHash;
		for (const uint32 i : order)
		{
			for (const SCookedBundleDesc& bundle : Desc.Records[i].Bundles)
			{
				const uint64 key = hashBundle(bundle.Name.View());
				const FString folded = bundle.Name.FoldCase();
				if (const auto [it, bAdded] = byHash.emplace(key, folded); !bAdded && it->second != folded)
				{
					return fail(FString::Format(
						"COOK002: the bundle names {} and {} have one hash {:016x}", it->second, folded, key));
				}
				bundles.push_back(SBundle { ids[i], key, &bundle });
			}
		}
		std::sort(bundles.begin(), bundles.end(), [] (const SBundle& A, const SBundle& B)
		{
			return std::tie(A.Id, A.NameHash) < std::tie(B.Id, B.NameHash);
		});
		for (uint32 i = 1u; i < bundles.size(); ++i)
		{
			if (bundles[i].Id == bundles[i - 1u].Id && bundles[i].NameHash == bundles[i - 1u].NameHash)
			{
				return fail(FString::Format("{:016x} has the bundle {} twice", bundles[i].Id, bundles[i].Desc->Name));
			}
		}
		std::vector<uint8>& bytes = section(ECookedSection::Bundles);
		std::vector<uint64> members;
		for (const SBundle& bundle : bundles)
		{
			const size_t first = members.size();
			for (const SAssetId64 member : bundle.Desc->Members)
			{
				if (!recordIds.contains(member.Value))
				{
					return fail(FString::Format(
						"bundle {} of {:016x} has the member {:016x}, which is no record of the cook",
						bundle.Desc->Name, bundle.Id, member.Value));
				}
				members.push_back(member.Value);
			}
			std::sort(members.begin() + first, members.end());
			members.erase(std::unique(members.begin() + first, members.end()), members.end());
			PutU64(bytes, bundle.Id);
			PutU64(bytes, bundle.NameHash);
			PutU32(bytes, strings.Add(bundle.Desc->Name));
			PutU32(bytes, asU32(first));
			PutU32(bytes, asU32(members.size() - first));
			PutU32(bytes, 0u);
		}
		for (const uint64 member : members)
		{
			PutU64(bytes, member);
		}
		setCount(ECookedSection::Bundles, bundles.size());
	}

	section(ECookedSection::Names) = std::move(names.Bytes);
	setCount(ECookedSection::Names, names.Count);
	section(ECookedSection::Strings) = std::move(strings.Bytes);
	setCount(ECookedSection::Strings, strings.Count);

	// The file: header, table, sections at 16-byte offsets.
	const hash::SContentHash cookId = hash::HashContent(std::span<const uint8>(section(ECookedSection::Chunks)));
	Out.resize(HeaderBytes, 0u);
	std::memcpy(Out.data(), Magic, sizeof(Magic));
	uint64 offsets[SectionCount] = {};
	for (uint32 s = 0u; s < SectionCount; ++s)
	{
		PadTo(Out, SectionAlignment);
		offsets[s] = Out.size();
		Out.insert(Out.end(), sections[s].begin(), sections[s].end());
	}
	std::vector<uint8> header;
	header.reserve(HeaderBytes);
	header.insert(header.end(), Magic, Magic + sizeof(Magic));
	PutU32(header, FormatVersion);
	PutU32(header, SectionCount);
	const FStringView target = GetTargetDesc(Desc.Target).Name;
	header.insert(
		header.end(), reinterpret_cast<const uint8*>(target.GetData()),
		reinterpret_cast<const uint8*>(target.GetData()) + target.Len());
	header.resize(16u + TargetNameBytes, 0u);
	PutHash(header, cookId);
	PutU32(header, (Desc.bDebugNames ? HeaderFlagDebugNames : 0u) | (Desc.bPathLookup ? HeaderFlagPathLookup : 0u));
	PutU32(header, order.size());
	PutU32(header, types.size());
	PutU32(header, chunkCount);
	PutU32(header, 0u);
	PutU64(header, 0u);   // HeaderHash, below
	for (uint32 s = 0u; s < SectionCount; ++s)
	{
		PutU32(header, s);
		PutU32(header, counts[s]);
		PutU64(header, offsets[s]);
		PutU64(header, sections[s].size());
		PutU64(header, hash::Xxh3_64(std::span<const uint8>(sections[s])));
	}
	frt_assert(header.size() == HeaderBytes);
	const uint64 headerHash = hash::Xxh3_64(std::span<const uint8>(header));
	for (uint32 b = 0u; b < 8u; ++b)
	{
		header[HeaderHashOffset + b] = static_cast<uint8>(headerHash >> (8u * b));
	}
	std::memcpy(Out.data(), header.data(), HeaderBytes);
	if (asU32.bLost)
	{
		Out.clear();
		return fail("it has more entries or bytes than its 32-bit counts and offsets hold");
	}
	if (OutCookId != nullptr)
	{
		*OutCookId = cookId;
	}
	return true;
}
}
