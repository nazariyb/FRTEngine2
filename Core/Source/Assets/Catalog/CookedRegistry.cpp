#include "Assets/Catalog/CookedRegistry.h"

#include <algorithm>
#include <cstring>
#include <numeric>
#include <tuple>
#include <utility>

#include "Asserts.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/ByteStream.h"
#include "Assets/Catalog/CatalogQuery.h"
#include "Assets/Catalog/CatalogView.h"
#include "Assets/PrimaryAssetId.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryTables.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
namespace cooked_registry
{
FStringView GetSectionName (ECookedSection Section) noexcept
{
	constexpr FStringLiteral Names[] = {
		"IDS", "RECORDS", "REMOVES", "HARDDEPS", "CLOSURE", "ALIASES", "PATHS", "PRIMARY", "BUNDLES", "TYPES",
		"TYPETABLES", "ROWTABLES", "NAMES", "STRINGS", "CHUNKS"
	};
	static_assert(std::size(Names) == SectionCount);
	const uint32 index = static_cast<uint32>(Section);
	return index < SectionCount ? FStringView(Names[index]) : FStringView("?");
}

uint64 HashCookedText (FStringView Text) noexcept
{
	// ASCII folds byte for byte (FString::FoldCase lowers A-Z and leaves every other byte below 0x80 alone).
	if (Text.Len() <= 256u)
	{
		char folded[256];
		uint8 bits = 0u;
		const char* data = Text.GetData();
		for (uint32 i = 0u; i < Text.Len(); ++i)
		{
			const uint8 c = static_cast<uint8>(data[i]);
			bits |= c;
			folded[i] = static_cast<char>(c + (static_cast<uint8>(c - uint8('A')) < 26u ? 32u : 0u));
		}
		if ((bits & 0x80u) == 0u)
		{
			return hash::Xxh3_64(FStringView(folded, Text.Len()));
		}
	}
	return hash::Xxh3_64(FString(Text).FoldCase().View());
}

uint64 HashTypeName (FStringView Name) noexcept
{
	return hash::Xxh3_64(Name);
}
}


FString GetLooseChunkPath (SAssetId64 Asset)
{
	const FString hex = FString::Format("{:016x}", Asset.Value);
	return FString::Format("{}/{}/{}.chunk", LooseChunksDirectory, hex.View().Left(2u), hex);
}


namespace
{
using namespace cooked_registry;

[[nodiscard]] uint16 LoadU16 (const uint8* Bytes) noexcept
{
	return static_cast<uint16>(Bytes[0] | (Bytes[1] << 8u));
}

[[nodiscard]] uint32 LoadU32 (const uint8* Bytes) noexcept
{
	return static_cast<uint32>(Bytes[0]) | (static_cast<uint32>(Bytes[1]) << 8u)
		| (static_cast<uint32>(Bytes[2]) << 16u) | (static_cast<uint32>(Bytes[3]) << 24u);
}

[[nodiscard]] uint64 LoadU64 (const uint8* Bytes) noexcept
{
	return static_cast<uint64>(LoadU32(Bytes)) | (static_cast<uint64>(LoadU32(Bytes + 4)) << 32u);
}

[[nodiscard]] hash::SContentHash LoadHash (const uint8* Bytes) noexcept
{
	hash::SContentHash out;
	std::memcpy(out.Bytes, Bytes, hash::SContentHash::Size);
	return out;
}

[[nodiscard]] constexpr uint64 AlignUp (uint64 Value, uint64 Alignment) noexcept
{
	return (Value + Alignment - 1u) / Alignment * Alignment;
}

// A pool of { u32 Length; bytes }: the string at Offset, or nullopt when it does not lie inside the pool.
[[nodiscard]] std::optional<FStringView> ReadPoolString (std::span<const uint8> Pool, uint32 Offset) noexcept
{
	if (static_cast<uint64>(Offset) + 4u > Pool.size())
	{
		return std::nullopt;
	}
	const uint32 length = LoadU32(Pool.data() + Offset);
	if (static_cast<uint64>(Offset) + 4u + length > Pool.size())
	{
		return std::nullopt;
	}
	return FStringView(reinterpret_cast<const char*>(Pool.data() + Offset + 4u), length);
}

// The same question of a text cell, asked for every one of a big table: true where ReadPoolString finds a string.
[[nodiscard]] bool IsPoolString (std::span<const uint8> Pool, uint32 Offset) noexcept
{
	uint32 length = 0u;
	if (Pool.size() < sizeof(length) || Offset > Pool.size() - sizeof(length))
	{
		return false;
	}
	std::memcpy(&length, Pool.data() + Offset, sizeof(length));
	return length <= Pool.size() - sizeof(length) - Offset;
}

[[nodiscard]] FString Hex64 (uint64 Value)
{
	return FString::Format("{:016x}", Value);
}


// A section's bytes, its columns read one after the other, each 16-byte aligned from the section's start.
class CColumnReader
{
public:
	CColumnReader (std::span<const uint8> Section) noexcept
		: Bytes(Section)
	{}

	// The next column of Count elements of Size bytes; nullopt when it does not fit.
	[[nodiscard]] std::optional<std::span<const uint8>> Next (uint64 Count, uint32 Size) noexcept
	{
		const uint64 begin = AlignUp(Cursor, SectionAlignment);
		const uint64 bytes = Count * Size;
		if (bytes / (Size == 0u ? 1u : Size) != Count || begin + bytes > Bytes.size())
		{
			return std::nullopt;
		}
		Cursor = begin + bytes;
		return Bytes.subspan(static_cast<size_t>(begin), static_cast<size_t>(bytes));
	}

	// Everything was read (trailing zero padding to the section's 16-byte end allowed).
	[[nodiscard]] bool IsAtEnd () const noexcept { return AlignUp(Cursor, SectionAlignment) >= Bytes.size(); }

private:
	std::span<const uint8> Bytes;
	uint64 Cursor = 0u;
};


// The arrays of TYPETABLES or ROWTABLES, read where they are: each where its entry says, none before the end of the last, so
// that a file costs its size to check, whatever it says.
class CArrayReader
{
public:
	CArrayReader (std::span<const uint8> Section, uint64 First) noexcept
		: Bytes(Section)
		, Cursor(First)
	{}

	template <typename T>
	[[nodiscard]] bool Next (uint64 At, uint64 Count, std::span<const T>& Out) noexcept
	{
		static_assert(alignof(T) <= TableArrayAlignment);
		if (At < Cursor || At % TableArrayAlignment != 0u || At > Bytes.size()
			|| Count > (Bytes.size() - At) / sizeof(T))
		{
			return false;
		}
		Out = std::span<const T>(reinterpret_cast<const T*>(Bytes.data() + At), static_cast<size_t>(Count));
		Cursor = At + Count * sizeof(T);
		return true;
	}

private:
	std::span<const uint8> Bytes;
	uint64 Cursor = 0u;
};


// A BUNDLES entry as the file has it.
struct SBundleEntry
{
	uint64 Id = 0u;
	uint64 NameHash = 0u;
	uint32 Name = NoString;
	uint32 First = 0u;
	uint32 Count = 0u;
	uint32 Zero = 0u;
};


static_assert(sizeof(SBundleEntry) == BundleEntryBytes);
static_assert(sizeof(SCatalogKeyId) == 16u);

// Whether a row past the last has a bit.
[[nodiscard]] bool HasStrayBits (std::span<const uint64> Bits, uint64 Rows) noexcept
{
	return Rows % 64u != 0u && (Bits.back() >> (Rows % 64u)) != 0u;
}

[[nodiscard]] bool IsAscending (std::span<const uint64> Ids) noexcept
{
	return std::adjacent_find(Ids.begin(), Ids.end(), [] (uint64 A, uint64 B) { return A >= B; }) == Ids.end();
}

[[nodiscard]] FStringView GetTagTypeName (ETagType Type) noexcept
{
	constexpr FStringLiteral Names[] = {
		"None", "Int64", "Double", "Bool", "Name", "String", "Enum", "AssetRef", "RowRef"
	};
	static_assert(std::size(Names) == static_cast<size_t>(ETagType::RowRef) + 1u);
	return Names[static_cast<uint32>(Type)];
}

[[nodiscard]] const reflect::STagKeyInfo* FindTagKey (reflect::TypeId Type, FStringView Name) noexcept
{
	const std::span<const reflect::STagKeyInfo> keys = GetTagKeys(Type);
	const auto it =
		std::find_if(keys.begin(), keys.end(), [Name] (const reflect::STagKeyInfo& Key) { return Key.Name == Name; });
	return it != keys.end() ? &*it : nullptr;
}

// Whether a rule file's Cook.CookedTags may list the key for the type: an engine type's, or one the type has from such a base.
[[nodiscard]] bool IsListableKey (reflect::TypeId Type, FStringView Key) noexcept
{
	for (const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(Type); info != nullptr;
		info = reflect::CTypeRegistry::Get().Get(Type))
	{
		if (info->Name.StartsWith("frt.") && FindTagKey(Type, Key) != nullptr)
		{
			return true;
		}
		if (info->Base == reflect::InvalidTypeId)
		{
			return false;
		}
		Type = info->Base;
	}
	return false;
}

/**
 * Why the table's columns are not the ones a cook by this executable gives a table of its type, or empty. A schema hash does
 * not cover it: meta::CookTag and a computed tag change no byte of an asset.
 */
[[nodiscard]] FString CheckTableKeys (const SCatalogTable& Table, bool bRowTable)
{
	const reflect::STypeInfo& type = *reflect::CTypeRegistry::Get().Get(Table.Type);
	const bool bRowType = type.Role == reflect::ETypeRole::TableRow;
	const auto mismatch = [&type] (FStringView What)
	{
		return FString::Format(
			"was cooked with other query keys of {} than this executable's: {}; package the game again (FRT.bat package)",
			type.Name, What);
	};
	if (bRowType && HasAnyFlags(type.Flags, reflect::EFieldFlags::CookRowTags) == Table.Columns.empty())
	{
		return mismatch(
			Table.Columns.empty()
				? "it has none for the rows, which meta::CookRowTags cooks here"
				: "it has the rows', which are not cooked here");
	}
	if (Table.Columns.empty() && bRowTable)
	{
		return {};
	}
	const auto isSystem = [] (const SCatalogColumn& Column, ESystemColumn System)
	{
		return Column.Name == GetSystemColumnName(System);
	};
	bool bName = false;
	bool bPrimaryName = false;
	for (const SCatalogColumn& column : Table.Columns)
	{
		const bool bLabels = isSystem(column, ESystemColumn::Labels);
		if (bLabels || isSystem(column, ESystemColumn::Name) || isSystem(column, ESystemColumn::PrimaryName))
		{
			if (column.Type != ETagType::Name || column.bMultiValue != bLabels)
			{
				return mismatch(FString::Format("{} is no name", column.Name));
			}
			bName = bName || isSystem(column, ESystemColumn::Name);
			bPrimaryName = bPrimaryName || isSystem(column, ESystemColumn::PrimaryName);
			continue;
		}
		const reflect::STagKeyInfo* const key = FindTagKey(Table.Type, column.Name);
		if (key == nullptr)
		{
			return mismatch(FString::Format("{} is no key here", column.Name));
		}
		if (key->Type != column.Type || HasAnyFlags(key->Flags, ETagFlags::MultiValue) != column.bMultiValue)
		{
			return mismatch(FString::Format(
				"{} is {}{} there and {}{} here", column.Name, GetTagTypeName(column.Type),
				column.bMultiValue ? "[]" : "", GetTagTypeName(key->Type),
				HasAnyFlags(key->Flags, ETagFlags::MultiValue) ? "[]" : ""));
		}
		if (!HasAnyFlags(key->Flags, ETagFlags::CookTag) && !IsListableKey(Table.Type, column.Name))
		{
			return mismatch(FString::Format("{} is not cooked here", column.Name));
		}
	}
	for (const reflect::STagKeyInfo& key : GetTagKeys(Table.Type))
	{
		if (HasAnyFlags(key.Flags, ETagFlags::CookTag) && FindCatalogColumn(Table, key.Name) == nullptr)
		{
			return mismatch(FString::Format("it has no {}, which is cooked here", key.Name));
		}
	}
	if (!bName)
	{
		return mismatch("it has no $Name");
	}
	if (bPrimaryName != (!bRowType && !GetPrimaryAlias(GetDefaultAssetType(Table.Type), Table.Type).IsEmpty()))
	{
		return mismatch(bPrimaryName ? "its assets are not primary here" : "its assets are primary here");
	}
	return {};
}

// Whether every cook by this executable has a table of the type, whatever assets and rule files the project has: the type has
// a key with meta::CookTag, and if it is a row type, meta::CookRowTags. CheckTableKeys refuses it without columns.
[[nodiscard]] bool CooksKeys (reflect::TypeId Type) noexcept
{
	if (!IsBoundRecordType(Type))
	{
		return false;
	}
	const reflect::STypeInfo& type = *reflect::CTypeRegistry::Get().Get(Type);
	const std::span<const reflect::STagKeyInfo> keys = GetTagKeys(Type);
	return (type.Role != reflect::ETypeRole::TableRow || HasAnyFlags(type.Flags, reflect::EFieldFlags::CookRowTags))
		&& std::any_of(
			keys.begin(), keys.end(),
			[] (const reflect::STagKeyInfo& Key) { return HasAnyFlags(Key.Flags, ETagFlags::CookTag); });
}
}


struct CCookedRegistry::SImpl
{
	struct SPrimary
	{
		uint64 AliasHash = 0u;
		uint64 NameHash = 0u;
		uint64 Id = 0u;
		uint32 Alias = NoString;
		uint32 Name = NoString;
	};


	std::vector<uint8> Owned;   // what Bytes lies in, unless it is the caller's
	std::span<const uint8> Bytes;
	bool bMounted = false;
	bool bRemapped = false;
	FString TargetName;
	hash::SContentHash CookId;
	uint32 Flags = 0u;
	std::vector<SSectionInfo> Sections;

	std::vector<uint64> Ids;
	std::vector<SGuid> Guids;
	std::vector<uint64> SubIds;
	std::vector<uint32> FirstChunk;
	std::vector<uint32> DebugName;
	std::vector<uint16> AssetType;
	std::vector<uint16> Type;
	std::vector<uint16> RowType;
	std::vector<uint16> RecordFlags;
	std::vector<uint16> ChunkIds;
	std::vector<uint16> ChunkCount;
	std::vector<SCatalogEntry> Entries;

	std::vector<uint32> DepOffsets;
	std::vector<uint64> DepTargets;
	std::vector<uint8> DepFlags;
	std::vector<uint64> AliasKeys;
	std::vector<uint64> AliasValues;
	std::vector<std::pair<uint64, uint64>> Paths;
	std::vector<SPrimary> Primary;
	std::vector<SCookedType> Types;
	std::vector<SCookedChunk> Chunks;

	std::span<const uint8> NamesPool;
	std::span<const uint8> StringsPool;

	// BUNDLES, and the view over TYPETABLES, ROWTABLES and STRINGS: all but the columns' and the tables' own arrays in Bytes.
	std::span<const SBundleEntry> Bundles;
	std::span<const uint64> BundleMembers;
	std::vector<SCatalogColumn> TypeColumns;
	std::vector<SCatalogColumn> RowColumns;
	std::vector<SCatalogTable> TypeTables;
	std::vector<SCatalogTable> RowTables;
	std::vector<uint16> TypeTableTypes;   // the TYPES entry of each table
	std::vector<uint16> RowTableTypes;
	SCatalogView View;

	void Reset ()
	{
		const uint64 revision = View.Revision;
		*this = SImpl {};
		View.Revision = revision + 1u;
	}

	[[nodiscard]] std::optional<uint32> FindRecord (uint64 Id) const noexcept
	{
		const auto it = std::lower_bound(Ids.begin(), Ids.end(), Id);
		if (it == Ids.end() || *it != Id)
		{
			return std::nullopt;
		}
		return static_cast<uint32>(it - Ids.begin());
	}

	[[nodiscard]] std::optional<uint64> FindAlias (uint64 Id) const noexcept
	{
		const auto it = std::lower_bound(AliasKeys.begin(), AliasKeys.end(), Id);
		if (it == AliasKeys.end() || *it != Id)
		{
			return std::nullopt;
		}
		return AliasValues[static_cast<size_t>(it - AliasKeys.begin())];
	}

	[[nodiscard]] std::optional<uint64> FindPath (FStringView MountPath) const noexcept
	{
		const uint64 key = HashCookedText(MountPath);
		const auto it = std::lower_bound(Paths.begin(), Paths.end(), std::pair<uint64, uint64>(key, 0u));
		if (it == Paths.end() || it->first != key)
		{
			return std::nullopt;
		}
		return it->second;
	}

	// Whether the record is a table (its asset type frt.DataTable, remapped or by name): only a table has rows.
	[[nodiscard]] bool IsTable (uint32 Record) const noexcept
	{
		const SCookedType* const type = GetTypeEntry(AssetType[Record]);
		if (type == nullptr)
		{
			return false;
		}
		if (type->AssetType != EAssetTypeIndex::Invalid)
		{
			return type->AssetType == EAssetTypeIndex::DataTable;
		}
		return type->Name == CAssetTypeRegistry::Get().Get(EAssetTypeIndex::DataTable).Name;
	}

	[[nodiscard]] FStringView GetString (uint32 Offset) const noexcept
	{
		return Offset == NoString ? FStringView() : ReadPoolString(StringsPool, Offset).value_or(FStringView());
	}

	[[nodiscard]] const SCookedType* GetTypeEntry (uint16 Index) const noexcept
	{
		return Index < Types.size() ? &Types[Index] : nullptr;
	}

	// Parses and checks Bytes (see the header comment); the reason of the first failure, or empty.
	FString Parse (const SCookedMountOptions& Options);
	FString ParseSections ();
	// The two table sections, whose layout but for the third array is one.
	FString ParseTables (
		ECookedSection Section,
		std::vector<SCatalogTable>& OutTables,
		std::vector<uint16>& OutTypes,
		std::vector<SCatalogColumn>& OutColumns);
	// Each table's rows against the records.
	FString CheckTables () const;
	FString ParseBundles ();
	FString RemapTypes ();
	// The tables' types as this process has them, and their keys.
	FString BindTables ();
};


FString CCookedRegistry::SImpl::Parse (const SCookedMountOptions& Options)
{
	if (Bytes.size() < HeaderBytes)
	{
		return FString::Format("is {} bytes, shorter than its {}-byte header", Bytes.size(), HeaderBytes);
	}
	const uint8* header = Bytes.data();
	if (std::memcmp(header, Magic, sizeof(Magic)) != 0)
	{
		return "is not a cooked registry (no FRTCREG1 magic)";
	}
	const uint32 version = LoadU32(header + 8);
	if (version < FormatVersion)
	{
		// An older cook's: a package is always remade with its executable.
		return FString::Format(
			"has format version {}, an older cook's; this executable reads version {}: package the game again "
			"(FRT.bat package), which cooks it anew",
			version, FormatVersion);
	}
	if (version != FormatVersion)
	{
		return FString::Format("has format version {}; this executable reads version {}", version, FormatVersion);
	}
	if (LoadU32(header + 12) != SectionCount)
	{
		return FString::Format("has {} sections; format {} has {}", LoadU32(header + 12), FormatVersion, SectionCount);
	}
	{
		std::vector<uint8> copy(Bytes.begin(), Bytes.begin() + HeaderBytes);
		std::memset(copy.data() + HeaderHashOffset, 0, 8u);
		if (hash::Xxh3_64(std::span<const uint8>(copy)) != LoadU64(header + HeaderHashOffset))
		{
			return "has a header whose checksum does not match";
		}
	}
	const char* targetBytes = reinterpret_cast<const char*>(header + 16);
	uint32 targetLength = 0u;
	while (targetLength < TargetNameBytes && targetBytes[targetLength] != '\0')
	{
		++targetLength;
	}
	TargetName = FString(FStringView(targetBytes, targetLength));
	CookId = LoadHash(header + 48);
	Flags = LoadU32(header + 68);

	Sections.resize(SectionCount);
	for (uint32 i = 0u; i < SectionCount; ++i)
	{
		const uint8* entry = header + HeaderFixedBytes + i * SectionEntryBytes;
		SSectionInfo& section = Sections[i];
		section.Section = static_cast<ECookedSection>(i);
		const uint32 id = LoadU32(entry);
		section.Count = LoadU32(entry + 4);
		section.Offset = LoadU64(entry + 8);
		section.Size = LoadU64(entry + 16);
		section.Hash = LoadU64(entry + 24);
		const FStringView name = GetSectionName(section.Section);
		if (id != i)
		{
			return FString::Format("lists section {} where {} belongs", id, name);
		}
		if (section.Offset < HeaderBytes || section.Offset % SectionAlignment != 0u || section.Offset > Bytes.size()
			|| section.Size > Bytes.size() - section.Offset)
		{
			return FString::Format(
				"has a {} section outside the file (offset {}, {} bytes, file {} bytes)", name, section.Offset,
				section.Size, Bytes.size());
		}
		if (hash::Xxh3_64(std::span<const uint8>(Bytes).subspan(
			static_cast<size_t>(section.Offset), static_cast<size_t>(section.Size))) != section.Hash)
		{
			return FString::Format("has a {} section whose checksum does not match", name);
		}
	}

	if (Options.Target)
	{
		const FStringView expected = GetTargetDesc(*Options.Target).Name;
		if (TargetName.View() != expected)
		{
			return FString::Format("was cooked for {}; this executable loads {}", TargetName, expected);
		}
	}
	const SSectionInfo& chunks = Sections[static_cast<uint32>(ECookedSection::Chunks)];
	const hash::SContentHash cookId = hash::HashContent(
		std::span<const uint8>(Bytes).subspan(static_cast<size_t>(chunks.Offset), static_cast<size_t>(chunks.Size)));
	if (cookId != CookId)
	{
		return FString::Format(
			"has CookId {}, but its CHUNKS section hashes to {}", CookId.ToString(), cookId.ToString());
	}

	if (FString error = ParseSections(); !error.IsEmpty())
	{
		return error;
	}
	if (Options.bRemapTypes)
	{
		if (FString error = RemapTypes(); !error.IsEmpty())
		{
			return error;
		}
		if (FString error = BindTables(); !error.IsEmpty())
		{
			return error;
		}
		bRemapped = true;
	}
	View = SCatalogView {
		TypeTables, RowTables, { reinterpret_cast<const char*>(StringsPool.data()), StringsPool.size() }, View.Revision
	};
	Entries.resize(Ids.size());
	for (uint32 i = 0u; i < Ids.size(); ++i)
	{
		SCatalogEntry& entry = Entries[i];
		entry.Index = i;
		if (const SCookedType* type = GetTypeEntry(AssetType[i]))
		{
			entry.AssetType = type->AssetType;
		}
		if (const SCookedType* type = GetTypeEntry(Type[i]))
		{
			entry.Type = type->Type;
		}
		if (const SCookedType* type = GetTypeEntry(RowType[i]))
		{
			entry.RowType = type->Type;
		}
	}
	return {};
}

FString CCookedRegistry::SImpl::ParseSections ()
{
	const auto section = [this] (ECookedSection Section) -> std::span<const uint8>
	{
		const SSectionInfo& info = Sections[static_cast<uint32>(Section)];
		return std::span<const uint8>(Bytes).subspan(static_cast<size_t>(info.Offset), static_cast<size_t>(info.Size));
	};
	const auto count = [this] (ECookedSection Section) { return Sections[static_cast<uint32>(Section)].Count; };
	const auto malformed = [] (ECookedSection Section, FStringView Why)
	{
		return FString::Format("has a malformed {} section: {}", GetSectionName(Section), Why);
	};
	const uint8* header = Bytes.data();
	const uint32 recordCount = LoadU32(header + 72);
	const uint32 typeCount = LoadU32(header + 76);
	const uint32 chunkCount = LoadU32(header + 80);

	NamesPool = section(ECookedSection::Names);
	StringsPool = section(ECookedSection::Strings);

	// IDS.
	if (count(ECookedSection::Ids) != recordCount || count(ECookedSection::Records) != recordCount)
	{
		return malformed(
			ECookedSection::Ids,
			FString::Format(
				"counts {} and {} for {} records", count(ECookedSection::Ids), count(ECookedSection::Records),
				recordCount));
	}
	{
		CColumnReader reader(section(ECookedSection::Ids));
		const std::optional<std::span<const uint8>> ids = reader.Next(recordCount, 8u);
		if (!ids || !reader.IsAtEnd())
		{
			return malformed(ECookedSection::Ids, "its size does not fit its count");
		}
		Ids.resize(recordCount);
		for (uint32 i = 0u; i < recordCount; ++i)
		{
			Ids[i] = LoadU64(ids->data() + i * 8u);
			if (Ids[i] == 0u || (i > 0u && Ids[i] <= Ids[i - 1u]))
			{
				return malformed(ECookedSection::Ids, "the ids are not strictly ascending and nonzero");
			}
		}
	}

	// TYPES, before RECORDS names them.
	{
		const std::span<const uint8> bytes = section(ECookedSection::Types);
		if (count(ECookedSection::Types) != typeCount || static_cast<uint64>(typeCount) * TypeEntryBytes > bytes.size())
		{
			return malformed(ECookedSection::Types, "its count does not fit");
		}
		const uint8* former = bytes.data() + static_cast<size_t>(typeCount) * TypeEntryBytes;
		const uint64 formerBytes = bytes.size() - static_cast<uint64>(typeCount) * TypeEntryBytes;
		uint64 formerRead = 0u;   // each type's follow the last one's
		Types.resize(typeCount);
		for (uint32 i = 0u; i < typeCount; ++i)
		{
			const uint8* entry = bytes.data() + static_cast<size_t>(i) * TypeEntryBytes;
			SCookedType& type = Types[i];
			type.NameHash = LoadU64(entry);
			const std::optional<FStringView> name = ReadPoolString(StringsPool, LoadU32(entry + 8));
			if (!name || name->IsEmpty() || entry[12] > static_cast<uint8>(ECookedTypeKind::Reflected))
			{
				return malformed(ECookedSection::Types, FString::Format("entry {} has no name or an unknown kind", i));
			}
			type.Name = *name;
			if (HashTypeName(type.Name) != type.NameHash)
			{
				return malformed(
					ECookedSection::Types, FString::Format("the name hash of {} does not match its name", type.Name));
			}
			type.Kind = static_cast<ECookedTypeKind>(entry[12]);
			if (i > 0u
				&& (type.Kind != Types[i - 1u].Kind
					? type.Kind < Types[i - 1u].Kind
					: binary::CompareBytes(Types[i - 1u].Name, type.Name) >= 0))
			{
				return malformed(ECookedSection::Types, FString::Format("the types are not in order at {}", type.Name));
			}
			type.Flags = LoadU16(entry + 14);
			type.TypeVersion = LoadU32(entry + 16);
			const uint32 formerFirst = LoadU32(entry + 20);
			const uint32 formerCount = LoadU32(entry + 24);
			type.SchemaHash = LoadHash(entry + 32);
			type.DefaultsHash = LoadHash(entry + 52);
			type.LayoutHash = LoadHash(entry + 72);
			if (formerFirst != formerRead || formerCount > formerBytes / 4u - formerRead)
			{
				return malformed(
					ECookedSection::Types,
					FString::Format("the former names of {} are not where they belong", type.Name));
			}
			formerRead += formerCount;
			for (uint32 f = 0u; f < formerCount; ++f)
			{
				const std::optional<FStringView> formerName =
					ReadPoolString(StringsPool, LoadU32(former + (static_cast<size_t>(formerFirst) + f) * 4u));
				if (!formerName || formerName->IsEmpty())
				{
					return malformed(
						ECookedSection::Types, FString::Format("a former name of {} is not in STRINGS", type.Name));
				}
				type.FormerNames.push_back(*formerName);
			}
		}
		if (formerRead * 4u != formerBytes)
		{
			return malformed(ECookedSection::Types, "its size does not fit its former names");
		}
	}

	// RECORDS.
	{
		CColumnReader reader(section(ECookedSection::Records));
		const auto guid = reader.Next(recordCount, 16u);
		const auto subId = reader.Next(recordCount, 8u);
		const auto firstChunk = reader.Next(recordCount, 4u);
		const auto debugName = reader.Next(recordCount, 4u);
		const auto assetType = reader.Next(recordCount, 2u);
		const auto type = reader.Next(recordCount, 2u);
		const auto rowType = reader.Next(recordCount, 2u);
		const auto flags = reader.Next(recordCount, 2u);
		const auto chunk = reader.Next(recordCount, 2u);
		const auto chunkCountColumn = reader.Next(recordCount, 2u);
		if (!guid || !subId || !firstChunk || !debugName || !assetType || !type || !rowType || !flags || !chunk
			|| !chunkCountColumn || !reader.IsAtEnd())
		{
			return malformed(ECookedSection::Records, "its size does not fit its columns");
		}
		Guids.resize(recordCount);
		SubIds.resize(recordCount);
		FirstChunk.resize(recordCount);
		DebugName.resize(recordCount);
		AssetType.resize(recordCount);
		Type.resize(recordCount);
		RowType.resize(recordCount);
		RecordFlags.resize(recordCount);
		ChunkIds.resize(recordCount);
		ChunkCount.resize(recordCount);
		for (uint32 i = 0u; i < recordCount; ++i)
		{
			std::memcpy(Guids[i].Bytes, guid->data() + i * 16u, 16u);
			SubIds[i] = LoadU64(subId->data() + i * 8u);
			FirstChunk[i] = LoadU32(firstChunk->data() + i * 4u);
			DebugName[i] = LoadU32(debugName->data() + i * 4u);
			AssetType[i] = LoadU16(assetType->data() + i * 2u);
			Type[i] = LoadU16(type->data() + i * 2u);
			RowType[i] = LoadU16(rowType->data() + i * 2u);
			RecordFlags[i] = LoadU16(flags->data() + i * 2u);
			ChunkIds[i] = LoadU16(chunk->data() + i * 2u);
			ChunkCount[i] = LoadU16(chunkCountColumn->data() + i * 2u);
			if (MakeAssetId64(SAssetId { Guids[i], SubIds[i] }).Value != Ids[i])
			{
				return malformed(
					ECookedSection::Records,
					FString::Format("record {} has a GUID and SubId that do not make its id {}", i, Hex64(Ids[i])));
			}
			const SCookedType* const assetTypeEntry = GetTypeEntry(AssetType[i]);
			const SCookedType* const typeEntry = GetTypeEntry(Type[i]);
			const SCookedType* const rowTypeEntry = GetTypeEntry(RowType[i]);
			if (assetTypeEntry == nullptr || assetTypeEntry->Kind != ECookedTypeKind::AssetType
				|| (Type[i] != NoTypeIndex && (typeEntry == nullptr || typeEntry->Kind != ECookedTypeKind::Reflected))
				|| (RowType[i] != NoTypeIndex
					&& (rowTypeEntry == nullptr || rowTypeEntry->Kind != ECookedTypeKind::Reflected)))
			{
				return malformed(
					ECookedSection::Records,
					FString::Format(
						"record {} names a TYPES entry that is missing or of the wrong kind", Hex64(Ids[i])));
			}
			if (DebugName[i] != NoString && !ReadPoolString(NamesPool, DebugName[i]))
			{
				return malformed(
					ECookedSection::Records,
					FString::Format("the debug name of record {} is not in NAMES", Hex64(Ids[i])));
			}
		}
	}

	// CHUNKS: ascending by (asset, index); each record's run contiguous, indices 0.. in order, and no chunk outside one.
	{
		const std::span<const uint8> bytes = section(ECookedSection::Chunks);
		if (count(ECookedSection::Chunks) != chunkCount
			|| static_cast<uint64>(chunkCount) * ChunkEntryBytes != bytes.size())
		{
			return malformed(ECookedSection::Chunks, "its size does not fit its count");
		}
		Chunks.resize(chunkCount);
		for (uint32 i = 0u; i < chunkCount; ++i)
		{
			const uint8* entry = bytes.data() + static_cast<size_t>(i) * ChunkEntryBytes;
			SCookedChunk& chunk = Chunks[i];
			chunk.Id.AssetIdLow = LoadU32(entry);
			chunk.Id.AssetIdHigh = LoadU32(entry + 4);
			chunk.Id.Index = LoadU16(entry + 8);
			chunk.Id.Kind = static_cast<EIoChunkKind>(entry[10]);
			chunk.Codec = static_cast<EChunkCodec>(entry[11]);
			chunk.StoredSize = LoadU32(entry + 12);
			chunk.Offset = LoadU64(entry + 16);
			chunk.RawSize = LoadU32(entry + 24);
			chunk.RawHash = LoadHash(entry + 32);
			if (entry[11] > static_cast<uint8>(EChunkCodec::Zstd) || entry[10] > static_cast<uint8>(EIoChunkKind::Raw)
				|| (chunk.Codec == EChunkCodec::None && chunk.StoredSize != chunk.RawSize))
			{
				return malformed(
					ECookedSection::Chunks,
					FString::Format(
						"chunk {} has an unknown kind or codec, or stored bytes that are not its raw ones", i));
			}
		}
		uint32 covered = 0u;
		for (uint32 r = 0u; r < recordCount; ++r)
		{
			if (ChunkCount[r] == 0u)
			{
				if (FirstChunk[r] != NoChunk)
				{
					return malformed(
						ECookedSection::Records,
						FString::Format("record {} has no chunk but a first chunk", Hex64(Ids[r])));
				}
				continue;
			}
			if (FirstChunk[r] != covered || static_cast<uint64>(FirstChunk[r]) + ChunkCount[r] > chunkCount)
			{
				return malformed(
					ECookedSection::Chunks,
					FString::Format("the chunks of record {} are not where the records say", Hex64(Ids[r])));
			}
			for (uint32 c = 0u; c < ChunkCount[r]; ++c)
			{
				const SCookedChunk& chunk = Chunks[FirstChunk[r] + c];
				if (chunk.Id.GetAssetId().Value != Ids[r] || chunk.Id.Index != c)
				{
					return malformed(
						ECookedSection::Chunks,
						FString::Format("chunk {} of record {} names another asset or index", c, Hex64(Ids[r])));
				}
			}
			covered += ChunkCount[r];
		}
		if (covered != chunkCount)
		{
			return malformed(
				ECookedSection::Chunks, FString::Format("{} chunks belong to no record", chunkCount - covered));
		}
	}

	// REMOVES and CLOSURE: written empty.
	for (const ECookedSection empty : { ECookedSection::Removes, ECookedSection::Closure })
	{
		if (count(empty) != 0u)
		{
			return malformed(empty, FString::Format("it holds {} entries; this executable reads none", count(empty)));
		}
	}

	// HARDDEPS.
	{
		const uint32 edges = count(ECookedSection::HardDeps);
		CColumnReader reader(section(ECookedSection::HardDeps));
		const auto offsets = reader.Next(static_cast<uint64>(recordCount) + 1u, 4u);
		const auto targets = reader.Next(edges, 8u);
		const auto flags = reader.Next(edges, 1u);
		if (!offsets || !targets || !flags || !reader.IsAtEnd())
		{
			return malformed(ECookedSection::HardDeps, "its size does not fit its count");
		}
		DepOffsets.resize(static_cast<size_t>(recordCount) + 1u);
		for (uint32 i = 0u; i <= recordCount; ++i)
		{
			DepOffsets[i] = LoadU32(offsets->data() + i * 4u);
			if ((i == 0u && DepOffsets[i] != 0u) || (i > 0u && DepOffsets[i] < DepOffsets[i - 1u])
				|| DepOffsets[i] > edges)
			{
				return malformed(ECookedSection::HardDeps, "its offsets do not ascend within its edges");
			}
		}
		if (DepOffsets[recordCount] != edges)
		{
			return malformed(ECookedSection::HardDeps, "its offsets do not end at its edge count");
		}
		DepTargets.resize(edges);
		DepFlags.resize(edges);
		for (uint32 i = 0u; i < edges; ++i)
		{
			DepTargets[i] = LoadU64(targets->data() + i * 8u);
			DepFlags[i] = (*flags)[i];
			if (DepTargets[i] == 0u)
			{
				return malformed(ECookedSection::HardDeps, "an edge has no target");
			}
		}
	}

	// ALIASES.
	{
		const uint32 aliases = count(ECookedSection::Aliases);
		CColumnReader reader(section(ECookedSection::Aliases));
		const auto keys = reader.Next(aliases, 8u);
		const auto values = reader.Next(aliases, 8u);
		if (!keys || !values || !reader.IsAtEnd())
		{
			return malformed(ECookedSection::Aliases, "its size does not fit its count");
		}
		AliasKeys.resize(aliases);
		AliasValues.resize(aliases);
		for (uint32 i = 0u; i < aliases; ++i)
		{
			AliasKeys[i] = LoadU64(keys->data() + i * 8u);
			AliasValues[i] = LoadU64(values->data() + i * 8u);
			if (AliasKeys[i] == 0u || AliasValues[i] == 0u || (i > 0u && AliasKeys[i] <= AliasKeys[i - 1u]))
			{
				return malformed(ECookedSection::Aliases, "its aliases are not strictly ascending and nonzero");
			}
		}
	}

	// PATHS.
	{
		const uint32 paths = count(ECookedSection::Paths);
		CColumnReader reader(section(ECookedSection::Paths));
		const auto entries = reader.Next(paths, PathEntryBytes);
		if (!entries || !reader.IsAtEnd())
		{
			return malformed(ECookedSection::Paths, "its size does not fit its count");
		}
		Paths.resize(paths);
		for (uint32 i = 0u; i < paths; ++i)
		{
			Paths[i] = {
				LoadU64(entries->data() + i * PathEntryBytes), LoadU64(entries->data() + i * PathEntryBytes + 8u)
			};
			if (i > 0u && Paths[i] <= Paths[i - 1u])
			{
				return malformed(ECookedSection::Paths, "its entries are not strictly ascending");
			}
		}
	}

	// PRIMARY.
	{
		const uint32 primary = count(ECookedSection::Primary);
		CColumnReader reader(section(ECookedSection::Primary));
		const auto entries = reader.Next(primary, PrimaryEntryBytes);
		if (!entries || !reader.IsAtEnd())
		{
			return malformed(ECookedSection::Primary, "its size does not fit its count");
		}
		Primary.resize(primary);
		for (uint32 i = 0u; i < primary; ++i)
		{
			const uint8* entry = entries->data() + i * PrimaryEntryBytes;
			SPrimary& out = Primary[i];
			out.AliasHash = LoadU64(entry);
			out.NameHash = LoadU64(entry + 8);
			out.Id = LoadU64(entry + 16);
			out.Alias = LoadU32(entry + 24);
			out.Name = LoadU32(entry + 28);
			if (!ReadPoolString(StringsPool, out.Alias) || !ReadPoolString(StringsPool, out.Name)
				|| (i > 0u
					&& std::tie(out.AliasHash, out.NameHash, out.Id)
						<= std::tie(Primary[i - 1u].AliasHash, Primary[i - 1u].NameHash, Primary[i - 1u].Id)))
			{
				return malformed(
					ECookedSection::Primary, "its entries are not ascending, or name strings that are not in STRINGS");
			}
		}
	}

	FString error = ParseTables(ECookedSection::TypeTables, TypeTables, TypeTableTypes, TypeColumns);
	if (error.IsEmpty())
	{
		error = ParseTables(ECookedSection::RowTables, RowTables, RowTableTypes, RowColumns);
	}
	if (error.IsEmpty())
	{
		error = CheckTables();
	}
	return error.IsEmpty() ? ParseBundles() : error;
}

FString CCookedRegistry::SImpl::ParseTables (
	ECookedSection Section,
	std::vector<SCatalogTable>& OutTables,
	std::vector<uint16>& OutTypes,
	std::vector<SCatalogColumn>& OutColumns)
{
	const SSectionInfo& info = Sections[static_cast<uint32>(Section)];
	const std::span<const uint8> bytes =
		std::span<const uint8>(Bytes).subspan(static_cast<size_t>(info.Offset), static_cast<size_t>(info.Size));
	const bool bRowTables = Section == ECookedSection::RowTables;
	const auto malformed = [Section] (uint32 Table, FStringView Why)
	{
		return FString::Format("has a malformed {} section: {} of table {}", GetSectionName(Section), Why, Table);
	};
	const uint32 entryBytes = bRowTables ? RowTableEntryBytes : TypeTableEntryBytes;
	const uint64 columnsBegin = static_cast<uint64>(info.Count) * entryBytes;
	if (columnsBegin > bytes.size())
	{
		return FString::Format("has a malformed {} section: its count does not fit", GetSectionName(Section));
	}
	// The columns lie together, in the tables' order; they are counted first, as the tables point at them.
	uint64 columnCount = 0u;
	OutTables.resize(info.Count);
	OutTypes.resize(info.Count);
	for (uint32 t = 0u; t < info.Count; ++t)
	{
		const uint8* const entry = bytes.data() + static_cast<size_t>(t) * entryBytes + (bRowTables ? 8u : 0u);
		if (LoadU64(entry + 16) != columnsBegin + columnCount * TableColumnBytes)
		{
			return malformed(t, "the place of the columns");
		}
		columnCount += LoadU32(entry + 8);
	}
	if (columnCount > (bytes.size() - columnsBegin) / TableColumnBytes)
	{
		return FString::Format("has a malformed {} section: its columns do not fit", GetSectionName(Section));
	}
	OutColumns.resize(static_cast<size_t>(columnCount));

	CArrayReader arrays(bytes, columnsBegin + columnCount * TableColumnBytes);
	const uint8* column = bytes.data() + static_cast<size_t>(columnsBegin);
	SCatalogColumn* out = OutColumns.data();
	for (uint32 t = 0u; t < info.Count; ++t)
	{
		const uint8* entry = bytes.data() + static_cast<size_t>(t) * entryBytes;
		SCatalogTable& table = OutTables[t];
		if (bRowTables)
		{
			table.Owner = SAssetId64 { LoadU64(entry) };
			entry += 8u;
		}
		const uint32 type = LoadU32(entry);
		const uint64 rows = LoadU32(entry + 4);
		const uint64 words = (rows + 63u) / 64u;
		const uint32 columns = LoadU32(entry + 8);
		OutTypes[t] = type < NoTypeIndex ? static_cast<uint16>(type) : NoTypeIndex;
		const SCookedType* const typeEntry = GetTypeEntry(OutTypes[t]);
		if (type > NoTypeIndex
			|| (typeEntry == nullptr
				? !bRowTables || type != NoTypeIndex
				: typeEntry->Kind != ECookedTypeKind::Reflected))
		{
			return malformed(t, "the type");
		}
		// By type name (TYPES is by name), or by the table's id: each once.
		if (t > 0u && (bRowTables ? table.Owner <= OutTables[t - 1u].Owner : OutTypes[t] <= OutTypes[t - 1u]))
		{
			return malformed(t, "the order");
		}
		table.bRowColumns = bRowTables && columns != 0u;
		if (!arrays.Next(LoadU64(entry + 24), rows, table.Ids) || !IsAscending(table.Ids))
		{
			return malformed(t, "the ids");
		}
		if (bRowTables)
		{
			if (!arrays.Next(LoadU64(entry + 32), LoadU32(entry + 12), table.KeyIds)
				|| std::adjacent_find(
					table.KeyIds.begin(), table.KeyIds.end(),
					[] (const SCatalogKeyId& A, const SCatalogKeyId& B) { return A.KeyHash >= B.KeyHash; })
					!= table.KeyIds.end()
				|| !std::all_of(
					table.KeyIds.begin(), table.KeyIds.end(),
					[&table] (const SCatalogKeyId& Key) { return FindCatalogRow(table, Key.RowId).has_value(); }))
			{
				return malformed(t, "the key ids");
			}
		}
		else if (LoadU32(entry + 12) != 0u || !arrays.Next(LoadU64(entry + 32), words, table.SubAssets)
			|| HasStrayBits(table.SubAssets, rows))
		{
			return malformed(t, "the sub-asset bits");
		}
		table.Columns = std::span<const SCatalogColumn>(out, columns);
		for (uint32 c = 0u; c < columns; ++c, ++out, column += TableColumnBytes)
		{
			const std::optional<FStringView> name = ReadPoolString(StringsPool, LoadU32(column));
			const uint8 flags = column[5];
			const uint32 poolCount = LoadU32(column + 40);
			if (!name || name->IsEmpty() || column[4] == 0u || column[4] > static_cast<uint8>(ETagType::RowRef)
				|| (flags & ~ColumnFlagMultiValue) != 0u)
			{
				return malformed(t, "a column's name or kind");
			}
			out->Name = *name;
			out->Type = static_cast<ETagType>(column[4]);
			out->bMultiValue = flags != 0u;
			if (!arrays.Next(LoadU64(column + 8), rows, out->Cells)
				|| !arrays.Next(LoadU64(column + 16), words, out->Present) || HasStrayBits(out->Present, rows))
			{
				return malformed(t, FString::Format("the values of {}", *name));
			}
			if (out->bMultiValue)
			{
				if (!arrays.Next(LoadU64(column + 24), rows + 1u, out->Ranges) || out->Ranges.front() != 0u
					|| out->Ranges.back() != poolCount || !std::is_sorted(out->Ranges.begin(), out->Ranges.end())
					|| !arrays.Next(LoadU64(column + 32), poolCount, out->Pool))
				{
					return malformed(t, FString::Format("the values of {}", *name));
				}
			}
			else if (LoadU64(column + 24) != 0u || LoadU64(column + 32) != 0u || poolCount != 0u)
			{
				return malformed(t, FString::Format("the values of {}", *name));
			}
			if (out->Type == ETagType::Name || out->Type == ETagType::String)
			{
				// Both texts of a value, as it was written and folded. An absent value's cell is 0, which no text need be at.
				const auto isText = [this] (uint64 Cell)
				{
					return IsPoolString(StringsPool, static_cast<uint32>(Cell))
						&& IsPoolString(StringsPool, static_cast<uint32>(Cell >> 32u));
				};
				bool bTexts = std::all_of(out->Pool.begin(), out->Pool.end(), isText);
				for (uint64 r = 0u; bTexts && r < rows; ++r)
				{
					const bool bPresent = (out->Present[r / 64u] >> (r % 64u) & 1u) != 0u;
					bTexts = bPresent ? isText(out->Cells[r]) : out->Cells[r] == 0u;
				}
				if (!bTexts)
				{
					return malformed(t, FString::Format("a text of {}", *name));
				}
			}
		}
	}
	return {};
}

FString CCookedRegistry::SImpl::CheckTables () const
{
	// A file written without a view has neither section, and answers no query.
	if (TypeTables.empty() && RowTables.empty())
	{
		return {};
	}
	std::vector<uint32> tableOf(Types.size(), NoString);
	for (uint32 t = 0u; t < TypeTables.size(); ++t)
	{
		tableOf[TypeTableTypes[t]] = t;
	}
	// The records and every table's rows ascend by id, so one walk over the records meets each row once.
	std::vector<uint32> met(TypeTables.size(), 0u);
	uint32 tables = 0u;
	for (uint32 r = 0u; r < Ids.size(); ++r)
	{
		if (Type[r] != NoTypeIndex)
		{
			const uint32 t = tableOf[Type[r]];
			const uint32 row = t != NoString ? met[t]++ : 0u;
			if (t == NoString || row >= TypeTables[t].Ids.size() || TypeTables[t].Ids[row] != Ids[r]
				|| (TypeTables[t].SubAssets[row / 64u] >> (row % 64u) & 1u) != (SubIds[r] != 0u ? 1u : 0u))
			{
				return FString::Format("has a TYPETABLES section without the record {}", Hex64(Ids[r]));
			}
		}
		if (IsTable(r))
		{
			if (tables >= RowTables.size() || RowTables[tables].Owner.Value != Ids[r]
				|| RowTableTypes[tables] != RowType[r])
			{
				return FString::Format("has a ROWTABLES section without the table {}", Hex64(Ids[r]));
			}
			++tables;
		}
	}
	for (uint32 t = 0u; t < TypeTables.size(); ++t)
	{
		if (met[t] != TypeTables[t].Ids.size())
		{
			return FString::Format(
				"has a TYPETABLES section with {} assets of {}, and {} records", TypeTables[t].Ids.size(),
				Types[TypeTableTypes[t]].Name, met[t]);
		}
	}
	return tables == RowTables.size() ? FString() : FString("has a ROWTABLES section with a table that no record is");
}

FString CCookedRegistry::SImpl::ParseBundles ()
{
	const SSectionInfo& info = Sections[static_cast<uint32>(ECookedSection::Bundles)];
	const std::span<const uint8> bytes =
		std::span<const uint8>(Bytes).subspan(static_cast<size_t>(info.Offset), static_cast<size_t>(info.Size));
	const uint64 entryBytes = static_cast<uint64>(info.Count) * BundleEntryBytes;
	CArrayReader arrays(bytes, 0u);
	if (!arrays.Next(0u, info.Count, Bundles) || (bytes.size() - entryBytes) % sizeof(uint64) != 0u
		|| !arrays.Next(entryBytes, (bytes.size() - entryBytes) / sizeof(uint64), BundleMembers))
	{
		return "has a malformed BUNDLES section: its count does not fit";
	}
	uint64 members = 0u;
	uint32 record = 0u;
	for (uint32 i = 0u; i < Bundles.size(); ++i)
	{
		const SBundleEntry& bundle = Bundles[i];
		while (record < Ids.size() && Ids[record] < bundle.Id)
		{
			++record;
		}
		const std::optional<FStringView> name = ReadPoolString(StringsPool, bundle.Name);
		if (record == Ids.size() || Ids[record] != bundle.Id || !name || name->IsEmpty() || bundle.First != members
			|| bundle.Count > BundleMembers.size() - members
			|| (i > 0u
				&& std::tie(bundle.Id, bundle.NameHash) <= std::tie(Bundles[i - 1u].Id, Bundles[i - 1u].NameHash)))
		{
			return FString::Format(
				"has a malformed BUNDLES section: entry {} is of no record, has no name or no members' place, or is not in order",
				i);
		}
		const std::span<const uint64> ids = BundleMembers.subspan(bundle.First, bundle.Count);
		if (!IsAscending(ids) || (!ids.empty() && ids.front() == 0u))
		{
			return FString::Format("has a malformed BUNDLES section: the members of entry {} do not ascend", i);
		}
		members += bundle.Count;
	}
	return members == BundleMembers.size()
		? FString()
		: FString("has a malformed BUNDLES section: a member belongs to no bundle");
}

FString CCookedRegistry::SImpl::RemapTypes ()
{
	const CAssetTypeRegistry& assetTypes = CAssetTypeRegistry::Get();
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	std::vector<bool> named(Types.size(), false);   // by a record
	for (const std::vector<uint16>* const column : { &Type, &RowType })
	{
		for (const uint16 type : *column)
		{
			if (type != NoTypeIndex)
			{
				named[type] = true;
			}
		}
	}
	for (SCookedType& type : Types)
	{
		if (type.Kind == ECookedTypeKind::AssetType)
		{
			std::optional<EAssetTypeIndex> found = assetTypes.FindExact(type.Name);
			for (uint32 i = 0u; !found && i < type.FormerNames.size(); ++i)
			{
				found = assetTypes.FindExact(type.FormerNames[i]);
			}
			if (!found)
			{
				return FString::Format("names the asset type {}, which this executable does not have", type.Name);
			}
			const SAssetTypeEntry& entry = assetTypes.Get(*found);
			if (entry.TypeVersion != type.TypeVersion)
			{
				return FString::Format(
					"was cooked with {} TypeVersion {}; this executable has TypeVersion {}", type.Name,
					type.TypeVersion, entry.TypeVersion);
			}
			type.AssetType = *found;
			continue;
		}
		reflect::STypeLookup lookup = types.Find(type.Name);
		for (uint32 i = 0u;
			(lookup.Type == reflect::InvalidTypeId || !types.IsBound(lookup.Type)) && i < type.FormerNames.size(); ++i)
		{
			lookup = types.Find(type.FormerNames[i]);
		}
		const reflect::STypeInfo* const info = lookup.Type != reflect::InvalidTypeId ? types.Get(lookup.Type) : nullptr;
		if (info == nullptr || !info->bBound || info->bRefused)
		{
			// A type with cooked keys is in the file without an asset too. One of a dev tool's, which the cooking process had
			// and a shipped executable has not, is then no asset's trouble, and BindTables drops its table.
			if (!named[static_cast<size_t>(&type - Types.data())])
			{
				continue;
			}
			return FString::Format("names the reflected type {}, which this executable does not register", type.Name);
		}
		const auto mismatch = [&type] (FStringView What)
		{
			return FString::Format("was cooked with a different {} layout ({} differs)", type.Name, What);
		};
		if (info->Version != type.TypeVersion)
		{
			return FString::Format(
				"was cooked with {} version {}; this executable has version {}", type.Name, type.TypeVersion,
				info->Version);
		}
		if (info->Schema.SchemaHashCook != type.SchemaHash)
		{
			return mismatch("SchemaHash");
		}
		if (info->Schema.DefaultsHash != type.DefaultsHash)
		{
			return mismatch("DefaultsHash");
		}
		if ((type.Flags & TypeFlagLayoutChecked) != 0u && info->Schema.LayoutHash != type.LayoutHash)
		{
			return mismatch("LayoutHash");
		}
		type.Type = lookup.Type;
	}
	return {};
}

FString CCookedRegistry::SImpl::BindTables ()
{
	// The tables of types that this executable does not have (RemapTypes), which have no rows.
	size_t kept = 0u;
	for (size_t t = 0u; t < TypeTables.size(); ++t)
	{
		if (Types[TypeTableTypes[t]].Type != reflect::InvalidTypeId)
		{
			TypeTables[kept] = TypeTables[t];
			TypeTableTypes[kept++] = TypeTableTypes[t];
		}
	}
	TypeTables.resize(kept);
	TypeTableTypes.resize(kept);
	for (const bool bRowTables : { false, true })
	{
		std::vector<SCatalogTable>& tables = bRowTables ? RowTables : TypeTables;
		const std::vector<uint16>& types = bRowTables ? RowTableTypes : TypeTableTypes;
		for (uint32 t = 0u; t < tables.size(); ++t)
		{
			if (types[t] == NoTypeIndex)
			{
				continue;
			}
			tables[t].Type = Types[types[t]].Type;
			if (FString error = CheckTableKeys(tables[t], bRowTables); !error.IsEmpty())
			{
				return error;
			}
		}
	}
	// A cook has a table of each type with keys to cook, assets or none: without it a query of the type would not compile here,
	// where dev finds nothing. A file written without a view has no table at all, and answers no query.
	if (!TypeTables.empty() || !RowTables.empty())
	{
		std::vector<bool> withTable(reflect::CTypeRegistry::Get().GetCount(), false);
		for (const SCatalogTable& table : TypeTables)
		{
			withTable[static_cast<size_t>(table.Type)] = true;
		}
		for (size_t t = 0u; t < withTable.size(); ++t)
		{
			const reflect::TypeId type = static_cast<reflect::TypeId>(t);
			if (!withTable[t] && CooksKeys(type))
			{
				SCatalogTable missing;
				missing.Type = type;
				return CheckTableKeys(missing, false);
			}
		}
	}
	// A view's type tables are by type name, and a type that was renamed since is by its old one in the file.
	std::vector<uint32> order(TypeTables.size());
	std::iota(order.begin(), order.end(), 0u);
	const auto byName = [this] (uint32 A, uint32 B)
	{
		return GetTypeName(TypeTables[A].Type) < GetTypeName(TypeTables[B].Type);
	};
	if (!std::is_sorted(order.begin(), order.end(), byName))
	{
		std::sort(order.begin(), order.end(), byName);
		std::vector<SCatalogTable> tables;
		std::vector<uint16> types;
		for (const uint32 t : order)
		{
			tables.push_back(TypeTables[t]);
			types.push_back(TypeTableTypes[t]);
		}
		TypeTables = std::move(tables);
		TypeTableTypes = std::move(types);
	}
	return {};
}


CCookedRegistry::CCookedRegistry ()
	: Impl(std::make_unique<SImpl>())
{}

CCookedRegistry::~CCookedRegistry () = default;

bool CCookedRegistry::Mount (const std::filesystem::path& ContentDir, ETarget Target, SDiagnostic* OutError)
{
	const std::filesystem::path file = ContentDir / CookedRegistryFileName.ToPath();
	FString readError;
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(file, &readError);
	if (!bytes)
	{
		Impl->Reset();
		if (OutError != nullptr)
		{
			*OutError = SDiagnostic {
				ESeverity::Error, Load005, FString::FromPath(file), {}, 0u, 0u, {},
				FString::Format("the cooked registry cannot be read: {}", readError)
			};
		}
		return false;
	}
	SCookedMountOptions options;
	options.Target = Target;
	return MountBytes(std::move(*bytes), options, FString::FromPath(file), OutError);
}

bool CCookedRegistry::MountBytes (
	std::vector<uint8> Bytes,
	const SCookedMountOptions& Options,
	FStringView Subject,
	SDiagnostic* OutError)
{
	// Kept over MountMemory's Reset, which would free it.
	static_assert(__STDCPP_DEFAULT_NEW_ALIGNMENT__ >= SectionAlignment);
	const bool bMounted = MountMemory(Bytes, Options, Subject, OutError);
	if (bMounted)
	{
		Impl->Owned = std::move(Bytes);
	}
	return bMounted;
}

bool CCookedRegistry::MountMemory (
	std::span<const uint8> Bytes,
	const SCookedMountOptions& Options,
	FStringView Subject,
	SDiagnostic* OutError)
{
	Impl->Reset();
	Impl->Bytes = Bytes;
	// The sections begin at multiples of 16 in the file, and GetView hands out their arrays as they lie here.
	frt_assert(reinterpret_cast<uintptr_t>(Bytes.data()) % SectionAlignment == 0u);
	const FString error = Impl->Parse(Options);
	if (!error.IsEmpty())
	{
		Impl->Reset();
		if (OutError != nullptr)
		{
			*OutError = SDiagnostic {
				ESeverity::Error, Load005, FString(Subject), {}, 0u, 0u, {},
				FString::Format("the cooked registry {}", error)
			};
		}
		return false;
	}
	Impl->bMounted = true;
	return true;
}

bool CCookedRegistry::IsMounted () const noexcept
{
	return Impl->bMounted;
}

SAssetId64 CCookedRegistry::ResolveAlias (SAssetId64 Id) const
{
	if (Impl->FindRecord(Id.Value))
	{
		return Id;
	}
	return SAssetId64 { Impl->FindAlias(Id.Value).value_or(0u) };
}

std::optional<SCatalogEntry> CCookedRegistry::Find (SAssetId64 Id) const
{
	const std::optional<uint32> record = Impl->FindRecord(Id.Value);
	if (!record)
	{
		return std::nullopt;
	}
	return Impl->Entries[*record];
}

std::optional<SAssetId> CCookedRegistry::FindAssetId (SAssetId64 Id) const
{
	// The mount checked that every record's Guid and SubId hash to its id.
	const std::optional<uint32> record = Impl->FindRecord(Id.Value);
	return record ? std::optional<SAssetId>(GetAssetId(*record)) : std::nullopt;
}

void CCookedRegistry::ForEachHardDependency (
	SAssetId64 Id,
	TFunctionRef<void(SAssetId64 Target, bool bRow)> Visit) const
{
	const std::optional<uint32> record = Impl->FindRecord(Id.Value);
	if (!record)
	{
		return;
	}
	for (uint32 i = Impl->DepOffsets[*record], end = Impl->DepOffsets[*record + 1u]; i < end; ++i)
	{
		Visit(SAssetId64 { Impl->DepTargets[i] }, (Impl->DepFlags[i] & HardDepFlagRow) != 0u);
	}
}

std::optional<SAssetId64> CCookedRegistry::ResolvePath (FStringView MountPath) const
{
	const std::optional<uint64> whole = Impl->FindPath(MountPath);
	const std::optional<SAssetId64> entry = whole ? std::optional<SAssetId64>(SAssetId64 { *whole }) : std::nullopt;
	if (entry && !MountPath.Contains(':'))
	{
		return entry;   // a file's: no file's name holds a ':', and every imported sub-asset's label does
	}
	// A sub-entry path, split as dev's FindByPath splits it: before each '#' from the last to the first (one at offset 0
	// names no file), the first file part PATHS holds deciding. Another sub-asset's path is no file part: a label may hold a
	// '#' ("file#material:Oak#2"). The label is a row key of that table (ResolveRow), or, holding a ':', an imported
	// sub-asset's (a texture's `variant:<Space>`, a model's `mesh:#flat` and `material:` ones), and that one is found in dev's
	// order (CRegistryView::FindInRecord): by the id the label gives, which every label as it is written answers, and the one a
	// renamed sub-asset had before; then by the text's own entry, for another spelling and for the renamed one's label now.
	// One the cook has no record of (a glTF's image: or glTF-native mesh: entry, which nothing builds, or a variant or mesh its
	// target excludes) resolves to nothing. A file whose own asset does not ship has no entry: there the text's own answers alone.
	for (uint32 split = MountPath.Len(); split > 1u; --split)
	{
		if (MountPath[split - 1u] != '#')
		{
			continue;
		}
		const std::optional<uint64> file = Impl->FindPath(MountPath.Left(split - 1u));
		const std::optional<uint32> record = file ? Impl->FindRecord(*file) : std::nullopt;
		if (!record || Impl->SubIds[*record] != 0u)
		{
			continue;
		}
		const FStringView label = MountPath.RightChop(split);
		if (!label.Contains(':'))
		{
			return ResolveRow(SAssetId64 { *file }, label);
		}
		const SAssetId64 named = MakeAssetId64(SAssetId { Impl->Guids[*record], MakeSubId(label) });
		return Impl->FindRecord(named.Value) ? std::optional<SAssetId64>(named) : entry;
	}
	return entry;
}

std::optional<SAssetId64> CCookedRegistry::ResolvePrimary (FStringView Alias, FStringView Name) const
{
	const uint64 aliasHash = HashCookedText(Alias);
	const uint64 nameHash = HashCookedText(Name);
	const auto it = std::lower_bound(
		Impl->Primary.begin(), Impl->Primary.end(), std::pair<uint64, uint64>(aliasHash, nameHash),
		[] (const SImpl::SPrimary& Entry, const std::pair<uint64, uint64>& Key)
	{
		return std::tie(Entry.AliasHash, Entry.NameHash) < std::tie(Key.first, Key.second);
	});
	if (it == Impl->Primary.end() || it->AliasHash != aliasHash || it->NameHash != nameHash)
	{
		return std::nullopt;
	}
	return SAssetId64 { it->Id };
}

std::optional<SAssetId64> CCookedRegistry::ResolveRow (SAssetId64 Table, FStringView RowKey) const
{
	const SAssetId64 id = ResolveAlias(Table);
	const SCatalogTable* const table = id.IsValid() ? FindCatalogRowTable(Impl->View, id) : nullptr;
	if (table == nullptr || RowKey.IsEmpty() || RowKey.Contains(':'))
	{
		return std::nullopt;
	}
	const std::optional<uint64> row = FindCatalogRowId(*table, RowKey);
	return row ? std::optional<SAssetId64>(MakeAssetId64(SAssetId { FindAssetId(id)->Guid, *row })) : std::nullopt;
}

bool CCookedRegistry::HasPathLookup () const
{
	return (Impl->Flags & HeaderFlagPathLookup) != 0u;
}

void CCookedRegistry::GetDebugName (SAssetId64 Id, FString& Out) const
{
	const std::optional<uint32> record = Impl->FindRecord(Id.Value);
	const FStringView name = record ? GetDebugNameOf(*record) : FStringView();
	if (!name.IsEmpty())
	{
		Out += name;
		return;
	}
	Out.AppendFormat("{:016x}", Id.Value);
}

bool CCookedRegistry::ForEachBundleMember (
	SAssetId64 Id,
	FStringView Bundle,
	TFunctionRef<void(SAssetId64 Member)> Visit) const
{
	const std::pair<uint64, uint64> key(Id.Value, HashCookedText(Bundle));
	const auto it = std::lower_bound(
		Impl->Bundles.begin(), Impl->Bundles.end(), key,
		[] (const SBundleEntry& Entry, const std::pair<uint64, uint64>& Key)
	{
		return std::tie(Entry.Id, Entry.NameHash) < std::tie(Key.first, Key.second);
	});
	if (it == Impl->Bundles.end() || it->Id != key.first || it->NameHash != key.second)
	{
		return false;
	}
	for (const uint64 member : Impl->BundleMembers.subspan(it->First, it->Count))
	{
		Visit(SAssetId64 { member });
	}
	return true;
}

void CCookedRegistry::ForEachPrimary (
	FStringView Alias,
	TFunctionRef<void(FStringView Name, SAssetId64 Id)> Visit) const
{
	struct SListed
	{
		FString Folded;
		FStringView Name;
		uint64 Id = 0u;
	};
	const uint64 aliasHash = HashCookedText(Alias);
	std::vector<SListed> listed;
	for (auto it = std::lower_bound(
			Impl->Primary.begin(), Impl->Primary.end(), aliasHash,
			[] (const SImpl::SPrimary& Entry, uint64 Hash) { return Entry.AliasHash < Hash; });
		it != Impl->Primary.end() && it->AliasHash == aliasHash; ++it)
	{
		// A former name's entry has the current name's text: only the asset's own entry lists it.
		const FStringView name = Impl->GetString(it->Name);
		if (HashCookedText(name) == it->NameHash)
		{
			listed.push_back(SListed { FString(name).FoldCase(), name, it->Id });
		}
	}
	std::sort(
		listed.begin(), listed.end(),
		[] (const SListed& A, const SListed& B) { return A.Folded != B.Folded ? A.Folded < B.Folded : A.Id < B.Id; });
	for (const SListed& primary : listed)
	{
		Visit(primary.Name, SAssetId64 { primary.Id });
	}
}

bool CCookedRegistry::GetPrimaryId (SAssetId64 Id, SPrimaryAssetId& Out) const
{
	const std::optional<SCatalogEntry> entry = Find(Id);
	const SCatalogTable* const table =
		entry && entry->Type != reflect::InvalidTypeId ? FindCatalogTypeTable(Impl->View, entry->Type) : nullptr;
	const SCatalogColumn* const names =
		table != nullptr ? FindCatalogColumn(*table, GetSystemColumnName(ESystemColumn::PrimaryName)) : nullptr;
	const std::optional<uint32> row = names != nullptr ? FindCatalogRow(*table, Id.Value) : std::nullopt;
	const std::optional<uint32> alias =
		row ? FindPrimaryAlias(GetPrimaryAlias(entry->AssetType, entry->Type)) : std::nullopt;
	if (!alias || (names->Present[*row / 64u] >> (*row % 64u) & 1u) == 0u)
	{
		return false;
	}
	Out.AliasId = *alias;
	Out.Name = FString(GetCatalogText(Impl->View, names->Cells[*row]));
	return true;
}

const SCatalogView* CCookedRegistry::GetView () const
{
	return &Impl->View;
}

FStringView CCookedRegistry::GetTargetName () const noexcept
{
	return Impl->TargetName.View();
}

const hash::SContentHash& CCookedRegistry::GetCookId () const noexcept
{
	return Impl->CookId;
}

bool CCookedRegistry::HasDebugNames () const noexcept
{
	return (Impl->Flags & HeaderFlagDebugNames) != 0u;
}

uint32 CCookedRegistry::GetRecordCount () const noexcept
{
	return static_cast<uint32>(Impl->Ids.size());
}

std::span<const uint64> CCookedRegistry::GetIds () const noexcept
{
	return Impl->Ids;
}

std::optional<uint32> CCookedRegistry::FindRecord (SAssetId64 Id) const noexcept
{
	return Impl->FindRecord(Id.Value);
}

SAssetId CCookedRegistry::GetAssetId (uint32 Record) const noexcept
{
	return Record < Impl->Ids.size() ? SAssetId { Impl->Guids[Record], Impl->SubIds[Record] } : SAssetId {};
}

const SCookedType* CCookedRegistry::GetAssetType (uint32 Record) const noexcept
{
	return Record < Impl->Ids.size() ? Impl->GetTypeEntry(Impl->AssetType[Record]) : nullptr;
}

const SCookedType* CCookedRegistry::GetType (uint32 Record) const noexcept
{
	return Record < Impl->Ids.size() ? Impl->GetTypeEntry(Impl->Type[Record]) : nullptr;
}

const SCookedType* CCookedRegistry::GetRowType (uint32 Record) const noexcept
{
	return Record < Impl->Ids.size() ? Impl->GetTypeEntry(Impl->RowType[Record]) : nullptr;
}

uint16 CCookedRegistry::GetRecordFlags (uint32 Record) const noexcept
{
	return Record < Impl->Ids.size() ? Impl->RecordFlags[Record] : 0u;
}

uint16 CCookedRegistry::GetChunkId (uint32 Record) const noexcept
{
	return Record < Impl->Ids.size() ? Impl->ChunkIds[Record] : 0u;
}

FStringView CCookedRegistry::GetDebugNameOf (uint32 Record) const noexcept
{
	if (Record >= Impl->Ids.size() || Impl->DebugName[Record] == NoString)
	{
		return {};
	}
	return ReadPoolString(Impl->NamesPool, Impl->DebugName[Record]).value_or(FStringView());
}

std::span<const SCookedType> CCookedRegistry::GetTypes () const noexcept
{
	return Impl->Types;
}

std::span<const SCookedChunk> CCookedRegistry::GetChunks () const noexcept
{
	return Impl->Chunks;
}

std::optional<uint32> CCookedRegistry::FindChunk (const SIoChunkId& Id) const noexcept
{
	const uint64 asset = Id.GetAssetId().Value;
	const auto it = std::lower_bound(
		Impl->Chunks.begin(), Impl->Chunks.end(), Id, [] (const SCookedChunk& Chunk, const SIoChunkId& Key)
	{
		const uint64 a = Chunk.Id.GetAssetId().Value;
		const uint64 b = Key.GetAssetId().Value;
		return a != b ? a < b : Chunk.Id.Index < Key.Index;
	});
	if (it == Impl->Chunks.end() || it->Id.GetAssetId().Value != asset || it->Id.Index != Id.Index)
	{
		return std::nullopt;
	}
	return static_cast<uint32>(it - Impl->Chunks.begin());
}

std::pair<uint32, uint32> CCookedRegistry::GetChunkRange (uint32 Record) const noexcept
{
	if (Record >= Impl->Ids.size() || Impl->ChunkCount[Record] == 0u)
	{
		return { 0u, 0u };
	}
	return { Impl->FirstChunk[Record], Impl->ChunkCount[Record] };
}

uint32 CCookedRegistry::GetAliasCount () const noexcept
{
	return static_cast<uint32>(Impl->AliasKeys.size());
}

std::pair<SAssetId64, SAssetId64> CCookedRegistry::GetAlias (uint32 Index) const noexcept
{
	return Index < Impl->AliasKeys.size()
		? std::pair(SAssetId64 { Impl->AliasKeys[Index] }, SAssetId64 { Impl->AliasValues[Index] })
		: std::pair(SAssetId64 {}, SAssetId64 {});
}

uint32 CCookedRegistry::GetPathCount () const noexcept
{
	return static_cast<uint32>(Impl->Paths.size());
}

std::pair<uint64, SAssetId64> CCookedRegistry::GetPath (uint32 Index) const noexcept
{
	return Index < Impl->Paths.size()
		? std::pair(Impl->Paths[Index].first, SAssetId64 { Impl->Paths[Index].second })
		: std::pair(uint64 { 0u }, SAssetId64 {});
}

uint32 CCookedRegistry::GetPrimaryCount () const noexcept
{
	return static_cast<uint32>(Impl->Primary.size());
}

std::tuple<FStringView, FStringView, SAssetId64> CCookedRegistry::GetPrimary (uint32 Index) const noexcept
{
	if (Index >= Impl->Primary.size())
	{
		return {};
	}
	const SImpl::SPrimary& entry = Impl->Primary[Index];
	return { Impl->GetString(entry.Alias), Impl->GetString(entry.Name), SAssetId64 { entry.Id } };
}

uint32 CCookedRegistry::GetHardDependencyCount () const noexcept
{
	return static_cast<uint32>(Impl->DepTargets.size());
}

std::span<const CCookedRegistry::SSectionInfo> CCookedRegistry::GetSections () const noexcept
{
	return Impl->Sections;
}

uint64 CCookedRegistry::GetFileSize () const noexcept
{
	return Impl->Bytes.size();
}

void CCookedRegistry::DumpText (FString& Out) const
{
	if (!Impl->bMounted)
	{
		Out += "cooked registry: not mounted\n";
		return;
	}
	Out.AppendFormat(
		"cooked registry: format {}, target {}, cook id {}, {} bytes, {} records, {} types, {} chunks{}{}\n",
		FormatVersion, Impl->TargetName, Impl->CookId.ToString(), Impl->Bytes.size(), Impl->Ids.size(),
		Impl->Types.size(), Impl->Chunks.size(), HasDebugNames() ? ", debug names" : "",
		HasPathLookup() ? "" : ", no path lookup");
	Out += "sections:\n";
	for (const SSectionInfo& section : Impl->Sections)
	{
		Out.AppendFormat(
			"  {:<10} count {:<6} offset {:<8} size {:<8} xxh3 {:016x}\n", GetSectionName(section.Section),
			section.Count, section.Offset, section.Size, section.Hash);
	}
	Out += "types:\n";
	for (uint32 i = 0u; i < Impl->Types.size(); ++i)
	{
		const SCookedType& type = Impl->Types[i];
		Out.AppendFormat(
			"  [{}] {} {} version {}", i, type.Kind == ECookedTypeKind::AssetType ? "asset-type" : "reflected",
			type.Name, type.TypeVersion);
		if (type.Kind == ECookedTypeKind::Reflected)
		{
			Out.AppendFormat(
				" schema {} defaults {} layout {}{}", type.SchemaHash.ToString(), type.DefaultsHash.ToString(),
				type.LayoutHash.ToString(), (type.Flags & TypeFlagLayoutChecked) != 0u ? " (checked)" : "");
		}
		for (uint32 f = 0u; f < type.FormerNames.size(); ++f)
		{
			Out.AppendFormat("{}{}", f == 0u ? " former " : ", ", type.FormerNames[f]);
		}
		Out += '\n';
	}
	Out += "records:\n";
	for (uint32 r = 0u; r < Impl->Ids.size(); ++r)
	{
		const SCookedType* assetType = GetAssetType(r);
		const SCookedType* type = GetType(r);
		const SCookedType* rowType = GetRowType(r);
		Out.AppendFormat("  [{}] {:016x} {{{}}}", r, Impl->Ids[r], Impl->Guids[r].ToString());
		if (Impl->SubIds[r] != 0u)
		{
			Out.AppendFormat("#{:016x}", Impl->SubIds[r]);
		}
		Out.AppendFormat(
			" {} {}", assetType != nullptr ? assetType->Name : FStringView("?"),
			type != nullptr ? type->Name : FStringView("-"));
		if (rowType != nullptr)
		{
			Out.AppendFormat(" rows {}", rowType->Name);
		}
		Out.AppendFormat(" chunk {} flags {}", Impl->ChunkIds[r], Impl->RecordFlags[r]);
		if (const FStringView name = GetDebugNameOf(r); !name.IsEmpty())
		{
			Out.AppendFormat(" name {}", name);
		}
		Out += '\n';
		const auto [first, count] = GetChunkRange(r);
		for (uint32 c = first; c < first + count; ++c)
		{
			const SCookedChunk& chunk = Impl->Chunks[c];
			Out.AppendFormat(
				"      chunk {} kind {} {} offset {} stored {} raw {} hash {}\n", chunk.Id.Index,
				static_cast<uint32>(chunk.Id.Kind), chunk.Codec == EChunkCodec::Zstd ? "zstd" : "stored", chunk.Offset,
				chunk.StoredSize, chunk.RawSize, chunk.RawHash.ToString());
		}
		for (uint32 d = Impl->DepOffsets[r]; d < Impl->DepOffsets[r + 1u]; ++d)
		{
			Out.AppendFormat(
				"      hard {:016x}{}\n", Impl->DepTargets[d],
				(Impl->DepFlags[d] & HardDepFlagRow) != 0u ? " (row)" : "");
		}
	}
	Out += "aliases:\n";
	for (uint32 i = 0u; i < Impl->AliasKeys.size(); ++i)
	{
		Out.AppendFormat("  {:016x} -> {:016x}\n", Impl->AliasKeys[i], Impl->AliasValues[i]);
	}
	Out += "paths:\n";
	for (const auto& [key, id] : Impl->Paths)
	{
		Out.AppendFormat("  {:016x} -> {:016x}\n", key, id);
	}
	Out += "primary:\n";
	for (const SImpl::SPrimary& entry : Impl->Primary)
	{
		const FStringView name = Impl->GetString(entry.Name);
		Out.AppendFormat("  {}:{} -> {:016x}", Impl->GetString(entry.Alias), name, entry.Id);
		if (HashCookedText(name) != entry.NameHash)
		{
			Out.AppendFormat(" (by a former name, {:016x})", entry.NameHash);
		}
		Out += '\n';
	}
	Out += "bundles:\n";
	for (const SBundleEntry& bundle : Impl->Bundles)
	{
		Out.AppendFormat("  {:016x} {}:", bundle.Id, Impl->GetString(bundle.Name));
		for (const uint64 member : Impl->BundleMembers.subspan(bundle.First, bundle.Count))
		{
			Out.AppendFormat(" {:016x}", member);
		}
		Out += '\n';
	}
	const auto dumpRows = [&] (const SCatalogTable& Table)
	{
		Out += Table.Columns.empty() ? "      ids alone" : "      columns";
		for (const SCatalogColumn& column : Table.Columns)
		{
			Out.AppendFormat(" {}:{}{}", column.Name, GetTagTypeName(column.Type), column.bMultiValue ? "[]" : "");
		}
		Out += '\n';
		for (uint32 row = 0u; row < Table.Ids.size(); ++row)
		{
			Out.AppendFormat("      {:016x}", Table.Ids[row]);
			for (const SCatalogColumn& column : Table.Columns)
			{
				ForEachCatalogValue(Impl->View, column, row, [&] (const STagValue& Value)
				{
					Out.AppendFormat(" {}=", column.Name);
					switch (Value.Type)
					{
						case ETagType::Name:
						case ETagType::String: Out += Value.Text; break;
						case ETagType::Double: Out.AppendFormat("{}", std::bit_cast<double>(Value.Bits)); break;
						case ETagType::Int64:
						case ETagType::Enum: Out.AppendFormat("{}", static_cast<int64>(Value.Bits)); break;
						case ETagType::Bool: Out += Value.Bits != 0u ? "true" : "false"; break;
						default: Out.AppendFormat("{:016x}", Value.Bits); break;
					}
				});
			}
			Out += '\n';
		}
	};
	Out += "type tables:\n";
	for (uint32 t = 0u; t < Impl->TypeTables.size(); ++t)
	{
		Out.AppendFormat(
			"  {}: {} assets\n", Impl->Types[Impl->TypeTableTypes[t]].Name, Impl->TypeTables[t].Ids.size());
		dumpRows(Impl->TypeTables[t]);
	}
	Out += "row tables:\n";
	for (uint32 t = 0u; t < Impl->RowTables.size(); ++t)
	{
		const SCatalogTable& table = Impl->RowTables[t];
		const SCookedType* const type = Impl->GetTypeEntry(Impl->RowTableTypes[t]);
		Out.AppendFormat(
			"  {:016x} {}: {} rows\n", table.Owner.Value, type != nullptr ? type->Name : FStringView("-"),
			table.Ids.size());
		dumpRows(table);
		for (const SCatalogKeyId& key : table.KeyIds)
		{
			Out.AppendFormat("      key {:016x} -> {:016x}\n", key.KeyHash, key.RowId);
		}
	}
}
}
