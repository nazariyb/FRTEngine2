#pragma once

#include "Assets/AssetRegistry.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryStore.h"
#include "Containers/String.h"


namespace frt::assets
{
/**
 * CAssetRegistry's test seam (a friend, one definition for every test file that includes this): its journal, to break it
 * as a failed write would; a file that keeps changing; a meta that cannot be read; its store and a commit as its own, for
 * records no importer of this build produces (a game type's); an Analyze result queued with its main-thread step.
 */
struct SAssetRegistryTestAccess
{
	static CRegistryJournal* GetJournal (CAssetRegistry& Registry) { return Registry.GetJournal(); }

	static void SetSourceChanged (CAssetRegistry& Registry, FStringView MountPath)
	{
		Registry.SetSourceChangedForTest(FString(MountPath));
	}

	static void SetMetaUnreadable (CAssetRegistry& Registry, FStringView MountPath)
	{
		Registry.SetMetaUnreadableForTest(FString(MountPath));
	}

	static CRegistryStore& GetStore (CAssetRegistry& Registry) { return Registry.GetStoreForTest(); }
	static void Commit (CAssetRegistry& Registry, SRegistryDelta&& Delta) { Registry.CommitForTest(std::move(Delta)); }

	// Delta queued as a worker's Analyze result, with the main-thread step of the TagsPending record at Path (decision 11).
	static void QueueAnalyzed (
		CAssetRegistry& Registry,
		SRegistryDelta&& Delta,
		FStringView Path,
		reflect::TypeId Type,
		reflect::TypeId RowType,
		std::shared_ptr<const reflect::CDataTree> Tree)
	{
		Registry.QueueAnalyzedForTest(std::move(Delta), FString(Path), Type, RowType, std::move(Tree));
	}
};
}
