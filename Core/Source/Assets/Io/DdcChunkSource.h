#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Containers/String.h"


/**
 * The dev chunk source (AssetManager-Design §8.6 "DDC values"; M6 decision 36): DDC values read like chunks. The build
 * service (C6) records, for every value of a step it resolved, an SDdcValueLocation in the step's BuildState entry and
 * publishes them here, so a warm start resolves a load with no record parse on the main thread; a transient build's
 * outputs are published as blocks in memory. CIoDispatcher (A6) resolves through it and opens its files.
 *
 * Two tables:
 * - chunks: SAssetId64 -> the asset's locations in chunk-index order (index 0 the Header, then the builder's other values
 *   in order). Main thread only (asserted in builds with assertions). Resolve is one hash lookup: it never builds,
 *   searches or parses a record. A chunk is looked up by (asset, index); its kind is a hint.
 * - files: the DDC-relative paths behind SIoChunkLocation::FileIndex, deduplicated and append-only - an index is never
 *   reused or renamed, so a stale completion can never name another file. OpenFile reads it on any thread (the
 *   dispatcher's open tasks run on workers).
 *
 * There is no locator interface: this class alone turns an SDdcValueLocation::File into a FileIndex. A DDC read failure is
 * a miss (decision 36): the provider closes the file through the dispatcher, deletes the record and rebuilds, then
 * publishes the new locations here. Compiled in every configuration; only dev hosts create one (FRT_WITH_DEV_TOOLS).
 */
namespace frt::assets
{
class FRT_CORE_API CDdcChunkSource final : public IChunkSource
{
public:
	// DdcRoot: the open store's root (CDerivedDataCache::GetRoot()); File names resolve below it. The constructing thread
	// is the owner (the main thread).
	explicit CDdcChunkSource (const std::filesystem::path& DdcRoot);
	virtual ~CDdcChunkSource () override;

	CDdcChunkSource (const CDdcChunkSource&) = delete;
	CDdcChunkSource& operator= (const CDdcChunkSource&) = delete;

	// ---- IChunkSource ----
	[[nodiscard]] virtual bool Resolve (const SIoChunkId& Id, SIoChunkLocation& Out) const override;
	[[nodiscard]] virtual bool OpenFile (uint32 FileIndex, FString& OutPath) const override;
	[[nodiscard]] virtual uint32 GetChunkCount (SAssetId64 Asset) const override;

	// ---- Publishing (owner thread) ----

	/**
	 * The asset's values as the build service located them, in chunk-index order; replaces whatever was published for
	 * Asset (a rebuild's new locations, a transient build's blocks, which are released). An empty span publishes an
	 * asset with no chunks. A location whose File is empty or not a relative path below the root is refused: nothing
	 * changes and false is returned.
	 */
	bool Publish (SAssetId64 Asset, std::span<const SDdcValueLocation> Locations);
	// A transient build's outputs (ECachePolicy::Transient, decision 25): each block is one chunk's raw bytes, held here
	// (one reference each) until the next Publish, PublishTransient or Forget of Asset. An empty block is refused.
	bool PublishTransient (SAssetId64 Asset, std::span<const SAssetHeapBlock> Blocks);
	// Drops what was published for Asset (its blocks are released); the file table keeps its paths.
	void Forget (SAssetId64 Asset);

	[[nodiscard]] bool IsPublished (SAssetId64 Asset) const;
	// The file index of a DDC-relative path published before ('/' separated, as SDdcValueLocation::File); nullopt when
	// none was. Any thread. For the miss path: the dispatcher's CloseFile before CDerivedDataCache::DeleteRecord.
	[[nodiscard]] std::optional<uint32> FindFileIndex (FStringView File) const;

	[[nodiscard]] uint32 GetAssetCount () const;   // published assets, owner thread
	[[nodiscard]] uint32 GetFileCount () const;    // distinct files ever published, any thread
	[[nodiscard]] const std::filesystem::path& GetRoot () const noexcept;

private:
	struct SImpl;
	std::unique_ptr<SImpl> Impl;
};
}
