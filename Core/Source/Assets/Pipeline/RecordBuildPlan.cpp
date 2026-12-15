#include "Assets/Pipeline/RecordBuildPlan.h"

#include <utility>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Tools/ExternalTools.h"
#include "Diagnostics/Diagnostics.h"


namespace frt::assets
{
bool GetRecordBuildPlan (const CRegistryView& View, SRecordId Record, const SAssetData& Data, SRecordBuildPlan& Out)
{
	Out = SRecordBuildPlan {};
	const FStringView importerName = View.GetImporterName(Record);
	const SImporterDesc* const importer = FindImporter(importerName);
	if (importer == nullptr || FindImporterImplementation(*importer) == nullptr)
	{
		Out.Failure = FString::Format("its importer '{}' is not available in this build, so it is never built", importerName);
		Out.bNoBuild = true;
		return false;
	}
	Out.Importer = importer;

	// The status rules (decisions 30 and 37) of an importer that runs an external tool: no other importer's record is ever
	// ImporterUnavailable with an implementation, nor LabelsPending.
	if (const FStringView tool = GetExternalTool(*importer); !tool.IsEmpty())
	{
		if (Record.Value < GetTables(View).Assets.ImportStatus.Size()
			&& GetTables(View).Assets.ImportStatus[Record.Value] == EImportStatus::ImporterUnavailable)
		{
			// The record says what Analyze found. A tool available again (a Reconfigure, a later start) has its re-analysis on
			// its way (decision 38); until it commits, the record still has no build, and its text says why - never empty.
			const SToolStatus status = CExternalTools::Get().GetStatus(tool);
			const FString why = status.bAvailable
				? FString::Format("analyzed while {} was unavailable; {} is available now, and the record waits for its re-analysis", tool, tool)
				: DescribeToolUnavailable(status);
			Out.Failure = FString::Format("{}: {}", FormatDiagnosticCode(Imp010), why);
			Out.bNoBuild = true;
			return false;
		}
		bool bHasSubEntries = false;
		View.ForEachSubEntry(Record, [&bHasSubEntries] (SRecordId /*Sub*/) { bHasSubEntries = true; });
		if (HasAnyFlags(Data.Flags, ERecordFlags::LabelsPending) && !bHasSubEntries)
		{
			Out.Failure = FString::Format("its labels are pending: {} waits for its {} export", Data.MountPath, tool);
			Out.bNotYet = true;
			return false;
		}
	}

	// The importer's builds, over its record as Analyze described it.
	Out.Analysis.Type = Data.Type;
	Out.Analysis.AssetType = Data.AssetType;
	Out.Analysis.Status = EImportStatus::Analyzed;
	Out.Analysis.Flags = Data.Flags;
	View.ForEachSubEntry(Record, [&] (SRecordId Sub)
	{
		SAssetData sub;
		if (View.GetRecord(Sub, sub))
		{
			SSubEntryDecl decl;
			decl.Label = sub.Name;
			decl.SubId = sub.Id.SubId;
			decl.Type = sub.Type;
			decl.Flags = sub.Flags;
			Out.Analysis.SubEntries.push_back(std::move(decl));
		}
	});
	GetImporterBuilds(*importer, Out.Analysis, Out.Builds);
	return true;
}
}
