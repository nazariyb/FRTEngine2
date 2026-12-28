#include "Assets/Browsing/SettingsReport.h"

#include <optional>
#include <utility>

#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryView.h"
#include "Platform/FileSystem.h"
#include "Enum.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
namespace
{
// As `FRT.bat assets explain` writes it.
[[nodiscard]] FString DescribeSource (const SProvenance* Source, FStringView Default)
{
	if (Source == nullptr || Source->File.IsEmpty())
	{
		return FString(Default);
	}
	FString text = Source->File;
	if (Source->Line > 0u)
	{
		text.AppendFormat(":{}", Source->Line);
	}
	if (Source->RuleIndex >= 0)
	{
		text.AppendFormat(" (rule {})", Source->RuleIndex + 1);
	}
	return text;
}

[[nodiscard]] const SProvenance* FindSource (const SEffectiveFileSettings& Settings, FStringView Field)
{
	for (const auto& [name, source] : Settings.Provenance)
	{
		if (name == Field)
		{
			return &source;
		}
	}
	return nullptr;
}

// The file's own .meta, which beats every rule; nullopt: it has none, or it cannot be read.
[[nodiscard]] std::optional<SMetaParseResult> ReadMeta (
	const CRegistryView& View,
	const CMountTable& Mounts,
	FStringView MountPath)
{
	SFileData meta;
	const std::optional<uint32> row = View.FindFile(GetMetaPath(MountPath));
	if (!row || !View.GetFile(*row, meta) || meta.Class != EFileClass::Meta)
	{
		return std::nullopt;
	}
	const std::optional<std::filesystem::path> path = Mounts.FromMountPath(meta.MountPath);
	const std::optional<std::vector<uint8>> bytes = path ? platform::ReadFileBytesUncached(*path) : std::nullopt;
	if (!bytes)
	{
		return std::nullopt;
	}
	SMetaParseResult result;
	ParseMeta(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())), result);
	return result.State == EMetaParseState::Ok ? std::optional(std::move(result)) : std::nullopt;
}
}


SettingsReport_D ReportSettings (
	const CRegistryView& View,
	const CMountTable& Mounts,
	const CRulesEngine& Rules,
	FStringView MountPath)
{
	SettingsReport_D report;
	report.Path = FString(MountPath);
	SFileFacts facts;
	SAssetData asset;
	if (const std::optional<SRecordId> record = View.FindByPath(MountPath);
		record && View.GetRecord(View.GetOwner(*record), asset))
	{
		report.Path = FString(asset.MountPath);
		facts.Type = asset.Type;
	}
	const std::optional<SMetaParseResult> meta = ReadMeta(View, Mounts, report.Path);
	facts.Meta = meta ? &meta->Meta : nullptr;

	std::vector<SDiagnostic> problems;   // of the rule files, which the problem list has
	const std::shared_ptr<const SScanScope> scope = Rules.OpenFolderScope(GetMountPathParent(report.Path), problems);
	const SRuleExplanation explanation = Rules.Explain(*scope, report.Path, facts);
	const SEffectiveFileSettings& settings = explanation.Settings;
	if (!explanation.Verdict)
	{
		report.ExcludedBy = explanation.ExcludedBy;
	}
	else
	{
		const bool bClaimed = settings.Importer != nullptr;
		report.General.push_back({
			"Importer", bClaimed ? FString(settings.Importer->Name) : FString("none"),
			DescribeSource(FindSource(settings, "Importer"), bClaimed ? "by extension" : "no importer claims it")
		});
		report.General.push_back({ "Class", FString(enum_::ToString(settings.Class)), {} });
		report.General.push_back({
			"Cook", FString(enum_::ToString(settings.CookRule)), DescribeSource(FindSource(settings, "Cook"), "default")
		});
		report.General.push_back({
			"Chunk", FString::Format("{}", settings.Chunk), DescribeSource(FindSource(settings, "Chunk"), "default")
		});
		for (const std::vector<FString>* const labels : { &settings.RuleLabels, &settings.AuthoredLabels })
		{
			for (const FString& label : *labels)
			{
				report.General.push_back({
					"Label", label, DescribeSource(FindSource(settings, FString("Labels.") + label), "")
				});
			}
		}
		if (settings.Settings.Table != nullptr)
		{
			report.SettingsType = FString(settings.Settings.Table->Name);
			for (const SSettingValue& value : settings.Settings.Values)
			{
				report.Settings.push_back({
					FString(settings.Settings.Table->Fields[value.Field].Name), value.Text,
					DescribeSource(&value.Source, "default")
				});
			}
		}
	}
	for (const SRuleChainEntry& entry : explanation.Chain)
	{
		report.RuleFiles.push_back({ entry.Origin.File, {}, entry.Origin.MountName });
	}
	report.Notes = explanation.Notes;
	return report;
}
}
#endif
