#include "Assets/Io/LooseChunkSource.h"

#include <system_error>

#include "Assets/Catalog/CookedRegistry.h"


namespace frt::assets
{
namespace
{
// IChunkSource::OpenFile gives an absolute path, opened on workers: a relative directory is resolved once, here.
std::filesystem::path MakeAbsolute (const std::filesystem::path& Path)
{
	std::error_code ec;
	std::filesystem::path absolute = std::filesystem::absolute(Path, ec);
	return ec ? Path : absolute;
}
}


CLooseChunkSource::CLooseChunkSource (const CCookedRegistry& InRegistry, const std::filesystem::path& InContentDir)
	: Registry(InRegistry)
	, ContentDir(MakeAbsolute(InContentDir))
{}

CLooseChunkSource::~CLooseChunkSource () = default;

bool CLooseChunkSource::Resolve (const SIoChunkId& Id, SIoChunkLocation& Out) const
{
	const std::optional<uint32> index = Registry.FindChunk(Id);
	if (!index)
	{
		return false;
	}
	const SCookedChunk& chunk = Registry.GetChunks()[*index];
	// An asset's chunks are contiguous with indices 0.. in order (the mount checked it): its Header is Index entries back.
	Out = SIoChunkLocation {};
	Out.FileIndex = *index - chunk.Id.Index;
	Out.Offset = chunk.Offset;
	Out.StoredSize = chunk.StoredSize;
	Out.RawSize = chunk.RawSize;
	Out.Codec = chunk.Codec;
	Out.RawHash = chunk.RawHash;
	return true;
}

bool CLooseChunkSource::OpenFile (uint32 FileIndex, FString& OutPath) const
{
	const std::span<const SCookedChunk> chunks = Registry.GetChunks();
	if (FileIndex >= chunks.size() || chunks[FileIndex].Id.Index != 0u)
	{
		return false;
	}
	std::filesystem::path path = ContentDir / GetLooseChunkPath(chunks[FileIndex].Id.GetAssetId()).ToPath();
	OutPath = FString::FromPath(path.make_preferred());
	return true;
}

uint32 CLooseChunkSource::GetChunkCount (SAssetId64 Asset) const
{
	const std::optional<uint32> record = Registry.FindRecord(Asset);
	return record ? Registry.GetChunkRange(*record).second : 0u;
}
}
