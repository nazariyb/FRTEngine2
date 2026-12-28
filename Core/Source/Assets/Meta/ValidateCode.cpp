#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/ValidationImpl.h"
#include "Assets/Registry/ReferenceCandidates.h"
#include "Assets/Registry/RegistryView.h"


namespace frt::assets
{
/**
 * REF008, REF010 and REF006 of the uses that the options hold. A run limited to paths takes a use when one of them leads to
 * the file it is in (a commit that changes the code) or to the asset it names or once named (one that moves the asset), or
 * when the run takes the whole mount.
 */
void ValidationRun_T::CheckCode ()
{
#if FRT_WITH_DEV_TOOLS
	if (Options.CodeUses == nullptr)
	{
		return;
	}
	ReferenceCandidateLists_T lists;
	ReferenceCandidateFinder_T finder(View, lists);
	for (const CodeUse_D& use : *Options.CodeUses)
	{
		std::optional<SDiagnostic> problem = CheckCodeUse(View, Mounts, use, finder);
		if (!problem.has_value() || !IsInMountScope(problem->Subject))
		{
			continue;
		}
		const std::optional<SAssetData> target = FindCodeTarget(View, use);
		if (IsInPaths(use.File) || IsInPaths(problem->Subject) || (!use.Path.IsEmpty() && IsInPaths(use.Path))
			|| (target.has_value() && IsInPaths(target->MountPath)))
		{
			Own.push_back(std::move(*problem));
		}
	}
#endif
}
}
