#pragma once

#include <memory>
#include <optional>
#include <source_location>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRefConst.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Containers/String.h"


/**
 * The asset manager (AssetManager-Design §10.7; M6 decisions 4, 5, 50; piece K6): the front door over the stage's catalog
 * and streamable manager. It holds no index of its own: text resolves only through ICatalog::ResolvePath, ResolvePrimary
 * and ResolveRow, so it resolves the same in dev and in a package (the cook writes PATHS, FormerPaths included, and
 * PRIMARY). SGameContext::Assets is a reference to it.
 *
 * M6's surface (decision 4): Resolve (an FRT_ASSET constant, or the three text forms of §4.4 - a mount path with an
 * optional "#label", "Alias:Name", "DataTable:Name#Row"), LoadNow and TryGet, ReadRaw, the streamable manager, the
 * catalog, IsIdle, DumpLoaded and ExplainResidency. M10 adds Resolve(SPrimaryAssetId), GetPrimaryAssetIds, Query,
 * QueryRows, GetTag, LoadPrimary*, LoadByQuery, LoadRows and ChangeBundles as further exported non-virtual members (no ABI
 * change). A GUID constant resolves to GetIdOf(Ref) with no lookup; dev builds check its path hint once and log a stale
 * one (`[assets]`). No inline member touches data. Main thread.
 */
namespace frt::assets
{
class ICatalog;

/**
 * What the stage builds the front door over. Catalog and Streamable outlive it. IsPipelineIdle (dev, optional): the
 * registry's initial scan is done and the watcher queue is empty - IsIdle's dev half (§8.10); null: always idle.
 */
struct SAssetManagerDesc
{
	const ICatalog* Catalog = nullptr;
	CStreamableManager* Streamable = nullptr;
	void* PipelineUser = nullptr;
	bool (*IsPipelineIdle) (void* User) = nullptr;
};

class FRT_CORE_API CAssetManager final
{
public:
	explicit CAssetManager (const SAssetManagerDesc& Desc);
	~CAssetManager ();

	CAssetManager (const CAssetManager&) = delete;
	CAssetManager& operator= (const CAssetManager&) = delete;

	// ---- Directory (no I/O) ----
	[[nodiscard]] std::optional<SAssetId64> Resolve (SAssetRefConst Ref) const;
	[[nodiscard]] std::optional<SAssetId64> Resolve (FStringView Text) const;

	// ---- Loading ----
	// Explicit, accounted synchronous loads (§8.11): the payload when Ready, the Failed placeholder after a failure;
	// empty when the reference does not resolve or names another type.
	template <typename T>
	TAssetPtr<T> LoadNow (SAssetRefConst Ref, std::source_location Where = std::source_location::current())
	{
		return TAssetPtr<T>::FromSlot(LoadNowSlot(Ref, Where));
	}
	template <typename T>
	TAssetPtr<T> LoadNow (FStringView Text, std::source_location Where = std::source_location::current())
	{
		return TAssetPtr<T>::FromSlot(LoadNowSlot(Text, Where));
	}
	// Resident (Ready or Cached) only; no I/O.
	template <typename T>
	TAssetPtr<T> TryGet (SAssetRefConst Ref) const
	{
		return TAssetPtr<T>::FromSlot(TryGetSlot(Ref));
	}
	// A Raw asset's bytes (fonts, JSON): LoadNow, a copy into Out, the release (the slot drops to the soft cache). False,
	// Out empty, when it does not resolve, failed or is not frt.Raw.
	bool ReadRaw (SAssetRefConst Ref, std::vector<uint8>& Out, std::source_location Where = std::source_location::current());

	// The untyped halves of the templates above.
	HAsset LoadNowSlot (SAssetRefConst Ref, std::source_location Where = std::source_location::current());
	HAsset LoadNowSlot (FStringView Text, std::source_location Where = std::source_location::current());
	[[nodiscard]] HAsset TryGetSlot (SAssetRefConst Ref) const;

	// ---- Mechanism and audit ----
	[[nodiscard]] CStreamableManager& GetStreamableManager ();
	[[nodiscard]] const ICatalog& GetCatalog () const;
	// The streamable manager is idle and, in dev, the initial scan is done and the watcher queue is empty (§8.10).
	[[nodiscard]] bool IsIdle () const;
	void DumpLoaded (FString& Out) const;
	// Which handles, sets and owners keep Id resident, and since when.
	void ExplainResidency (SAssetId64 Id, FString& Out) const;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}
