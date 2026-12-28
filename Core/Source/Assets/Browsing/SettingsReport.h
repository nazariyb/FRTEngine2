#pragma once

#include <vector>

#include "CoreTypes.h"
#include "Containers/String.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
class CMountTable;
class CRegistryView;
class CRulesEngine;


// "Compression   BC7   Content/Assets.yml:12 (rule 2)"
struct SettingLine_D
{
	FString Name;
	FString Value;
	FString Source;   // the file that says it, else "default"

	[[nodiscard]] bool operator== (const SettingLine_D&) const = default;
};


// What the engine does with a file, and which file says so: a folder's Assets.yml or the .meta beside it.
struct SettingsReport_D
{
	FString Path;
	FString ExcludedBy;                     // the rule that keeps the file out of the project; there are no Settings then
	std::vector<SettingLine_D> General;     // Importer, Class, Cook, Chunk, Label
	FString SettingsType;                   // "TextureSettings"; empty: its importer has none
	std::vector<SettingLine_D> Settings;    // of its importer
	std::vector<SettingLine_D> RuleFiles;   // the ones that were asked, the nearest first: Name, no Value, the mount as the Source
	std::vector<FString> Notes;
};


/**
 * Reads the file's .meta and the rules of its folders, which are few and small. Rules and Mounts are the registry's, View one
 * of its views. Main thread.
 */
[[nodiscard]] FRT_CORE_API SettingsReport_D ReportSettings (
	const CRegistryView& View,
	const CMountTable& Mounts,
	const CRulesEngine& Rules,
	FStringView MountPath);
}
#endif
