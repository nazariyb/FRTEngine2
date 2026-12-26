#pragma once

#include <filesystem>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Io/IoTypes.h"
#include "Containers/String.h"


/**
 * The package's chunk source (AssetManager-Design §8.6 "loose", §11.4's last bullet; M6 decision 33; piece I6): a loose
 * cook's chunks, read like a pak's. One file per asset, `Content/Chunks/<aa>/<AssetId64 as 16 hex digits>.chunk`, its
 * Header chunk first and each bulk chunk at a 4 KiB-aligned offset, the stored bytes as the DDC held them; the mounted
 * cooked registry's CHUNKS section (Assets/Catalog/CookedRegistry.h) says where each chunk lies.
 *
 * Resolve is one binary search in CHUNKS. A location's FileIndex is the CHUNKS index of its asset's Header chunk, so an
 * index names one asset's file for the process's lifetime and OpenFile turns it back into the path with no table of its
 * own (the dispatcher's LRU keeps the opens, Assets/Io/IoTypes.h). A failed read under this source is a load failure
 * (LOAD003), never a rebuild: a package has nothing to build from (decision 36).
 *
 * Threads: Resolve and GetChunkCount on the dispatcher's owner, OpenFile on any thread; all of them only read the mounted
 * registry, which never changes. The registry outlives the source. Compiled into Release.
 */
namespace frt::assets
{
class CCookedRegistry;


class FRT_CORE_API CLooseChunkSource final : public IChunkSource
{
public:
	// ContentDir: the package's (or a cook's) Content/ directory, which holds Chunks/ and the AssetRegistry.bin that
	// Registry mounted. A relative one is made absolute here, against the current directory now: OpenFile's paths are
	// absolute, as IChunkSource promises, whatever the current directory is when a worker opens them.
	CLooseChunkSource (const CCookedRegistry& Registry, const std::filesystem::path& ContentDir);
	virtual ~CLooseChunkSource () override;

	CLooseChunkSource (const CLooseChunkSource&) = delete;
	CLooseChunkSource& operator= (const CLooseChunkSource&) = delete;

	[[nodiscard]] virtual bool Resolve (const SIoChunkId& Id, SIoChunkLocation& Out) const override;
	[[nodiscard]] virtual bool OpenFile (uint32 FileIndex, FString& OutPath) const override;
	[[nodiscard]] virtual uint32 GetChunkCount (SAssetId64 Asset) const override;

	[[nodiscard]] const std::filesystem::path& GetContentDir () const noexcept { return ContentDir; }

private:
	const CCookedRegistry& Registry;
	std::filesystem::path ContentDir;
};
}
