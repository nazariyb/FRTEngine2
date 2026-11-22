#include "Assets/Pipeline/Builders/RawBuilder.h"

#include <vector>

#include "Assets/BuilderGuard.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Hash/StableHash.h"


// The Raw builder and frt.Raw's format (RawBuilder.h). A builder source (Assets/BuilderVersions.inl, the Raw row): a pure
// function of the source's bytes, reached through IBuildContext only, so Tools/Lint/CheckPipeline.py passes over it.
namespace frt::assets
{
namespace
{
constexpr uint32 RawPayloadOffset = CookedHeaderBytes + CookedBulkBytes;
constexpr uint32 RawPayloadBytes = 8u;
constexpr uint16 RawDataChunkIndex = 1u;
constexpr uint8 CpuDestination = 0u;   // EOutputDestination::Cpu

void AppendLe (std::vector<uint8>& Out, uint64 Value, uint32 Bytes)
{
	for (uint32 i = 0u; i < Bytes; ++i)
	{
		Out.push_back(static_cast<uint8>(Value >> (8u * i)));
	}
}

uint64 ReadLe (std::span<const uint8> Bytes, uint32 Offset, uint32 Count) noexcept
{
	uint64 value = 0u;
	for (uint32 i = 0u; i < Count; ++i)
	{
		value |= static_cast<uint64>(Bytes[Offset + i]) << (8u * i);
	}
	return value;
}

uint64 GetRawTypeId () noexcept
{
	return hash::Xxh3_64(FStringView(RawTypeName));
}

class CRawBuilder final : public IAssetBuilder
{
public:
	CRawBuilder () noexcept
	{
		Info.Name = RawBuilderName;
		Info.Bucket = RawBucket;
		// The row's GUID: the version every Raw key carries (WriteBuilderKeyHeader reads the same row).
		const SBuilderInfo* const row = FindBuilder(RawBuilderName);
		Info.Version = row != nullptr ? row->Version : SGuid {};
		Info.Facet = ETargetFacet::None;
	}

	const SAssetBuilderInfo& GetInfo () const override { return Info; }

	// Raw has no settings: nothing but the source enters its key.
	void WriteKeySettings (const SResolvedSettings& /*Settings*/, const STargetView& /*Target*/, CKeyWriter& /*Writer*/) const override {}

	EBuildResult Build (IBuildContext& Context, const SResolvedSettings& /*Settings*/, SBuildOutputs& Out) const override
	{
		if (Context.IsCancelled())
		{
			return EBuildResult::Cancelled;
		}
		WriteRawOutputs(Context.ReadSource(), Out);
		return EBuildResult::Ok;
	}

private:
	SAssetBuilderInfo Info;
};
}


void WriteRawOutputs (std::span<const uint8> Bytes, SBuildOutputs& Out)
{
	const uint64 size = Bytes.size();
	std::vector<uint8> header;
	header.reserve(RawHeaderBytes);
	header.push_back('F');
	header.push_back('R');
	header.push_back('T');
	header.push_back('C');
	AppendLe(header, CookedContainerVersion, 2u);
	AppendLe(header, RawTypeVersion, 2u);
	AppendLe(header, 0u, 1u);           // ByteOrder: little endian
	AppendLe(header, 0u, 3u);           // Reserved
	AppendLe(header, 0u, 4u);           // ImportCount
	AppendLe(header, GetRawTypeId(), 8u);
	AppendLe(header, 0u, 8u);           // SchemaHash: a hand-written layout
	AppendLe(header, 0u, 8u);           // LayoutHash
	AppendLe(header, 1u, 4u);           // BulkCount
	AppendLe(header, RawPayloadOffset, 4u);
	AppendLe(header, RawPayloadBytes, 4u);
	// SCookedBulk of Data.
	AppendLe(header, RawDataChunkIndex, 2u);
	AppendLe(header, RawDataChunkKind, 1u);
	AppendLe(header, CpuDestination, 1u);
	AppendLe(header, 0u, 4u);           // Flags: required
	AppendLe(header, size, 8u);
	// The payload: the size.
	AppendLe(header, size, 8u);

	Out.Add("Header") = std::move(header);
	// Added after the header: Add may move the values.
	std::vector<uint8>& data = Out.Add("Data");
	data.assign(Bytes.begin(), Bytes.end());
}

const IAssetBuilder& GetRawBuilder () noexcept
{
	static const CRawBuilder builder;
	return builder;
}

std::optional<uint64> ReadRawHeader (std::span<const uint8> Header) noexcept
{
	if (Header.size() != RawHeaderBytes || Header[0] != 'F' || Header[1] != 'R' || Header[2] != 'T' || Header[3] != 'C')
	{
		return std::nullopt;
	}
	const bool bHeaderOk = ReadLe(Header, 4u, 2u) == CookedContainerVersion && ReadLe(Header, 6u, 2u) == RawTypeVersion
		&& ReadLe(Header, 8u, 4u) == 0u && ReadLe(Header, 12u, 4u) == 0u && ReadLe(Header, 16u, 8u) == GetRawTypeId()
		&& ReadLe(Header, 24u, 8u) == 0u && ReadLe(Header, 32u, 8u) == 0u && ReadLe(Header, 40u, 4u) == 1u
		&& ReadLe(Header, 44u, 4u) == RawPayloadOffset && ReadLe(Header, 48u, 4u) == RawPayloadBytes;
	const bool bBulkOk = ReadLe(Header, 52u, 2u) == RawDataChunkIndex && ReadLe(Header, 54u, 1u) == RawDataChunkKind
		&& ReadLe(Header, 55u, 1u) == CpuDestination && ReadLe(Header, 56u, 4u) == 0u;
	if (!bHeaderOk || !bBulkOk)
	{
		return std::nullopt;
	}
	const uint64 size = ReadLe(Header, RawPayloadOffset, 8u);
	if (ReadLe(Header, 60u, 8u) != size)
	{
		return std::nullopt;
	}
	return size;
}
}
