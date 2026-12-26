#pragma once

#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Runtime/AssetType.h"


/**
 * frt.Raw's loader (AssetManager-Design §7.11, §8.9, §11.3; M6 piece H6): a file that is its own payload - the engine's
 * fonts, a rule file's Raw list, a game builder's frt.Raw records (Core-TestGame's Test.Blob) - registered as frt.Raw's
 * SAssetTypeInfo::Runtime (Assets/CoreAssetTypes.cpp).
 *
 * Decode reads the Raw Header chunk with ReadRawHeader (Pipeline/Builders/RawBuilder.h, the one reader of the format
 * WriteRawOutputs writes) and checks that the Data chunk (chunk 1, kind Raw) holds exactly the size it names; it builds the
 * SRawPayload, whose span covers the Data chunk's block without a copy, in a block of its own tagged with the slot's asset
 * type and load set, and hands it over as Blocks[0] with SDecodeOutput::WorkerPayload; Finalize adopts it (a discarded
 * output is passed to Unload, like a data asset's). The placeholder is an empty span (§8.9). Pool: the one
 * SetDataTypesPool names; reload cost: the file's size.
 */
namespace frt::assets
{
// frt.Raw's payload: the file's bytes, valid while a handle holds the slot (until the next full Pump for a raw pointer).
struct SRawPayload
{
	std::span<const uint8> Bytes;
};


[[nodiscard]] FRT_CORE_API const IAssetType& GetRawType () noexcept;
}
