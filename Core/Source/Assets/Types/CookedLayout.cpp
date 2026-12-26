#include "Assets/Types/CookedLayout.h"

#include <cstring>

#include "Assets/Io/IoTypes.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"


// The cooked container's generic reader and writer (CookedLayout.h; AssetManager-Design §11.3; M8 decision 23). A builder
// source of every row that writes a cooked asset (Assets/BuilderVersions.inl): pure functions of their arguments.
namespace frt::assets
{
static_assert(
	CookedBulkKindBulk == static_cast<uint8>(EIoChunkKind::Bulk)
	&& CookedBulkKindOptionalBulk == static_cast<uint8>(EIoChunkKind::OptionalBulk)
	&& CookedBulkKindRaw == static_cast<uint8>(EIoChunkKind::Raw));
static_assert(
	CookedDestinationCpu == static_cast<uint8>(EOutputDestination::Cpu)
	&& CookedDestinationGpuBuffer == static_cast<uint8>(EOutputDestination::GpuBuffer)
	&& CookedDestinationGpuTexture == static_cast<uint8>(EOutputDestination::GpuTexture));


namespace
{
constexpr uint8 MagicBytes[4] = { 'F', 'R', 'T', 'C' };

bool Fail (FString& Error, FString Message)
{
	Error = std::move(Message);
	return false;
}

// Whether [Offset, Offset + Bytes) lies inside Size, without overflow.
constexpr bool IsInside (uint64 Offset, uint64 Bytes, uint64 Size) noexcept
{
	return Offset <= Size && Bytes <= Size - Offset;
}
}


SCookedImport SCookedContainerView::GetImport (uint32 Index) const noexcept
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

SCookedBulkEntry SCookedContainerView::GetBulk (uint32 Index) const noexcept
{
	SCookedBulkEntry entry;
	if (Index >= BulkCount)
	{
		return entry;
	}
	const uint64 at = static_cast<uint64>(Index) * CookedBulkEntryBytes;
	entry.Index = static_cast<uint16>(ReadCookedLe(Bulk, at, 2u));
	entry.Kind = static_cast<uint8>(ReadCookedLe(Bulk, at + 2u, 1u));
	entry.Destination = static_cast<uint8>(ReadCookedLe(Bulk, at + 3u, 1u));
	entry.Flags = static_cast<uint32>(ReadCookedLe(Bulk, at + 4u, 4u));
	entry.RawSize = ReadCookedLe(Bulk, at + 8u, 8u);
	return entry;
}

void WriteCookedContainer (const SCookedContainerDesc& Desc, std::vector<uint8>& Out)
{
	const size_t start = Out.size();
	const uint32 alignment = Desc.PayloadAlignment != 0u ? Desc.PayloadAlignment : 1u;
	const uint64 tablesEnd = CookedLayoutHeaderBytes + static_cast<uint64>(Desc.Imports.size()) * CookedImportBytes
		+ static_cast<uint64>(Desc.Bulk.size()) * CookedBulkEntryBytes;
	const uint64 payloadOffset = (tablesEnd + alignment - 1u) / alignment * alignment;
	Out.reserve(start + static_cast<size_t>(payloadOffset) + Desc.Payload.size());
	Out.insert(Out.end(), std::begin(MagicBytes), std::end(MagicBytes));
	AppendCookedLe(Out, CookedLayoutContainerVersion, 2u);
	AppendCookedLe(Out, Desc.TypeVersion, 2u);
	AppendCookedLe(Out, 0u, 1u);   // ByteOrder: little endian
	AppendCookedLe(Out, 0u, 3u);   // Reserved
	AppendCookedLe(Out, Desc.Imports.size(), 4u);
	AppendCookedLe(Out, Desc.TypeId, 8u);
	AppendCookedLe(Out, Desc.SchemaHash, 8u);
	AppendCookedLe(Out, Desc.LayoutHash, 8u);
	AppendCookedLe(Out, Desc.Bulk.size(), 4u);
	AppendCookedLe(Out, payloadOffset, 4u);
	AppendCookedLe(Out, Desc.Payload.size(), 4u);
	for (const SCookedImport& import : Desc.Imports)
	{
		Out.insert(Out.end(), std::begin(import.Guid.Bytes), std::end(import.Guid.Bytes));
		AppendCookedLe(Out, import.SubId, 8u);
	}
	for (const SCookedBulkEntry& entry : Desc.Bulk)
	{
		AppendCookedLe(Out, entry.Index, 2u);
		AppendCookedLe(Out, entry.Kind, 1u);
		AppendCookedLe(Out, entry.Destination, 1u);
		AppendCookedLe(Out, entry.Flags, 4u);
		AppendCookedLe(Out, entry.RawSize, 8u);
	}
	while (Out.size() - start < payloadOffset)
	{
		Out.push_back(0u);
	}
	Out.insert(Out.end(), Desc.Payload.begin(), Desc.Payload.end());
}

bool ReadCookedHeader (std::span<const uint8> Chunk, SCookedHeaderFields& Out, FString& Error)
{
	Out = SCookedHeaderFields {};
	if (Chunk.size() < CookedLayoutHeaderBytes)
	{
		return Fail(
			Error,
			FString::Format(
				"the header chunk has {} bytes, fewer than the {} of a cooked header", Chunk.size(),
				CookedLayoutHeaderBytes));
	}
	if (std::memcmp(Chunk.data(), MagicBytes, sizeof(MagicBytes)) != 0)
	{
		return Fail(Error, FString("the header chunk does not start with 'FRTC'"));
	}
	const uint64 container = ReadCookedLe(Chunk, 4u, 2u);
	if (container != CookedLayoutContainerVersion)
	{
		return Fail(
			Error,
			FString::Format(
				"cooked container version {}, this build reads {}", container, CookedLayoutContainerVersion));
	}
	if (ReadCookedLe(Chunk, 8u, 1u) != 0u)
	{
		return Fail(Error, FString("the payload is not little endian"));
	}
	if (ReadCookedLe(Chunk, 9u, 3u) != 0u)
	{
		return Fail(Error, FString("the header's reserved bytes are not zero"));
	}
	Out.TypeVersion = static_cast<uint16>(ReadCookedLe(Chunk, 6u, 2u));
	Out.ImportCount = static_cast<uint32>(ReadCookedLe(Chunk, 12u, 4u));
	Out.TypeId = ReadCookedLe(Chunk, 16u, 8u);
	Out.SchemaHash = ReadCookedLe(Chunk, 24u, 8u);
	Out.LayoutHash = ReadCookedLe(Chunk, 32u, 8u);
	Out.BulkCount = static_cast<uint32>(ReadCookedLe(Chunk, 40u, 4u));
	Out.PayloadOffset = static_cast<uint32>(ReadCookedLe(Chunk, 44u, 4u));
	Out.PayloadSize = static_cast<uint32>(ReadCookedLe(Chunk, 48u, 4u));
	return true;
}

bool ReadCookedContainer (std::span<const uint8> Chunk, SCookedContainerView& Out, FString& Error)
{
	Out = SCookedContainerView {};
	SCookedHeaderFields header;
	if (!ReadCookedHeader(Chunk, header, Error))
	{
		return false;
	}
	Out.TypeVersion = header.TypeVersion;
	Out.TypeId = header.TypeId;
	Out.SchemaHash = header.SchemaHash;
	Out.LayoutHash = header.LayoutHash;
	Out.ImportCount = header.ImportCount;
	Out.BulkCount = header.BulkCount;
	Out.PayloadOffset = header.PayloadOffset;

	const uint64 importBytes = static_cast<uint64>(header.ImportCount) * CookedImportBytes;
	if (!IsInside(CookedLayoutHeaderBytes, importBytes, Chunk.size()))
	{
		return Fail(
			Error,
			FString::Format(
				"the import table ({} entries) lies outside the {}-byte chunk", header.ImportCount, Chunk.size()));
	}
	const uint64 bulkOffset = CookedLayoutHeaderBytes + importBytes;
	const uint64 bulkBytes = static_cast<uint64>(header.BulkCount) * CookedBulkEntryBytes;
	if (!IsInside(bulkOffset, bulkBytes, Chunk.size()))
	{
		return Fail(
			Error,
			FString::Format(
				"the bulk table ({} entries) lies outside the {}-byte chunk", header.BulkCount, Chunk.size()));
	}
	const uint64 tablesEnd = bulkOffset + bulkBytes;
	if (header.PayloadOffset < tablesEnd || !IsInside(header.PayloadOffset, header.PayloadSize, Chunk.size()))
	{
		return Fail(
			Error,
			FString::Format(
				"the payload ({} bytes at {}) lies outside the {}-byte chunk or over its tables (which end at {})",
				header.PayloadSize, header.PayloadOffset, Chunk.size(), tablesEnd));
	}
	Out.Imports = Chunk.subspan(CookedLayoutHeaderBytes, static_cast<size_t>(importBytes));
	Out.Bulk = Chunk.subspan(static_cast<size_t>(bulkOffset), static_cast<size_t>(bulkBytes));
	Out.Payload = Chunk.subspan(header.PayloadOffset, header.PayloadSize);
	uint32 previous = 0u;
	for (uint32 i = 0u; i < Out.BulkCount; ++i)
	{
		const uint32 index =
			static_cast<uint32>(ReadCookedLe(Out.Bulk, static_cast<uint64>(i) * CookedBulkEntryBytes, 2u));
		if (index <= previous)
		{
			const FString message =
				FString::Format("bulk entry {} names chunk {}, not one after {}", i, index, previous);
			Out = SCookedContainerView {};
			return Fail(Error, message);
		}
		previous = index;
	}
	return true;
}
}
