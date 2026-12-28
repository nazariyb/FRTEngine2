#pragma once

#include <limits>
#include <memory>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"
#include "Containers/StringMap.h"
#include "Containers/StringView.h"
#include "Functional/FunctionRef.h"


/**
 * The folders of all mounts as a person sees them: in the order of their names, each with the number of assets in it and below
 * it. Dev builds only.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::jobs
{
class CWorkerPool;
}


namespace frt::assets
{
class CRegistryView;

// No folder: above a mount, and what is not in the tree.
inline constexpr uint32 kNoFolder = ~0u;


struct FolderNode_D
{
	FString Path;                // the mount path as it is stored
	FString Name;                // as it is shown; a mount's has its slash: "/Project"
	uint32 Parent = kNoFolder;   // into FolderTree_T::GetNodes
	uint32 End = 0u;             // behind the last folder below it
	uint32 Depth = 0u;           // 0: a mount
	uint32 OwnAssetCount = 0u;   // in it
	uint32 AssetCount = 0u;      // in it and below it
	bool bRules = false;         // it has an Assets.yml
	// One of the assets in it, or else below it, by which it is found again elsewhere; invalid: there is none.
	SAssetId Asset;
	FString AssetPath;
	// When a tree had it for the first time, on the clock of whoever has the trees made; the first tree does not know.
	double Since = -std::numeric_limits<double>::infinity();
};


/**
 * The folders of one registry view. A folder stands before those below it, and those of one folder stand in the order in which
 * people read names. Immutable once it is made, so it may be made on any thread.
 */
class FRT_CORE_API FolderTree_T
{
public:
	FolderTree_T () = default;
	// Previous: the tree before this one, null: there was none. Seconds: now, for the folders that it did not have.
	explicit FolderTree_T (const CRegistryView& View, const FolderTree_T* Previous = nullptr, double Seconds = 0.0);

	// Of the view that it was made of; 0 before.
	[[nodiscard]] uint64 GetRevision () const noexcept { return Revision; }
	[[nodiscard]] std::span<const FolderNode_D> GetNodes () const noexcept { return Nodes; }
	// The folder at exactly this path; kNoFolder: there is none.
	[[nodiscard]] uint32 Find (FStringView Path) const noexcept;
	// The folders in Folder, in order; of kNoFolder the mounts.
	void ForEachChild (uint32 Folder, TFunctionRef<void(uint32 Child)> Visit) const;

private:
	std::vector<FolderNode_D> Nodes;
	TStringMap<uint32> Places;   // by path, into Nodes
	uint64 Revision = 0u;
};


/**
 * The tree of the registry as it is now, made on a worker whenever the registry changed: a frame only takes the last one that
 * is ready. Main thread.
 */
class FRT_CORE_API FolderTreeFeed_T
{
public:
	// Pool: null: the tree is made at once, on the calling thread.
	explicit FolderTreeFeed_T (jobs::CWorkerPool* InPool = nullptr);
	~FolderTreeFeed_T ();
	FolderTreeFeed_T (const FolderTreeFeed_T&) = delete;
	FolderTreeFeed_T& operator= (const FolderTreeFeed_T&) = delete;

	// Every frame. Seconds: now, on a clock of the caller's. Whether the tree is another one now.
	bool Update (const std::shared_ptr<const CRegistryView>& View, double Seconds);
	// Never null; without a node before the first one is ready.
	[[nodiscard]] const std::shared_ptr<const FolderTree_T>& GetTree () const noexcept { return Tree; }
	// Nothing of it runs on the pool after this.
	void ShutDown ();

private:
	struct Job_T;

	jobs::CWorkerPool* Pool = nullptr;
	uint64 CancelGroup = 0u;
	std::shared_ptr<Job_T> Job;
	std::shared_ptr<const FolderTree_T> Tree;
};
}
#endif
