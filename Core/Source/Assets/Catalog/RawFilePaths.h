#pragma once

#include <filesystem>
#include <memory>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"


/**
 * Ids of raw-copied assets as files (AssetManager-Design §14.1; M7 decisions 10, 11): what the material bridge turns a
 * decided texture reference into, because SMaterial's four texture strings still feed CTextureManager by path until M8.
 * The asset stage installs the one for its mode into the bridge (CMaterialBridge::SetRawFilePaths):
 * - dev (CreateRegistryRawFilePaths): the registry's record -> its file's mount path -> the mount table;
 * - Release (CreateCookedRawFilePaths): the cooked registry's raw records (CCookedRegistry::FindRawMountPath, decision 11)
 *   -> the package's mount table (CMountTable::ForPackage, decision 7).
 * It exists for raw-copied kinds only (textures until M8) and loses its last caller when M8 claims textures by handle:
 * M8's brief deletes this interface with the -Assets:Loader=0 bypass. Main thread.
 */
namespace frt::assets
{
class CAssetRegistry;
class CCookedRegistry;
class CMountTable;

class IRawFilePaths
{
public:
	virtual ~IRawFilePaths () = default;
	// The absolute path of Id's file (a canonical id); empty when nothing resolves it.
	[[nodiscard]] virtual std::filesystem::path Resolve (SAssetId64 Id) const = 0;
};

#if FRT_WITH_DEV_TOOLS
/**
 * Dev hosts' resolver: Id's record in Registry's live view (a sub-entry's: its file's), its mount path, then Mounts'
 * FromMountPath. An id the live view does not hold, or a path no mount maps, resolves to empty. Registry and Mounts must
 * outlive the resolver. Main thread (the live view).
 */
[[nodiscard]] FRT_CORE_API std::unique_ptr<IRawFilePaths> CreateRegistryRawFilePaths (const CAssetRegistry& Registry,
	const CMountTable& Mounts);
#endif

/**
 * Release's resolver (piece I7, Assets/Catalog/RawFilePaths.cpp): Id's raw record in Cooked (FindRawMountPath), then
 * Mounts' FromMountPath (the package mount table: `<package>/Engine/Content`, `<package>/Content`). An id with no raw
 * record resolves to empty. Cooked and Mounts must outlive the resolver. Main thread.
 */
[[nodiscard]] FRT_CORE_API std::unique_ptr<IRawFilePaths> CreateCookedRawFilePaths (const CCookedRegistry& Cooked,
	const CMountTable& Mounts);
}
