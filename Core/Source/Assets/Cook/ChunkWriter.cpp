#include "Assets/Cook/ChunkWriter.h"

#include <cstring>

#include "Assets/Catalog/CookedRegistry.h"
#include "Hash/Compression.h"
#include "Platform/BlockingFileReader.h"
#include "Platform/FileSystem.h"


namespace frt::assets
{
uint64 LayOutLooseChunks (std::span<const uint32> StoredSizes, std::vector<uint64>& OutOffsets)
{
	OutOffsets.clear();
	OutOffsets.reserve(StoredSizes.size());
	uint64 end = 0u;
	for (uint32 i = 0u; i < StoredSizes.size(); ++i)
	{
		const uint64 offset =
			i == 0u ? 0u : (end + LooseChunkAlignment - 1u) / LooseChunkAlignment * LooseChunkAlignment;
		OutOffsets.push_back(offset);
		end = offset + StoredSizes[i];
	}
	return end;
}

SChunkFileResult WriteLooseChunkFile (const std::filesystem::path& Path, std::span<const SChunkCopy> Chunks)
{
	SChunkFileResult result;
	std::vector<uint32> sizes;
	sizes.reserve(Chunks.size());
	for (const SChunkCopy& chunk : Chunks)
	{
		sizes.push_back(chunk.StoredSize);
	}
	std::vector<uint64> offsets;
	result.FileBytes = LayOutLooseChunks(sizes, offsets);

	std::vector<uint8> file(static_cast<size_t>(result.FileBytes), 0u);
	platform::CBlockingFileReader reader;
	std::filesystem::path openFile;
	for (uint32 i = 0u; i < Chunks.size(); ++i)
	{
		const SChunkCopy& chunk = Chunks[i];
		const auto fail = [&] (FString Why)
		{
			result.FailedChunk = i;
			result.Error = std::move(Why);
			result.Chunks.clear();
			return result;
		};
		if (chunk.Codec == EChunkCodec::None && chunk.StoredSize != chunk.RawSize)
		{
			return fail(FString::Format(
				"chunk {} is stored without a codec but its stored and raw sizes differ ({} and {})", i,
				chunk.StoredSize, chunk.RawSize));
		}
		if (openFile != chunk.File)
		{
			FString error;
			if (!reader.Open(chunk.File, &error))
			{
				return fail(FString::Format("chunk {}: {}", i, error));
			}
			openFile = chunk.File;
		}
		const std::span<uint8> destination(file.data() + offsets[i], chunk.StoredSize);
		FString error;
		if (chunk.StoredSize > 0u && !reader.ReadExactAt(chunk.Offset, destination, &error))
		{
			return fail(FString::Format(
				"chunk {}: reading {} bytes at {} of '{}' failed{}{}", i, chunk.StoredSize, chunk.Offset,
				FString::FromPath(chunk.File), error.IsEmpty() ? "" : ": ", error));
		}
		hash::SContentHash rawHash;
		if (chunk.Codec == EChunkCodec::Zstd)
		{
			const std::optional<std::vector<uint8>> raw = compression::DecompressZstd(destination, chunk.RawSize);
			if (!raw)
			{
				return fail(FString::Format(
					"chunk {}: its {} stored bytes are no zstd frame of {} bytes", i, chunk.StoredSize, chunk.RawSize));
			}
			rawHash = hash::HashContent(*raw);
		}
		else
		{
			rawHash = hash::HashContent(destination);
		}
		if (rawHash != chunk.RawHash)
		{
			return fail(FString::Format(
				"chunk {}: its bytes hash to {}, not {}", i, rawHash.ToString(), chunk.RawHash.ToString()));
		}
		SCookedChunkDesc& out = result.Chunks.emplace_back();
		out.Kind = chunk.Kind;
		out.Codec = chunk.Codec;
		out.Offset = offsets[i];
		out.StoredSize = chunk.StoredSize;
		out.RawSize = chunk.RawSize;
		out.RawHash = chunk.RawHash;
	}
	reader.Close();

	FString error;
	if (!platform::WriteFileBytes(Path, file, true, &error))
	{
		result.Chunks.clear();
		result.Error = FString::Format("writing '{}' failed: {}", FString::FromPath(Path), error);
		return result;
	}
	result.bWritten = true;
	return result;
}
}
