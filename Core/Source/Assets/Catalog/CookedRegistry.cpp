#include "Assets/Catalog/CookedRegistry.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/CatalogView.h"
#include "Assets/PrimaryAssetId.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
namespace cooked_registry
{
FStringView GetSectionName (ECookedSection Section) noexcept
{
	constexpr FStringLiteral Names[] = { "IDS", "RECORDS", "REMOVES", "HARDDEPS", "CLOSURE", "ALIASES", "PATHS", "PRIMARY", "BUNDLES",
		"TYPES", "TYPETABLES", "ROWTABLES", "NAMES", "STRINGS", "CHUNKS" };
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
	return static_cast<uint32>(Bytes[0]) | (static_cast<uint32>(Bytes[1]) << 8u) | (static_cast<uint32>(Bytes[2]) << 16u)
		| (static_cast<uint32>(Bytes[3]) << 24u);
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

	std::vector<uint8> Bytes;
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

	void Reset ()
	{
		*this = SImpl {};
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
	FString RemapTypes ();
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
		// An older cook's (format 1 has no raw records, M7 decision 11): a package is always remade with its executable.
		return FString::Format("has format version {}, an older cook's; this executable reads version {}: package the game again "
			"(FRT.bat package), which cooks it anew", version, FormatVersion);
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
			return FString::Format("has a {} section outside the file (offset {}, {} bytes, file {} bytes)", name, section.Offset, section.Size,
				Bytes.size());
		}
		if (hash::Xxh3_64(std::span<const uint8>(Bytes).subspan(static_cast<size_t>(section.Offset), static_cast<size_t>(section.Size)))
			!= section.Hash)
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
	const hash::SContentHash cookId = hash::HashContent(std::span<const uint8>(Bytes).subspan(static_cast<size_t>(chunks.Offset),
		static_cast<size_t>(chunks.Size)));
	if (cookId != CookId)
	{
		return FString::Format("has CookId {}, but its CHUNKS section hashes to {}", CookId.ToString(), cookId.ToString());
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
		bRemapped = true;
	}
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
	const auto malformed = [] (ECookedSection Section, FStringView Why) { return FString::Format("has a malformed {} section: {}", GetSectionName(Section), Why); };
	const uint8* header = Bytes.data();
	const uint32 recordCount = LoadU32(header + 72);
	const uint32 typeCount = LoadU32(header + 76);
	const uint32 chunkCount = LoadU32(header + 80);

	NamesPool = section(ECookedSection::Names);
	StringsPool = section(ECookedSection::Strings);

	// IDS.
	if (count(ECookedSection::Ids) != recordCount || count(ECookedSection::Records) != recordCount)
	{
		return malformed(ECookedSection::Ids, FString::Format("counts {} and {} for {} records", count(ECookedSection::Ids),
			count(ECookedSection::Records), recordCount));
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
		const uint64 formerSlots = (bytes.size() - static_cast<uint64>(typeCount) * TypeEntryBytes) / 4u;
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
				return malformed(ECookedSection::Types, FString::Format("the name hash of {} does not match its name", type.Name));
			}
			type.Kind = static_cast<ECookedTypeKind>(entry[12]);
			type.Flags = LoadU16(entry + 14);
			type.TypeVersion = LoadU32(entry + 16);
			const uint32 formerFirst = LoadU32(entry + 20);
			const uint32 formerCount = LoadU32(entry + 24);
			type.SchemaHash = LoadHash(entry + 32);
			type.DefaultsHash = LoadHash(entry + 52);
			type.LayoutHash = LoadHash(entry + 72);
			if (static_cast<uint64>(formerFirst) + formerCount > formerSlots)
			{
				return malformed(ECookedSection::Types, FString::Format("the former names of {} lie outside the section", type.Name));
			}
			for (uint32 f = 0u; f < formerCount; ++f)
			{
				const std::optional<FStringView> formerName = ReadPoolString(StringsPool, LoadU32(former + (static_cast<size_t>(formerFirst) + f) * 4u));
				if (!formerName || formerName->IsEmpty())
				{
					return malformed(ECookedSection::Types, FString::Format("a former name of {} is not in STRINGS", type.Name));
				}
				type.FormerNames.push_back(*formerName);
			}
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
		if (!guid || !subId || !firstChunk || !debugName || !assetType || !type || !rowType || !flags || !chunk || !chunkCountColumn
			|| !reader.IsAtEnd())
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
				return malformed(ECookedSection::Records, FString::Format("record {} has a GUID and SubId that do not make its id {}", i, Hex64(Ids[i])));
			}
			const SCookedType* const assetTypeEntry = GetTypeEntry(AssetType[i]);
			const SCookedType* const typeEntry = GetTypeEntry(Type[i]);
			const SCookedType* const rowTypeEntry = GetTypeEntry(RowType[i]);
			if (assetTypeEntry == nullptr || assetTypeEntry->Kind != ECookedTypeKind::AssetType
				|| (Type[i] != NoTypeIndex && (typeEntry == nullptr || typeEntry->Kind != ECookedTypeKind::Reflected))
				|| (RowType[i] != NoTypeIndex && (rowTypeEntry == nullptr || rowTypeEntry->Kind != ECookedTypeKind::Reflected)))
			{
				return malformed(ECookedSection::Records, FString::Format("record {} names a TYPES entry that is missing or of the wrong kind", Hex64(Ids[i])));
			}
			if (DebugName[i] != NoString && !ReadPoolString(NamesPool, DebugName[i]))
			{
				return malformed(ECookedSection::Records, FString::Format("the debug name of record {} is not in NAMES", Hex64(Ids[i])));
			}
			// A raw record (decision 11): a file the package ships raw, named by its mount path, with nothing to load.
			if ((RecordFlags[i] & RecordFlagRaw) != 0u
				&& (ChunkCount[i] != 0u || FirstChunk[i] != NoChunk || DebugName[i] == NoString || ReadPoolString(NamesPool, DebugName[i])->IsEmpty()))
			{
				return malformed(ECookedSection::Records, FString::Format("raw record {} has a chunk or no mount path in NAMES", Hex64(Ids[i])));
			}
		}
	}

	// CHUNKS: ascending by (asset, index); each record's run contiguous, indices 0.. in order, and no chunk outside one.
	{
		const std::span<const uint8> bytes = section(ECookedSection::Chunks);
		if (count(ECookedSection::Chunks) != chunkCount || static_cast<uint64>(chunkCount) * ChunkEntryBytes != bytes.size())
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
				return malformed(ECookedSection::Chunks, FString::Format("chunk {} has an unknown kind or codec, or stored bytes that are not its raw ones", i));
			}
		}
		uint32 covered = 0u;
		for (uint32 r = 0u; r < recordCount; ++r)
		{
			if (ChunkCount[r] == 0u)
			{
				if (FirstChunk[r] != NoChunk)
				{
					return malformed(ECookedSection::Records, FString::Format("record {} has no chunk but a first chunk", Hex64(Ids[r])));
				}
				continue;
			}
			if (FirstChunk[r] != covered || static_cast<uint64>(FirstChunk[r]) + ChunkCount[r] > chunkCount)
			{
				return malformed(ECookedSection::Chunks, FString::Format("the chunks of record {} are not where the records say", Hex64(Ids[r])));
			}
			for (uint32 c = 0u; c < ChunkCount[r]; ++c)
			{
				const SCookedChunk& chunk = Chunks[FirstChunk[r] + c];
				if (chunk.Id.GetAssetId().Value != Ids[r] || chunk.Id.Index != c)
				{
					return malformed(ECookedSection::Chunks, FString::Format("chunk {} of record {} names another asset or index", c, Hex64(Ids[r])));
				}
			}
			covered += ChunkCount[r];
		}
		if (covered != chunkCount)
		{
			return malformed(ECookedSection::Chunks, FString::Format("{} chunks belong to no record", chunkCount - covered));
		}
	}

	// REMOVES, CLOSURE, BUNDLES, TYPETABLES, ROWTABLES: written empty (M10 and M12 fill them).
	for (const ECookedSection empty : { ECookedSection::Removes, ECookedSection::Closure, ECookedSection::Bundles, ECookedSection::TypeTables,
		ECookedSection::RowTables })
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
			if ((i == 0u && DepOffsets[i] != 0u) || (i > 0u && DepOffsets[i] < DepOffsets[i - 1u]) || DepOffsets[i] > edges)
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
			Paths[i] = { LoadU64(entries->data() + i * PathEntryBytes), LoadU64(entries->data() + i * PathEntryBytes + 8u) };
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
				|| (i > 0u && std::tie(out.AliasHash, out.NameHash, out.Id) <= std::tie(Primary[i - 1u].AliasHash, Primary[i - 1u].NameHash,
					Primary[i - 1u].Id)))
			{
				return malformed(ECookedSection::Primary, "its entries are not ascending, or name strings that are not in STRINGS");
			}
		}
	}
	return {};
}

FString CCookedRegistry::SImpl::RemapTypes ()
{
	const CAssetTypeRegistry& assetTypes = CAssetTypeRegistry::Get();
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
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
				return FString::Format("was cooked with {} TypeVersion {}; this executable has TypeVersion {}", type.Name, type.TypeVersion,
					entry.TypeVersion);
			}
			type.AssetType = *found;
			continue;
		}
		reflect::STypeLookup lookup = types.Find(type.Name);
		for (uint32 i = 0u; (lookup.Type == reflect::InvalidTypeId || !types.IsBound(lookup.Type)) && i < type.FormerNames.size(); ++i)
		{
			lookup = types.Find(type.FormerNames[i]);
		}
		const reflect::STypeInfo* const info = lookup.Type != reflect::InvalidTypeId ? types.Get(lookup.Type) : nullptr;
		if (info == nullptr || !info->bBound || info->bRefused)
		{
			return FString::Format("names the reflected type {}, which this executable does not register", type.Name);
		}
		const auto mismatch = [&type] (FStringView What)
		{
			return FString::Format("was cooked with a different {} layout ({} differs)", type.Name, What);
		};
		if (info->Version != type.TypeVersion)
		{
			return FString::Format("was cooked with {} version {}; this executable has version {}", type.Name, type.TypeVersion, info->Version);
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
			*OutError = SDiagnostic { ESeverity::Error, Load005, FString::FromPath(file), {}, 0u, 0u, {},
				FString::Format("the cooked registry cannot be read: {}", readError) };
		}
		return false;
	}
	SCookedMountOptions options;
	options.Target = Target;
	return MountBytes(std::move(*bytes), options, FString::FromPath(file), OutError);
}

bool CCookedRegistry::MountBytes (std::vector<uint8> Bytes, const SCookedMountOptions& Options, FStringView Subject, SDiagnostic* OutError)
{
	Impl->Reset();
	Impl->Bytes = std::move(Bytes);
	const FString error = Impl->Parse(Options);
	if (!error.IsEmpty())
	{
		Impl->Reset();
		if (OutError != nullptr)
		{
			*OutError = SDiagnostic { ESeverity::Error, Load005, FString(Subject), {}, 0u, 0u, {}, FString::Format("the cooked registry {}", error) };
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

void CCookedRegistry::ForEachHardDependency (SAssetId64 Id, TFunctionRef<void (SAssetId64 Target, bool bRow)> Visit) const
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
	if (const std::optional<uint64> id = Impl->FindPath(MountPath))
	{
		return SAssetId64 { *id };
	}
	// A sub-entry path, split as dev's FindByPath splits it: before each '#' from the last to the first (one at offset 0
	// names no file), the first file part PATHS holds deciding. Its label is a row key of that table (ResolveRow); a label
	// holding ':' names an imported sub-asset, which answers only through its own PATHS entry, above: a cooked sub-asset's
	// "file#label" (from M8, a texture's `variant:<Space>`: M8 decision 29) or a raw record's. One the cook has no record
	// of (a glTF's image: or glTF-native mesh: entry, which nothing builds in M9a, or a variant or mesh its target excludes)
	// resolves to nothing. From M9a a model's `mesh:#flat` and `material:` sub-assets answer through their own entries.
	for (uint32 split = MountPath.Len(); split > 1u; --split)
	{
		if (MountPath[split - 1u] != '#')
		{
			continue;
		}
		const std::optional<uint64> file = Impl->FindPath(MountPath.Left(split - 1u));
		if (!file)
		{
			continue;
		}
		return ResolveRow(SAssetId64 { *file }, MountPath.RightChop(split));
	}
	return std::nullopt;
}

std::optional<SAssetId64> CCookedRegistry::ResolvePrimary (FStringView Alias, FStringView Name) const
{
	const uint64 aliasHash = HashCookedText(Alias);
	const uint64 nameHash = HashCookedText(Name);
	const auto it = std::lower_bound(Impl->Primary.begin(), Impl->Primary.end(), std::pair<uint64, uint64>(aliasHash, nameHash),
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
	const std::optional<uint32> record = Impl->FindRecord(ResolveAlias(Table).Value);
	if (!record || RowKey.IsEmpty() || RowKey.Contains(':') || !Impl->IsTable(*record))
	{
		return std::nullopt;
	}
	const SAssetId row { Impl->Guids[*record], MakeSubId(FString::Format("row:{}", RowKey)) };
	const uint64 id = MakeAssetId64(row).Value;
	return SAssetId64 { Impl->FindAlias(id).value_or(id) };
}

std::optional<FStringView> CCookedRegistry::FindRawMountPath (SAssetId64 Id) const
{
	const std::optional<uint32> record = Impl->FindRecord(Id.Value);
	if (!record || (Impl->RecordFlags[*record] & RecordFlagRaw) == 0u)
	{
		return std::nullopt;
	}
	// The mount checked that a raw record's NAMES entry is there and not empty.
	return ReadPoolString(Impl->NamesPool, Impl->DebugName[*record]);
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

bool CCookedRegistry::ForEachBundleMember (SAssetId64 /*Id*/, FStringView /*Bundle*/, TFunctionRef<void (SAssetId64 Member)> /*Visit*/) const
{
	return false;
}

void CCookedRegistry::ForEachPrimary (FStringView /*Alias*/, TFunctionRef<void (FStringView Name, SAssetId64 Id)> /*Visit*/) const
{}

bool CCookedRegistry::GetPrimaryId (SAssetId64 /*Id*/, SPrimaryAssetId& /*Out*/) const
{
	return false;
}

const SCatalogView* CCookedRegistry::GetView () const
{
	static const SCatalogView empty;
	return &empty;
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
	const auto it = std::lower_bound(Impl->Chunks.begin(), Impl->Chunks.end(), Id, [] (const SCookedChunk& Chunk, const SIoChunkId& Key)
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
	return Index < Impl->AliasKeys.size() ? std::pair(SAssetId64 { Impl->AliasKeys[Index] }, SAssetId64 { Impl->AliasValues[Index] })
		: std::pair(SAssetId64 {}, SAssetId64 {});
}

uint32 CCookedRegistry::GetPathCount () const noexcept
{
	return static_cast<uint32>(Impl->Paths.size());
}

std::pair<uint64, SAssetId64> CCookedRegistry::GetPath (uint32 Index) const noexcept
{
	return Index < Impl->Paths.size() ? std::pair(Impl->Paths[Index].first, SAssetId64 { Impl->Paths[Index].second })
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
	const auto isRaw = [this] (uint32 Record) { return (Impl->RecordFlags[Record] & RecordFlagRaw) != 0u; };
	uint32 rawRecords = 0u;
	for (uint32 r = 0u; r < Impl->Ids.size(); ++r)
	{
		rawRecords += isRaw(r) ? 1u : 0u;
	}
	Out.AppendFormat("cooked registry: format {}, target {}, cook id {}, {} bytes, {} records ({} raw), {} types, {} chunks{}\n", FormatVersion,
		Impl->TargetName, Impl->CookId.ToString(), Impl->Bytes.size(), Impl->Ids.size(), rawRecords, Impl->Types.size(), Impl->Chunks.size(),
		HasDebugNames() ? ", debug names" : "");
	Out += "sections:\n";
	for (const SSectionInfo& section : Impl->Sections)
	{
		Out.AppendFormat("  {:<10} count {:<6} offset {:<8} size {:<8} xxh3 {:016x}\n", GetSectionName(section.Section), section.Count, section.Offset,
			section.Size, section.Hash);
	}
	Out += "types:\n";
	for (uint32 i = 0u; i < Impl->Types.size(); ++i)
	{
		const SCookedType& type = Impl->Types[i];
		Out.AppendFormat("  [{}] {} {} version {}", i, type.Kind == ECookedTypeKind::AssetType ? "asset-type" : "reflected", type.Name, type.TypeVersion);
		if (type.Kind == ECookedTypeKind::Reflected)
		{
			Out.AppendFormat(" schema {} defaults {} layout {}{}", type.SchemaHash.ToString(), type.DefaultsHash.ToString(), type.LayoutHash.ToString(),
				(type.Flags & TypeFlagLayoutChecked) != 0u ? " (checked)" : "");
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
		Out.AppendFormat(" {} {}", assetType != nullptr ? assetType->Name : FStringView("?"), type != nullptr ? type->Name : FStringView("-"));
		if (rowType != nullptr)
		{
			Out.AppendFormat(" rows {}", rowType->Name);
		}
		Out.AppendFormat(" chunk {} flags {}", Impl->ChunkIds[r], Impl->RecordFlags[r]);
		const FStringView name = GetDebugNameOf(r);
		if (isRaw(r))
		{
			Out.AppendFormat(" raw {}", name);   // shipped raw: its mount path, and no chunk
		}
		else if (!name.IsEmpty())
		{
			Out.AppendFormat(" name {}", name);
		}
		Out += '\n';
		const auto [first, count] = GetChunkRange(r);
		for (uint32 c = first; c < first + count; ++c)
		{
			const SCookedChunk& chunk = Impl->Chunks[c];
			Out.AppendFormat("      chunk {} kind {} {} offset {} stored {} raw {} hash {}\n", chunk.Id.Index, static_cast<uint32>(chunk.Id.Kind),
				chunk.Codec == EChunkCodec::Zstd ? "zstd" : "stored", chunk.Offset, chunk.StoredSize, chunk.RawSize, chunk.RawHash.ToString());
		}
		for (uint32 d = Impl->DepOffsets[r]; d < Impl->DepOffsets[r + 1u]; ++d)
		{
			Out.AppendFormat("      hard {:016x}{}\n", Impl->DepTargets[d], (Impl->DepFlags[d] & HardDepFlagRow) != 0u ? " (row)" : "");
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
		Out.AppendFormat("  {}:{} -> {:016x}\n", Impl->GetString(entry.Alias), Impl->GetString(entry.Name), entry.Id);
	}
}
}
