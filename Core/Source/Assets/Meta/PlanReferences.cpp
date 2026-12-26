#include "Assets/Meta/AssetCommandPlanners.h"

#include "Assets/Meta/AssetCommandRunner.h"


#if FRT_WITH_DEV_TOOLS
// The planners of the commands that change what refers to what.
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


bool PlanConsolidate (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	(void)Context;
	return RefuseAsNotBuilt(Command, Out);
}

bool PlanReplaceReferences (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	(void)Context;
	return RefuseAsNotBuilt(Command, Out);
}

bool PlanRefreshReferences (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	(void)Context;
	return RefuseAsNotBuilt(Command, Out);
}

bool PlanPruneAliases (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	(void)Context;
	return RefuseAsNotBuilt(Command, Out);
}

bool PlanExtractMaterials (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	(void)Context;
	return RefuseAsNotBuilt(Command, Out);
}

bool PlanConfirmRename (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	(void)Context;
	return RefuseAsNotBuilt(Command, Out);
}
}
#endif
