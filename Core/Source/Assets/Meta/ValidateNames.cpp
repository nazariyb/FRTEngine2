#include <algorithm>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/ValidationImpl.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Registry/TypeNames.h"
#include "Containers/PathGlob.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
namespace
{
constexpr FStringLiteral kNamingKind = "Validation.Naming";


// One Validation.Naming entry: what the assets of a type are called.
struct NamingEntry_D
{
	reflect::TypeId Type = reflect::InvalidTypeId;
	FString PatternText;
	CPathGlob Pattern;
	uint32 Line = 0u;
};


// The entries of one rule file, and where the file stands.
struct NamingFile_D
{
	SRuleFileOrigin Origin;
	std::vector<NamingEntry_D> Entries;
};


// What a listed entry says (SRuleListEntry::Text, a flow map the rules wrote themselves). nullopt for a type that this process
// does not have: a game type whose module is not loaded names no asset it could check either.
[[nodiscard]] std::optional<NamingEntry_D> ReadEntry (const SRuleListEntry& Listed)
{
	reflect::CDataTree tree;
	if (!reflect::ParseYaml(Listed.Text, tree))
	{
		return std::nullopt;
	}
	const std::optional<FStringView> type = tree.GetRoot().FindChild("Type").AsText();
	const std::optional<FStringView> pattern = tree.GetRoot().FindChild("Pattern").AsText();
	if (!type || !pattern)
	{
		return std::nullopt;
	}
	NamingEntry_D entry;
	entry.Type = FindTypeByName(*type, [] (const reflect::STypeInfo& Info) { return IsBoundRecordType(Info.Id); });
	std::optional<CPathGlob> compiled = CPathGlob::Compile(*pattern);
	if (entry.Type == reflect::InvalidTypeId || !compiled)
	{
		return std::nullopt;
	}
	entry.PatternText = *pattern;
	entry.Pattern = std::move(*compiled);
	entry.Line = Listed.Line;
	return entry;
}

// Whether a rule file is one that the assets of a folder follow: its own mount's, the folder files at the folder and above it
// among them, and the engine's own.
[[nodiscard]] bool IsInChain (const SRuleFileOrigin& Origin, FStringView MountName, FStringView Folder)
{
	if (Origin.Level == ERuleFileLevel::Mount)
	{
		return Origin.MountName == MountName || Origin.MountName == "Engine";
	}
	return Folder.StartsWith<ESearchCase::IgnoreCase>(Origin.FolderMountPath)
		&& (Folder.Len() == Origin.FolderMountPath.Len() || Folder[Origin.FolderMountPath.Len()] == '/');
}

// How far down the chain a file stands: the deepest folder first, then the mount's file, then the engine's.
[[nodiscard]] uint32 GetChainRank (const SRuleFileOrigin& Origin, FStringView MountName)
{
	return Origin.Level == ERuleFileLevel::Folder ? Origin.FolderMountPath.Len() + 2u
		: Origin.MountName == MountName ? 1u
		: 0u;
}
}


// NAME002. As with the severities, the deepest rule file of an asset's folder that names the asset's type decides, and in it the
// entries of the nearest type: a project that names its weapons "W_*" does not have to repeat what it says about their base.
// Several entries of one type are alternatives. What is asked is the file's stem; the sub-assets of a file are named by their
// source, not by the project.
void ValidationRun_T::CheckNames ()
{
	if (Options.Rules == nullptr)
	{
		return;
	}
	std::vector<NamingFile_D> files;
	for (const SRuleFileListing& listed : Options.Rules->GetListing().Files)
	{
		NamingFile_D file { listed.Origin, {} };
		for (const SRuleListEntry& entry : listed.Entries)
		{
			std::optional<NamingEntry_D> read =
				entry.Kind == kNamingKind ? ReadEntry(entry) : std::optional<NamingEntry_D>();
			if (read)
			{
				file.Entries.push_back(std::move(*read));
			}
		}
		if (!file.Entries.empty())
		{
			files.push_back(std::move(file));
		}
	}
	if (files.empty())
	{
		return;
	}

	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	std::map<FString, std::vector<const NamingFile_D*>> chains;   // by folder
	View.ForEachFile([&] (uint32 Row)
	{
		SFileData file;
		SAssetData asset;
		if (!View.GetFile(Row, file) || !file.Record.IsValid() || !IsInScope(file.MountPath)
			|| !View.GetRecord(file.Record, asset) || asset.Type == reflect::InvalidTypeId)
		{
			return;
		}
		const SMount* const mount = MountOf(file.MountPath);
		if (mount == nullptr)
		{
			return;
		}
		const FStringView folder = GetMountPathParent(file.MountPath);
		const auto [found, bNew] = chains.try_emplace(FString(folder));
		std::vector<const NamingFile_D*>& chain = found->second;
		if (bNew)
		{
			for (const NamingFile_D& candidate : files)
			{
				if (IsInChain(candidate.Origin, mount->Name, folder))
				{
					chain.push_back(&candidate);
				}
			}
			std::stable_sort(chain.begin(), chain.end(), [mount] (const NamingFile_D* A, const NamingFile_D* B)
			{
				return GetChainRank(A->Origin, mount->Name) > GetChainRank(B->Origin, mount->Name);
			});
		}
		for (const NamingFile_D* const rules : chain)
		{
			reflect::TypeId type = asset.Type;
			for (uint32 depth = 0u; depth < 64u && type != reflect::InvalidTypeId; ++depth)
			{
				FString wanted;
				uint32 line = 0u;
				for (const NamingEntry_D& entry : rules->Entries)
				{
					if (entry.Type != type)
					{
						continue;
					}
					if (entry.Pattern.Matches(asset.Name))
					{
						return;
					}
					line = wanted.IsEmpty() ? entry.Line : line;
					wanted += FString::Format("{}\"{}\"", wanted.IsEmpty() ? "" : " or ", entry.PatternText);
				}
				if (!wanted.IsEmpty())
				{
					Add(ESeverity::Warning, kName002, file.MountPath,
						FString::Format(
							"a {} is called {} here (Validation.Naming, {}:{}), and '{}' is not: rename it",
							GetTypeName(type), wanted, rules->Origin.File, line, ToDisplayText(asset.Name)));
					return;
				}
				const reflect::STypeInfo* const info = types.Get(type);
				type = info != nullptr ? info->Base : reflect::InvalidTypeId;
			}
		}
	});
}
}
