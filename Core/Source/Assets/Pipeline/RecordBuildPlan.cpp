#include "Assets/Pipeline/RecordBuildPlan.h"

#include <optional>
#include <utility>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Tools/ExternalTools.h"
#include "Diagnostics/Diagnostics.h"


namespace frt::assets
{
namespace
{
/**
 * Whether the meta of the file at MountPath blocks its record's import (§4.6; the registry's conversion, AssetRegistry.cpp's
 * "import blocked" branch): a Broken meta of a record whose GUID a meta gave it, with no last good copy to take its values
 * from (the view's METAS copy of that GUID, written from this file's meta: ReadLastGoodMeta's). Such a file is analyzed
 * again only once its meta is fixed, whatever its stamp says.
 */
[[nodiscard]] bool IsImportBlockedByMeta (const CRegistryView& View, FStringView MountPath)
{
	const std::optional<SStoredFile> stored = FindStoredFile(View, MountPath);
	if (!stored || stored->MetaState != EMetaState::Broken || !HasMetaGivenGuid(*stored, MountPath))
	{
		return false;
	}
	const std::optional<SMetaCopyView> copy = View.FindMetaCopy(stored->Guid);
	return !copy || copy->SourcePath != MountPath;
}
}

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
			// its way (decision 38); until it commits, the record still has no build, and its text says why - never empty. A
			// broken meta with no last good copy blocks that re-analysis until the meta is fixed (the cross-piece review's
			// unavailable-4), so the text names the meta instead of promising a re-analysis that never comes.
			const SToolStatus status = CExternalTools::Get().GetStatus(tool);
			FString why;
			if (!status.bAvailable)
			{
				why = DescribeToolUnavailable(status);
			}
			else if (IsImportBlockedByMeta(View, Data.MountPath))
			{
				why = FString::Format("analyzed while {} was unavailable; {} is available now, but its meta {}.meta is broken and has no last "
					"good copy, which blocks its re-analysis until the meta is fixed", tool, tool, Data.MountPath);
			}
			else
			{
				why = FString::Format("analyzed while {} was unavailable; {} is available now, and the record waits for its re-analysis", tool, tool);
			}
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

bool GetAssetBuildPlan (const CRegistryView& View, SRecordId Asset, SRecordBuildPlan& Out)
{
	// The asset record the (sub)asset belongs to, as MakePlan resolves it (BuildService.cpp): its file's status and its
	// sub-entries are that record's.
	const SRecordId owner = View.GetOwner(Asset);
	SAssetData data;
	if (!View.GetRecord(owner, data))
	{
		Out = SRecordBuildPlan {};
		Out.Failure = FString("it belongs to no asset record");
		return false;
	}
	return GetRecordBuildPlan(View, owner, data, Out);
}
}
