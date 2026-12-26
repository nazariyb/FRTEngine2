#include "Assets/Pipeline/Builders/RawBuilder.h"

#include <vector>

#include "Assets/BuilderGuard.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/CookedLayout.h"


// The Raw builder and frt.Raw's format (RawBuilder.h). A builder source (Assets/BuilderVersions.inl, the Raw row): a pure
// function of the source's bytes, reached through IBuildContext only, so Tools/Lint/CheckPipeline.py passes over it.
namespace frt::assets
{
namespace
{
constexpr uint32 RawPayloadBytes = 8u;
constexpr uint16 RawDataChunkIndex = 1u;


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

	virtual const SAssetBuilderInfo& GetInfo () const override { return Info; }

	// Raw has no settings: nothing but the source enters its key.
	virtual void WriteKeySettings (
		const SResolvedSettings& /*Settings*/,
		const STargetView& /*Target*/,
		CKeyWriter& /*Writer*/) const override
	{}

	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& /*Settings*/,
		SBuildOutputs& Out) const override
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
	const SCookedBulkEntry bulk { RawDataChunkIndex, RawDataChunkKind, CookedDestinationCpu, 0u, size };
	std::vector<uint8> payload;
	AppendCookedLe(payload, size, RawPayloadBytes);
	SCookedContainerDesc desc;
	desc.TypeVersion = RawTypeVersion;
	desc.TypeId = GetCookedTypeId(RawTypeName);
	desc.Bulk = std::span<const SCookedBulkEntry>(&bulk, 1u);   // SchemaHash and LayoutHash 0: a hand-written layout
	desc.Payload = payload;
	desc.PayloadAlignment = 1u;
	std::vector<uint8> header;
	WriteCookedContainer(desc, header);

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
	SCookedContainerView view;
	FString error;
	if (Header.size() != RawHeaderBytes || !ReadCookedContainer(Header, view, error))
	{
		return std::nullopt;
	}
	// One bulk entry and an 8-byte payload in 76 bytes leave the payload one place, 68.
	const bool bHeaderOk = view.TypeVersion == RawTypeVersion && view.TypeId == GetCookedTypeId(RawTypeName)
		&& view.SchemaHash == 0u && view.LayoutHash == 0u && view.ImportCount == 0u && view.BulkCount == 1u
		&& view.Payload.size() == RawPayloadBytes;
	if (!bHeaderOk)
	{
		return std::nullopt;
	}
	const uint64 size = ReadCookedLe(view.Payload, 0u, RawPayloadBytes);
	if (view.GetBulk(0u) != SCookedBulkEntry { RawDataChunkIndex, RawDataChunkKind, CookedDestinationCpu, 0u, size })
	{
		return std::nullopt;
	}
	return size;
}
}
