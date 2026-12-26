#include "Assets/Types/CookedContainer.h"

#include <cstring>

#include "Assets/Types/CookedLayout.h"
#include "Reflect/TypeRegistry.h"


// The cooked container of reflected payloads (CookedContainer.h). A builder source (Assets/BuilderVersions.inl): pure
// functions of their arguments.
namespace frt::assets
{
namespace
{
bool Fail (FString* OutError, FString Message)
{
	if (OutError != nullptr)
	{
		*OutError = std::move(Message);
	}
	return false;
}

// Whether [Offset, Offset + Bytes) lies inside Size, without overflow.
constexpr bool IsInside (uint64 Offset, uint64 Bytes, uint64 Size) noexcept
{
	return Offset <= Size && Bytes <= Size - Offset;
}
}


uint64 ReadCookedLe (std::span<const uint8> Data, uint64 Offset, uint32 Bytes) noexcept
{
	uint64 value = 0u;
	for (uint32 i = 0u; i < Bytes; ++i)
	{
		value |= static_cast<uint64>(Data[static_cast<size_t>(Offset) + i]) << (8u * i);
	}
	return value;
}

void AppendCookedLe (std::vector<uint8>& Out, uint64 Value, uint32 Bytes)
{
	for (uint32 i = 0u; i < Bytes; ++i)
	{
		Out.push_back(static_cast<uint8>(Value >> (8u * i)));
	}
}

void PadCooked (std::vector<uint8>& Out, uint32 Alignment)
{
	while (Out.size() % Alignment != 0u)
	{
		Out.push_back(0u);
	}
}

uint64 GetCookedTypeId (FStringView StableName) noexcept
{
	return hash::Xxh3_64(StableName);
}

uint64 GetCookedHashPrefix (const hash::SContentHash& Hash) noexcept
{
	return ReadCookedLe(std::span<const uint8>(Hash.Bytes), 0u, 8u);
}

void WriteCookedDataChunk (
	const SCookedDataHeader& Header,
	std::span<const SCookedImport> Imports,
	std::span<const uint8> Payload,
	std::vector<uint8>& Out)
{
	SCookedContainerDesc desc;
	desc.TypeVersion = Header.TypeVersion;
	desc.TypeId = Header.TypeId;
	desc.SchemaHash = Header.SchemaHash;
	desc.LayoutHash = Header.LayoutHash;
	desc.Imports = Imports;
	desc.Payload = Payload;
	WriteCookedContainer(desc, Out);
}

SCookedImport SCookedDataView::GetImport (uint32 Index) const noexcept
{
	SCookedImport import;
	if (Index >= ImportCount)
	{
		return import;
	}
	const size_t at = static_cast<size_t>(Index) * CookedImportBytes;
	std::memcpy(import.Guid.Bytes, Imports.data() + at, sizeof(import.Guid.Bytes));
	import.SubId = ReadCookedLe(Imports, at + SGuid::Size, 8u);
	return import;
}

bool ReadCookedDataChunk (std::span<const uint8> Chunk, SCookedDataView& Out, FString* OutError)
{
	Out = SCookedDataView {};
	SCookedHeaderFields header;
	FString error;
	if (!ReadCookedHeader(Chunk, header, error))
	{
		return Fail(OutError, std::move(error));
	}
	// Before the tables: another type's Header (a texture's) is refused for its bulk, not for what its bulk pushes aside.
	if (header.BulkCount != 0u)
	{
		return Fail(OutError, FString("a reflected payload has bulk chunks"));
	}
	SCookedContainerView container;
	if (header.PayloadOffset % CookedPayloadAlignment != 0u || !ReadCookedContainer(Chunk, container, error))
	{
		return Fail(
			OutError,
			FString::Format(
				"the import table ({} entries) or the payload ({} bytes at {}) lies outside the {}-byte chunk",
				header.ImportCount, header.PayloadSize, header.PayloadOffset, Chunk.size()));
	}
	Out.Header.TypeVersion = container.TypeVersion;
	Out.Header.TypeId = container.TypeId;
	Out.Header.SchemaHash = container.SchemaHash;
	Out.Header.LayoutHash = container.LayoutHash;
	Out.ImportCount = container.ImportCount;
	Out.Imports = container.Imports;
	Out.PayloadOffset = container.PayloadOffset;
	Out.Payload = container.Payload;
	return true;
}

void ForEachRuntimeIndexField (
	const reflect::CTypeRegistry& Registry,
	reflect::TypeId Type,
	TFunctionRef<bool(const reflect::SFieldInfo& Field, uint32 Number)> Visit)
{
	const reflect::STypeInfo* chain[64u];
	uint32 depth = 0u;
	for (const reflect::STypeInfo* level = Type != reflect::InvalidTypeId ? Registry.Get(Type) : nullptr;
		level != nullptr && depth < 64u;
		level = level->Base != reflect::InvalidTypeId ? Registry.Get(level->Base) : nullptr)
	{
		chain[depth++] = level;
	}
	uint32 number = 0u;
	while (depth > 0u)
	{
		for (const reflect::SFieldInfo& field : chain[--depth]->Fields)
		{
			if (reflect::HasAnyFlags(field.Flags, reflect::EFieldFlags::RuntimeIndex)
				&& !reflect::HasAnyFlags(field.Flags, reflect::EFieldFlags::Transient) && !Visit(field, number++))
			{
				return;
			}
		}
	}
}

uint64 MakeTableIndexKey (ETableIndexKind Kind, uint64 Bits) noexcept
{
	switch (Kind)
	{
		case ETableIndexKind::Signed: return Bits ^ (1ull << 63u);
		case ETableIndexKind::Float: return (Bits >> 63u) != 0u ? ~Bits : Bits | (1ull << 63u);
		default: return Bits;
	}
}

void WriteTablePayloadHeader (const STablePayloadHeader& Header, std::vector<uint8>& Out)
{
	AppendCookedLe(Out, Header.RowTypeHash, 8u);
	AppendCookedLe(Out, Header.SchemaHash, 8u);
	AppendCookedLe(Out, Header.LayoutHash, 8u);
	AppendCookedLe(Out, Header.RowCount, 4u);
	AppendCookedLe(Out, Header.Flags, 4u);
	AppendCookedLe(Out, Header.RowStride, 4u);
	AppendCookedLe(Out, Header.RowAlignment, 4u);
	AppendCookedLe(Out, Header.PinnedCount, 4u);
	AppendCookedLe(Out, Header.IndexCount, 4u);
	AppendCookedLe(Out, Header.IdsOffset, 4u);
	AppendCookedLe(Out, Header.PinnedOffset, 4u);
	AppendCookedLe(Out, Header.RowsOffset, 4u);
	AppendCookedLe(Out, Header.KeysOffset, 4u);
	AppendCookedLe(Out, Header.IndexOffset, 4u);
	AppendCookedLe(Out, 0u, 4u);
	AppendCookedLe(Out, 0u, 8u);
}

bool ReadTablePayloadHeader (std::span<const uint8> Payload, STablePayloadHeader& Out, FString* OutError)
{
	Out = STablePayloadHeader {};
	if (Payload.size() < TablePayloadHeaderBytes)
	{
		return Fail(
			OutError,
			FString::Format(
				"the table payload has {} bytes, fewer than its {}-byte header", Payload.size(),
				TablePayloadHeaderBytes));
	}
	Out.RowTypeHash = ReadCookedLe(Payload, 0u, 8u);
	Out.SchemaHash = ReadCookedLe(Payload, 8u, 8u);
	Out.LayoutHash = ReadCookedLe(Payload, 16u, 8u);
	Out.RowCount = static_cast<uint32>(ReadCookedLe(Payload, 24u, 4u));
	Out.Flags = static_cast<uint32>(ReadCookedLe(Payload, 28u, 4u));
	Out.RowStride = static_cast<uint32>(ReadCookedLe(Payload, 32u, 4u));
	Out.RowAlignment = static_cast<uint32>(ReadCookedLe(Payload, 36u, 4u));
	Out.PinnedCount = static_cast<uint32>(ReadCookedLe(Payload, 40u, 4u));
	Out.IndexCount = static_cast<uint32>(ReadCookedLe(Payload, 44u, 4u));
	Out.IdsOffset = static_cast<uint32>(ReadCookedLe(Payload, 48u, 4u));
	Out.PinnedOffset = static_cast<uint32>(ReadCookedLe(Payload, 52u, 4u));
	Out.RowsOffset = static_cast<uint32>(ReadCookedLe(Payload, 56u, 4u));
	Out.KeysOffset = static_cast<uint32>(ReadCookedLe(Payload, 60u, 4u));
	Out.IndexOffset = static_cast<uint32>(ReadCookedLe(Payload, 64u, 4u));
	if ((Out.Flags & ~TableRowsInPlace) != 0u || ReadCookedLe(Payload, 68u, 4u) != 0u
		|| ReadCookedLe(Payload, 72u, 8u) != 0u)
	{
		return Fail(OutError, FString("the table payload's flags or reserved bytes are not ones this build writes"));
	}
	const uint64 size = Payload.size();
	const uint64 rows = Out.RowCount;
	const auto aligned = [] (uint32 Offset) { return Offset % CookedPayloadAlignment == 0u; };
	if (!aligned(Out.IdsOffset) || !aligned(Out.PinnedOffset) || !aligned(Out.RowsOffset) || !aligned(Out.KeysOffset)
		|| !aligned(Out.IndexOffset))
	{
		return Fail(OutError, FString("a table section is not aligned"));
	}
	if (!IsInside(Out.IdsOffset, rows * TableIdEntryBytes, size)
		|| !IsInside(Out.PinnedOffset, static_cast<uint64>(Out.PinnedCount) * TableIdEntryBytes, size)
		|| Out.PinnedCount > Out.RowCount)
	{
		return Fail(OutError, FString("the table's id or pinned-alias array lies outside its payload"));
	}
	const bool bInPlace = (Out.Flags & TableRowsInPlace) != 0u;
	if (bInPlace)
	{
		if (Out.RowStride == 0u || Out.RowAlignment == 0u || Out.RowAlignment > CookedPayloadAlignment
			|| Out.RowStride % Out.RowAlignment != 0u || !IsInside(Out.RowsOffset, rows * Out.RowStride, size))
		{
			return Fail(OutError, FString("the table's in-place rows lie outside its payload"));
		}
	}
	else
	{
		if (Out.RowStride != 0u || Out.RowAlignment != 0u || Out.LayoutHash != 0u
			|| !IsInside(Out.RowsOffset, (rows + 1u) * 4u, size))
		{
			return Fail(OutError, FString("the table's row offsets lie outside its payload"));
		}
		const uint64 base = Out.RowsOffset + (rows + 1u) * 4u;
		uint64 previous = 0u;
		for (uint64 i = 0u; i <= rows; ++i)
		{
			const uint64 at = ReadCookedLe(Payload, Out.RowsOffset + i * 4u, 4u);
			if (at < previous || !IsInside(base, at, size))
			{
				return Fail(OutError, FString::Format("the table's row {} lies outside its payload", i));
			}
			previous = at;
		}
	}
	if (!IsInside(Out.KeysOffset, (rows + 1u) * 4u, size))
	{
		return Fail(OutError, FString("the table's key offsets lie outside its payload"));
	}
	{
		const uint64 base = Out.KeysOffset + (rows + 1u) * 4u;
		uint64 previous = 0u;
		for (uint64 i = 0u; i <= rows; ++i)
		{
			const uint64 at = ReadCookedLe(Payload, Out.KeysOffset + i * 4u, 4u);
			if (at < previous || !IsInside(base, at, size))
			{
				return Fail(OutError, FString::Format("the table's key {} lies outside its payload", i));
			}
			previous = at;
		}
	}
	if (!IsInside(Out.IndexOffset, static_cast<uint64>(Out.IndexCount) * TableIndexEntryBytes, size))
	{
		return Fail(OutError, FString("the table's index directory lies outside its payload"));
	}
	for (uint32 i = 0u; i < Out.IndexCount; ++i)
	{
		const uint64 entry = Out.IndexOffset + static_cast<uint64>(i) * TableIndexEntryBytes;
		const uint64 kind = ReadCookedLe(Payload, entry + 4u, 4u);
		const uint64 keys = ReadCookedLe(Payload, entry + 8u, 4u);
		const uint64 order = ReadCookedLe(Payload, entry + 12u, 4u);
		if (kind > static_cast<uint32>(ETableIndexKind::String))
		{
			return Fail(OutError, FString::Format("the table's index {} has an unknown kind {}", i, kind));
		}
		if (kind == static_cast<uint32>(ETableIndexKind::None))
		{
			continue;
		}
		if (keys % 8u != 0u || !IsInside(keys, rows * 8u, size) || !IsInside(order, rows * 4u, size))
		{
			return Fail(OutError, FString::Format("the table's index {} lies outside its payload", i));
		}
		for (uint64 r = 0u; r < rows; ++r)
		{
			if (ReadCookedLe(Payload, order + r * 4u, 4u) >= rows)
			{
				return Fail(OutError, FString::Format("the table's index {} names a row outside the table", i));
			}
			if (kind == static_cast<uint32>(ETableIndexKind::String))
			{
				const uint64 key = ReadCookedLe(Payload, keys + r * 8u, 8u);
				if (!IsInside(key & 0xFFFFFFFFull, key >> 32u, size))
				{
					return Fail(OutError, FString::Format("the table's index {} holds text outside its payload", i));
				}
			}
		}
	}
	return true;
}
}
