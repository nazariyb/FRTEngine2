#include "Assets/Runtime/LoadPipeline.h"

#include <algorithm>
#include <cstring>

#include "Hash/Compression.h"


// The worker half of a load (LoadPipeline.h): decompression, the raw-hash check and Decode, on a worker of the stage's
// pool. Nothing here reads a slot column, the catalog or TLSF: everything arrives in the job by value.
namespace frt::assets::pipeline
{
void RunDecode (SDecodeJob& Job)
{
	std::vector<SAssetHeapBlock> raw;
	raw.reserve(Job.Chunks.size());
	for (size_t i = 0u; i < Job.Chunks.size(); ++i)
	{
		SReadChunk& chunk = Job.Chunks[i];
		const std::span<const uint8> stored(
			static_cast<const uint8*>(chunk.Block.GetData()),
			std::min<size_t>(static_cast<size_t>(chunk.Block.GetSize()), chunk.StoredSize));
		if (stored.size() != chunk.StoredSize)
		{
			Job.bReadFailure = true;
			Job.ReadError = FString::Format(
				"chunk {} of asset {:016x} holds {} of its {} stored bytes", i, Job.Id.Value, stored.size(),
				chunk.StoredSize);
			return;
		}
		SAssetHeapBlock block;
		if (chunk.Codec == EChunkCodec::Zstd)
		{
			// Decision 14: the decoder is the one decompression site.
			std::optional<std::vector<uint8>> bytes = compression::DecompressZstd(stored, chunk.RawSize);
			if (!bytes)
			{
				Job.bReadFailure = true;
				Job.ReadError = FString::Format(
					"chunk {} of asset {:016x} is not one zstd frame of {} bytes", i, Job.Id.Value, chunk.RawSize);
				return;
			}
			if (!bytes->empty())
			{
				block = Job.Heap->Allocate(
					bytes->size(), 16u, SAssetHeapTag { EAssetHeapClass::Decode, Job.Tag.AssetType, Job.Tag.LoadSet });
				if (!block)
				{
					Job.bReadFailure = true;
					Job.ReadError = FString::Format(
						"chunk {} of asset {:016x}: {} bytes could not be had for its raw bytes", i, Job.Id.Value,
						bytes->size());
					return;
				}
				std::memcpy(block.GetData(), bytes->data(), bytes->size());
			}
		}
		else
		{
			if (chunk.RawSize != chunk.StoredSize)
			{
				Job.bReadFailure = true;
				Job.ReadError = FString::Format(
					"chunk {} of asset {:016x} is stored as it is but its raw size {} is not its stored size {}", i,
					Job.Id.Value, chunk.RawSize, chunk.StoredSize);
				return;
			}
			block = std::move(chunk.Block);
		}
		if (Job.bVerifyRawHashes && !chunk.bFromMemory && chunk.RawHash.IsValid())
		{
			const std::span<const uint8> bytes(
				static_cast<const uint8*>(block.GetData()), static_cast<size_t>(block.GetSize()));
			if (hash::HashContent(bytes) != chunk.RawHash)
			{
				Job.bReadFailure = true;
				Job.ReadError = FString::Format(
					"chunk {} of asset {:016x}: its raw bytes do not match their hash", i, Job.Id.Value);
				return;
			}
		}
		raw.push_back(std::move(block));
	}
	Job.Chunks.clear();   // the stored blocks go now; the raw ones are the decoder's

	SDecodeInput input;
	input.Slot = Job.Slot;
	input.Id = Job.Id;
	input.AssetType = Job.AssetType;
	input.Type = Job.ReflectedType;
	input.RowType = Job.RowType;
	input.Chunks = raw;
	input.Heap = Job.Heap;
	input.Tag = SAssetHeapTag { EAssetHeapClass::Decode, Job.Tag.AssetType, Job.Tag.LoadSet };
	Job.Result = Job.Type->Decode(input, Job.Output);
}
}
