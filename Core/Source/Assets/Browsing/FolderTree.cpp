#include "Assets/Browsing/FolderTree.h"

#include <algorithm>
#include <atomic>
#include <unordered_map>
#include <utility>

#include "Assets/Browsing/NameOrder.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"
#include "Unicode/DisplayText.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
namespace
{
// A folder of the view before the tree has its order.
struct Folder_D
{
	SFolderData Data;
	FString Name;
	FString Key;
	uint32 OwnAssetCount = 0u;
	SAssetId Asset;   // one of them
	FString AssetPath;
	std::vector<uint32> Children;   // rows of the view
};
}


FolderTree_T::FolderTree_T (const CRegistryView& View, const FolderTree_T* Previous, double Seconds)
	: Revision(View.GetRevision())
{
	std::unordered_map<uint32, Folder_D> folders;   // by the view's row
	folders.reserve(View.GetFolderCount());
	std::vector<uint32> mounts;
	View.ForEachFolder([&] (uint32 Row)
	{
		Folder_D& folder = folders[Row];
		(void)View.GetFolder(Row, folder.Data);
		const FStringView path = folder.Data.MountPath;
		// A mount shows its slash: it is no folder of that name.
		folder.Name = unicode::ToDisplayText(GetMountPathParent(path).IsEmpty() ? path : GetMountPathLeaf(path));
		folder.Key = MakeDisplayKey(folder.Name);
	});
	for (auto& [row, folder] : folders)
	{
		const auto parent = folders.find(folder.Data.Parent);
		(parent != folders.end() ? parent->second.Children : mounts).push_back(row);
	}
	View.ForEachFile([&] (uint32 Row)
	{
		SFileData file;
		if (!View.GetFile(Row, file) || !View.IsValid(file.Record))
		{
			return;
		}
		const auto folder = folders.find(file.Folder);
		if (folder == folders.end())
		{
			return;
		}
		++folder->second.OwnAssetCount;
		// Of two files with one id the registry finds one: the other says nothing about its folder.
		SAssetData asset;
		if (!folder->second.Asset.IsValid() && View.GetRecord(file.Record, asset) && View.Find(asset.Id) == file.Record)
		{
			folder->second.Asset = asset.Id;
			folder->second.AssetPath = FString(file.MountPath);
		}
	});

	const auto sortFolders = [&folders] (std::vector<uint32>& Rows)
	{
		std::ranges::sort(Rows, [&folders] (uint32 A, uint32 B)
		{
			const Folder_D& a = folders.at(A);
			const Folder_D& b = folders.at(B);
			return a.Key != b.Key ? a.Key < b.Key : a.Data.MountPath < b.Data.MountPath;
		});
	};
	// The project's own mounts are what a user works in: the engine's stands last.
	sortFolders(mounts);
	std::ranges::stable_partition(
		mounts, [&folders] (uint32 Row) { return folders.at(Row).Data.Mount != EngineMountId; });


	struct Step_D
	{
		uint32 Row = 0u;
		uint32 Parent = kNoFolder;
	};


	std::vector<Step_D> stack;
	const auto push = [&stack] (const std::vector<uint32>& Rows, uint32 Parent)
	{
		for (size_t i = Rows.size(); i-- > 0u;)
		{
			stack.push_back({ Rows[i], Parent });
		}
	};
	const bool bFirst = Previous == nullptr || Previous->GetRevision() == 0u;
	push(mounts, kNoFolder);
	Nodes.reserve(folders.size());
	while (!stack.empty())
	{
		const Step_D step = stack.back();
		stack.pop_back();
		Folder_D& folder = folders.at(step.Row);
		const uint32 place = static_cast<uint32>(Nodes.size());
		FolderNode_D& node = Nodes.emplace_back();
		node.Path = FString(folder.Data.MountPath);
		node.Name = std::move(folder.Name);
		node.Parent = step.Parent;
		node.End = place + 1u;
		node.Depth = step.Parent == kNoFolder ? 0u : Nodes[step.Parent].Depth + 1u;
		node.OwnAssetCount = folder.OwnAssetCount;
		node.AssetCount = folder.OwnAssetCount;
		node.bRules = folder.Data.RuleFile != InvalidRow;
		node.Asset = folder.Asset;
		node.AssetPath = std::move(folder.AssetPath);
		if (!bFirst)
		{
			const uint32 before = Previous->Find(node.Path);
			node.Since = before != kNoFolder ? Previous->GetNodes()[before].Since : Seconds;
		}
		Places.emplace(node.Path, place);
		sortFolders(folder.Children);
		push(folder.Children, place);
	}
	// From the last to the first, each has all that is below it before it gives that to its parent.
	for (size_t i = Nodes.size(); i-- > 0u;)
	{
		if (const uint32 parent = Nodes[i].Parent; parent != kNoFolder)
		{
			Nodes[parent].AssetCount += Nodes[i].AssetCount;
			Nodes[parent].End = std::max(Nodes[parent].End, Nodes[i].End);
			if (!Nodes[parent].Asset.IsValid())
			{
				Nodes[parent].Asset = Nodes[i].Asset;
				Nodes[parent].AssetPath = Nodes[i].AssetPath;
			}
		}
	}
}

uint32 FolderTree_T::Find (FStringView Path) const noexcept
{
	const auto place = Places.find(Path);
	return place != Places.end() ? place->second : kNoFolder;
}

void FolderTree_T::ForEachChild (uint32 Folder, TFunctionRef<void(uint32 Child)> Visit) const
{
	const uint32 end = Folder == kNoFolder ? static_cast<uint32>(Nodes.size()) : Nodes[Folder].End;
	for (uint32 child = Folder == kNoFolder ? 0u : Folder + 1u; child < end; child = Nodes[child].End)
	{
		Visit(child);
	}
}


struct FolderTreeFeed_T::Job_T
{
	std::shared_ptr<const FolderTree_T> Tree;   // null: it was dropped before it ran
	uint64 Revision = 0u;
	std::atomic<bool> bFinished = false;   // the worker has let go of it
};


FolderTreeFeed_T::FolderTreeFeed_T (jobs::CWorkerPool* InPool)
	: Pool(InPool)
	, CancelGroup(InPool != nullptr ? InPool->CreateCancelGroup() : jobs::NoCancelGroup)
	, Tree(std::make_shared<const FolderTree_T>())
{}

FolderTreeFeed_T::~FolderTreeFeed_T ()
{
	ShutDown();
}

bool FolderTreeFeed_T::Update (const std::shared_ptr<const CRegistryView>& View, double Seconds)
{
	bool bChanged = false;
	if (Job != nullptr && Job->bFinished.load(std::memory_order_acquire))
	{
		const std::shared_ptr<Job_T> job = std::exchange(Job, nullptr);
		bChanged = job->Tree != nullptr;
		Tree = bChanged ? job->Tree : Tree;
	}
	if (View == nullptr || Job != nullptr || Tree->GetRevision() == View->GetRevision())
	{
		return bChanged;
	}
	if (Pool == nullptr)
	{
		Tree = std::make_shared<const FolderTree_T>(*View, Tree.get(), Seconds);
		return true;
	}


	// Says so when the work is gone, whether it ran or a drain of the pool dropped it.
	struct Finish_T
	{
		std::shared_ptr<Job_T> Job;

		explicit Finish_T (std::shared_ptr<Job_T> InJob)
			: Job(std::move(InJob))
		{}

		Finish_T (Finish_T&& Other) noexcept = default;
		Finish_T& operator= (Finish_T&&) = delete;

		~Finish_T ()
		{
			if (Job != nullptr)
			{
				Job->bFinished.store(true, std::memory_order_release);
			}
		}
	};


	Job = std::make_shared<Job_T>();
	Pool->Submit(
		jobs::EWorkPriority::High, CancelGroup,   // a few milliseconds, and the tree is wrong until then
		[finish = Finish_T(Job), view = View, previous = Tree, Seconds]
	{
		finish.Job->Tree = std::make_shared<const FolderTree_T>(*view, previous.get(), Seconds);
	});
	return bChanged;
}

void FolderTreeFeed_T::ShutDown ()
{
	if (Job != nullptr)
	{
		(void)Pool->Cancel(CancelGroup);
		(void)Pool->PumpUntil([this] { return Job->bFinished.load(std::memory_order_acquire); });
		Job.reset();
	}
}
}
#endif
