#pragma once

#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"


/**
 * Every plan of a record (M9c decision 37): which builds a registry record's importer names for it, or why it has none now.
 * The one reconstruction of a record as its importer's Analyze described it, which the build service's plan (MakePlan) and
 * the cooker (GetRecordBuilds) both read, so neither keeps its own: the importer found by the record's importer name and its
 * implementation (FindImporterImplementation), an SAnalyzeResult rebuilt from the registry (type, asset type, flags,
 * sub-entries; the status Analyzed, as GetBuilds always saw it), and GetImporterBuilds over it. With two status rules
 * before it, each for an importer that runs an external tool (GetExternalTool), which only such importers' records meet:
 * - an ImporterUnavailable record (decision 37: its tool is missing on this machine) has no build for its main asset or any
 *   sub-asset: bNoBuild, with IMP010's text (DescribeToolUnavailable) - registered, explained, never built, never dropped;
 *   once the tool is available again and until the record's re-analysis (decision 38) commits, the text says that instead,
 *   or that the file's broken meta, which has no last good copy, blocks that re-analysis until it is fixed (§4.6; the
 *   cross-piece review's unavailable-4; the registry's own test, IsImportBlockedByMeta). `assets status` prints this text
 *   for each such record;
 * - a LabelsPending record that has no sub-entries (decision 30: a first import whose labels wait for the tool's export)
 *   is not planned yet: bNotYet, the plan answers Building, and the build service escalates the record's Translate step -
 *   unless its broken meta blocks the re-analysis its labels wait for (IsImportBlockedByMeta; the XF3 review's Codex 2):
 *   then it fails with a text naming the meta, neither bNoBuild nor bNotYet.
 * A row with no implementation in this build (the build meaning of ImporterUnavailable, decision 36) is bNoBuild with
 * the text it always had. Main thread or any thread that holds View.
 */
namespace frt::assets
{
class CRegistryView;
struct SAssetData;

struct SRecordBuildPlan
{
	const SImporterDesc* Importer = nullptr;     // the record's importer, set whenever it has an implementation in this build
	SAnalyzeResult Analysis;                     // the record as Analyze described it, rebuilt from the registry
	std::vector<SBuildRequest> Builds;           // GetImporterBuilds over Analysis: one per (sub)asset it builds
	// Why there is no build now (GetRecordBuildPlan false): not prefixed with an asset's path, which the caller adds.
	FString Failure;
	bool bNoBuild = false;   // never built here: no implementation in this build, or an ImporterUnavailable record (IMP010)
	bool bNotYet = false;    // not planned yet: a LabelsPending record without sub-entries waits for its labels (Building)
	                         // (not one whose broken meta blocks its re-analysis: that one fails, see the file comment)
};

/**
 * The plan of the asset record Record (a file's record, not a sub-entry) as View holds it, Data its own data (View's
 * GetRecord): true with Out's Importer, Analysis and Builds; false with Out's Failure and bNoBuild or bNotYet set (see the
 * file comment). A (sub)asset's build is the request among Builds whose SubId is its own; none: its importer names no build
 * for it.
 */
[[nodiscard]] FRT_CORE_API bool GetRecordBuildPlan (const CRegistryView& View, SRecordId Record, const SAssetData& Data, SRecordBuildPlan& Out);

/**
 * The plan of the (sub)asset Asset as the build service plans it (MakePlan): GetRecordBuildPlan over the asset record it
 * belongs to (CRegistryView::GetOwner; Asset itself for a file's record). A sub-entry's own record holds neither its file's
 * import status nor the record's sub-entries, so a plan of it would miss an ImporterUnavailable record's IMP010 (log decision
 * 46.2: `assets build` of a query naming only sub-assets of such a .blend). False, with Out's Failure, when Asset belongs to
 * no asset record.
 */
[[nodiscard]] FRT_CORE_API bool GetAssetBuildPlan (const CRegistryView& View, SRecordId Asset, SRecordBuildPlan& Out);
}
