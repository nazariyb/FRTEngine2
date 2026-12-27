#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/ValidationImpl.h"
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
	for (const CodeUse_D& use : *Options.CodeUses)
	{
		std::optional<SDiagnostic> problem = CheckCodeUse(View, Mounts, use);
		if (!problem.has_value() || !IsInMountScope(problem->Subject))
		{
			continue;
		}
		SAssetData target;
		if (const std::optional<SRecordId> record = View.Find(use.Resolved); record.has_value())
		{
			(void)View.GetRecord(*record, target);
		}
		if (IsInPaths(use.File) || IsInPaths(problem->Subject) || (!use.Path.IsEmpty() && IsInPaths(use.Path))
			|| (!target.MountPath.IsEmpty() && IsInPaths(target.MountPath)))
		{
			Own.push_back(std::move(*problem));
		}
	}
#endif
}
}
