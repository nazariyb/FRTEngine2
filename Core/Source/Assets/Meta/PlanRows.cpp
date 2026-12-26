#include "Assets/Meta/AssetCommandPlanners.h"

#include "Assets/Meta/AssetCommandRunner.h"


#if FRT_WITH_DEV_TOOLS
// The planners of the commands on the rows of a table.
namespace frt::assets
{
namespace
{
// What a planner that is not written yet answers.
bool RefuseAsNotBuilt (const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	SDiagnostic& refusal = Out.Refusals.emplace_back();
	refusal.Message = FString::Format("{}: not built yet", enum_::ToString(Command.Kind));
	return false;
}
}


bool PlanAddRow (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	(void)Context;
	return RefuseAsNotBuilt(Command, Out);
}

bool PlanRenameRow (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	(void)Context;
	return RefuseAsNotBuilt(Command, Out);
}

bool PlanDuplicateRows (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	(void)Context;
	return RefuseAsNotBuilt(Command, Out);
}

bool PlanDeleteRows (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	(void)Context;
	return RefuseAsNotBuilt(Command, Out);
}

bool PlanImportCsv (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	(void)Context;
	return RefuseAsNotBuilt(Command, Out);
}

bool PlanConvertTable (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	(void)Context;
	return RefuseAsNotBuilt(Command, Out);
}
}
#endif
