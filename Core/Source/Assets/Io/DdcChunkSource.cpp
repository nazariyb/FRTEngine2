#include "Assets/Io/DdcChunkSource.h"

#include <deque>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Platform/Thread.h"


namespace frt::assets
{
namespace
{
// A DDC-relative file as SDdcValueLocation::File spells it: not empty, no root, drive or stream (':'), no "." or ".."
// segment, no empty segment, no backslash. Anything else could name a file outside the store.
bool IsRelativeStoreFile (FStringView File) noexcept
{
	if (File.IsEmpty() || File.Find(':') != FStringView::NotFound || File.Find('\\') != FStringView::NotFound)
	{
		return false;
	}
	uint32 begin = 0u;
	for (;;)
	{
		const uint32 slash = File.Find('/', begin);
		const uint32 end = slash == FStringView::NotFound ? File.Len() : slash;
		const FStringView segment = File.Mid(begin, end - begin);
		if (segment.IsEmpty() || segment == "." || segment == "..")
		{
			return false;
		}
		if (slash == FStringView::NotFound)
		{
			return true;
		}
		begin = slash + 1u;
	}
}
}


struct CDdcChunkSource::SImpl
{
	std::filesystem::path Root;
	uint64 OwnerThread = 0u;

	// Owner thread only.
	std::unordered_map<uint64, std::vector<SIoChunkLocation>> Chunks;

	// Append-only; OpenFile and FindFileIndex read it on any thread.
	mutable std::shared_mutex FileMutex;
	std::deque<FString> Files;
	std::unordered_map<FString, uint32> FileIndexByPath;

	[[nodiscard]] bool IsOwnerThread () const noexcept { return platform::GetCurrentThreadId() == OwnerThread; }

	// The index of File, added when new. Owner thread.
	uint32 InternFile (FStringView File)
	{
		{
			const std::shared_lock lock(FileMutex);
			if (const auto it = FileIndexByPath.find(FString(File)); it != FileIndexByPath.end())
			{
				return it->second;
			}
		}
		const std::unique_lock lock(FileMutex);
		const uint32 index = static_cast<uint32>(Files.size());
		Files.emplace_back(File);
		FileIndexByPath.emplace(Files.back(), index);
		return index;
	}
};


CDdcChunkSource::CDdcChunkSource (const std::filesystem::path& DdcRoot)
	: Impl(std::make_unique<SImpl>())
{
	Impl->Root = DdcRoot;
	Impl->OwnerThread = platform::GetCurrentThreadId();
}

CDdcChunkSource::~CDdcChunkSource () = default;

bool CDdcChunkSource::Resolve (const SIoChunkId& Id, SIoChunkLocation& Out) const
{
	frt_assert(Impl->IsOwnerThread());
	const auto it = Impl->Chunks.find(Id.GetAssetId().Value);
	if (it == Impl->Chunks.end() || Id.Index >= it->second.size())
	{
		return false;
	}
	Out = it->second[Id.Index];
	return true;
}

bool CDdcChunkSource::OpenFile (uint32 FileIndex, FString& OutPath) const
{
	FString file;
	{
		const std::shared_lock lock(Impl->FileMutex);
		if (FileIndex >= Impl->Files.size())
		{
			return false;
		}
		file = Impl->Files[FileIndex];
	}
	std::filesystem::path path = Impl->Root / file.ToPath();
	OutPath = FString::FromPath(path.make_preferred());
	return true;
}

uint32 CDdcChunkSource::GetChunkCount (SAssetId64 Asset) const
{
	frt_assert(Impl->IsOwnerThread());
	const auto it = Impl->Chunks.find(Asset.Value);
	return it == Impl->Chunks.end() ? 0u : static_cast<uint32>(it->second.size());
}

bool CDdcChunkSource::Publish (SAssetId64 Asset, std::span<const SDdcValueLocation> Locations)
{
	frt_assert(Impl->IsOwnerThread());
	if (!Asset.IsValid() || Locations.size() > 0xFFFFu)
	{
		return false;
	}
	for (const SDdcValueLocation& location : Locations)
	{
		if (!IsRelativeStoreFile(location.File))
		{
			return false;
		}
	}
	std::vector<SIoChunkLocation> chunks;
	chunks.reserve(Locations.size());
	for (const SDdcValueLocation& location : Locations)
	{
		SIoChunkLocation& chunk = chunks.emplace_back();
		chunk.FileIndex = Impl->InternFile(location.File);
		chunk.Offset = location.Offset;
		chunk.StoredSize = location.StoredSize;
		chunk.RawSize = location.RawSize;
		chunk.Codec = location.Codec;
		chunk.RawHash = location.RawHash;
	}
	// The old entry (and any block of a transient build it held) goes when the new one replaces it.
	Impl->Chunks.insert_or_assign(Asset.Value, std::move(chunks));
	return true;
}

bool CDdcChunkSource::PublishTransient (SAssetId64 Asset, std::span<const SAssetHeapBlock> Blocks)
{
	frt_assert(Impl->IsOwnerThread());
	if (!Asset.IsValid() || Blocks.size() > 0xFFFFu)
	{
		return false;
	}
	for (const SAssetHeapBlock& block : Blocks)
	{
		if (!block.IsValid() || block.GetSize() > 0xFFFFFFFFull)
		{
			return false;
		}
	}
	std::vector<SIoChunkLocation> chunks;
	chunks.reserve(Blocks.size());
	for (const SAssetHeapBlock& block : Blocks)
	{
		SIoChunkLocation& chunk = chunks.emplace_back();
		chunk.FileIndex = InvalidIoFileIndex;
		chunk.Offset = 0u;
		chunk.StoredSize = static_cast<uint32>(block.GetSize());
		chunk.RawSize = chunk.StoredSize;
		chunk.Codec = EChunkCodec::None;
		chunk.Memory = block;
	}
	Impl->Chunks.insert_or_assign(Asset.Value, std::move(chunks));
	return true;
}

void CDdcChunkSource::Forget (SAssetId64 Asset)
{
	frt_assert(Impl->IsOwnerThread());
	Impl->Chunks.erase(Asset.Value);
}

bool CDdcChunkSource::IsPublished (SAssetId64 Asset) const
{
	frt_assert(Impl->IsOwnerThread());
	return Impl->Chunks.contains(Asset.Value);
}

std::optional<uint32> CDdcChunkSource::FindFileIndex (FStringView File) const
{
	const std::shared_lock lock(Impl->FileMutex);
	const auto it = Impl->FileIndexByPath.find(FString(File));
	if (it == Impl->FileIndexByPath.end())
	{
		return std::nullopt;
	}
	return it->second;
}

uint32 CDdcChunkSource::GetAssetCount () const
{
	frt_assert(Impl->IsOwnerThread());
	return static_cast<uint32>(Impl->Chunks.size());
}

uint32 CDdcChunkSource::GetFileCount () const
{
	const std::shared_lock lock(Impl->FileMutex);
	return static_cast<uint32>(Impl->Files.size());
}

const std::filesystem::path& CDdcChunkSource::GetRoot () const noexcept
{
	return Impl->Root;
}
}
