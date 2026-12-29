#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/ValidationImpl.h"
#include "Assets/Registry/RegistryView.h"


namespace frt::assets
{
/**
 * REF008, REF010 and REF006 of the uses that the options hold. A run limited to paths takes a use when one of them leads to
 * the file it is in (a commit that changes the code) or to the asset it names or once named (one that moves the asset), or
 * when the run takes the whole mount. And the files whose uses nobody knows.
 */
void ValidationRun_T::CheckCode ()
{
#if FRT_WITH_DEV_TOOLS
	if (Options.CodeUses == nullptr)
	{
		return;
	}
	std::vector<std::optional<SDiagnostic>> problems = CheckCodeUses(View, Mounts, *Options.CodeUses);
	for (size_t i = 0u; i < problems.size(); ++i)
	{
		const CodeUse_D& use = (*Options.CodeUses)[i];
		std::optional<SDiagnostic>& problem = problems[i];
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
	for (const FString& file : Options.UnreadCode)
	{
		if (SDiagnostic problem = DescribeUnreadCode(Mounts, file); IsInMountScope(problem.Subject))
		{
			Own.push_back(std::move(problem));
		}
	}
#endif
}
}
