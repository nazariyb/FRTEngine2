#include "Assets/Browsing/BrowserActions.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "Assets/Browsing/NameOrder.h"
#include "Assets/Browsing/PickerQuery.h"
#include "Assets/Discovery/BuiltinExcludes.h"
#include "Assets/Discovery/MountScanner.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/CodeUseScan.h"
#include "Assets/Pipeline/Importers/DocumentImporter.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Containers/StringMap.h"
#include "Reflect/DataTree.h"
#include "Reflect/TypeRegistry.h"
#include "Unicode/DisplayText.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
namespace
{
constexpr FStringLiteral kRowsInFile = "rows are edited in the file for now";
constexpr FStringLiteral kChooseFolder = "choose a folder first";
constexpr FStringLiteral kIsMount = "a mount";
constexpr FStringLiteral kIsTouched = "a command is at work on it";
constexpr FStringLiteral kMaterialLabel = "material:";
constexpr FStringLiteral kMetaExtension = ".meta";

// A material that a model's source has, by its name or, without one, by its number ("material:#3"). The one that the engine
// puts in the place of a missing one is in no source, and becomes no file.
[[nodiscard]] bool IsMaterialOfSource (FStringView Label)
{
	return Label.StartsWith(kMaterialLabel) && Label != DefaultMaterialLabel.View();
}

// "3 assets", "1 folder and 2 assets", and one thing by its name.
[[nodiscard]] FString CountThings (uint32 Folders, uint32 Assets, FStringView Only)
{
	if (Folders + Assets == 1u)
	{
		return unicode::ToDisplayText(Only);
	}
	const FString folders = FString::Format("{} folder{}", Folders, Folders == 1u ? "" : "s");
	const FString assets = FString::Format("{} asset{}", Assets, Assets == 1u ? "" : "s");
	return Folders == 0u ? assets : Assets == 0u ? folders : FString::Format("{} and {}", folders, assets);
}

[[nodiscard]] FString DescribeReadOnly (const BrowserFacts_H& Facts, FStringView MountPath)
{
	const FStringView name = GetMountNameOf(MountPath);
	const bool bHint = name == "Engine" && !Facts.EngineHint.IsEmpty();
	const FString why = Facts.WhyReadOnly ? Facts.WhyReadOnly(name) : FString();
	return FString::Format(
		"/{} is read-only{}{}{}{}", unicode::ToDisplayText(name), why.IsEmpty() ? "" : ": ", why, bHint ? ". " : "",
		bHint ? Facts.EngineHint : "");
}

// The file of an asset that is found as Alias:Name; empty: there is none, or Alias is.
[[nodiscard]] FString FindNamesake (const CRegistryView& View, FStringView Alias, FStringView Name)
{
	const SRegistryTables& tables = GetTables(View);
	uint32 row = InvalidRow;
	return !Alias.IsEmpty() && FindPrimaryRows(tables, Alias, Name, row) != 0u
		? FString(tables.Paths.Get(tables.Files.Path[tables.Assets.File[row]]))
		: FString();
}

[[nodiscard]] bool HasFailed (const BrowserFacts_H& Facts, const SAssetId& Asset)
{
	return Facts.FindBuild && Facts.FindBuild(Asset).Status != EBuildStatus::Ok;
}


// Which of many assets have a build. One answer costs a whole plan of the build, and is the same for all of a kind.
class KnownBuilds_T
{
public:
	explicit KnownBuilds_T (const BrowserFacts_H& InFacts)
		: Facts(InFacts)
	{}

	// Path: of the file that Asset is or is in.
	[[nodiscard]] bool Has (const SAssetId& Asset, reflect::TypeId Type, FStringView Path)
	{
		const FStringView name = GetMountPathLeaf(Path);
		const uint32 dot = name.FindLast('.');
		const FString extension(dot != FStringView::NotFound ? name.RightChop(dot) : FStringView());
		const auto [known, bNew] = Kinds.try_emplace({ Type, extension }, false);
		if (bNew && Facts.HasBuild)
		{
			known->second = Facts.HasBuild(Asset);
		}
		return known->second;
	}

	[[nodiscard]] bool Has (const SAssetId& Asset)
	{
		const std::optional<SRecordId> record = Facts.View.Find(Asset);
		SAssetData data;
		SAssetData file;
		return record && Facts.View.GetRecord(*record, data) && Facts.View.GetRecord(Facts.View.GetOwner(*record), file)
			&& Has(Asset, data.Type, file.MountPath);
	}

private:
	const BrowserFacts_H& Facts;
	std::map<std::pair<reflect::TypeId, FString>, bool> Kinds;
};


[[nodiscard]] MountId FindMountOf (const CRegistryView& View, FStringView MountPath)
{
	const std::optional<SMountInfo> mount = View.FindMount(GetMountNameOf(MountPath));
	return mount ? mount->Id : InvalidMountId;
}

[[nodiscard]] std::optional<uint32> FindOwnerRoot (const BrowserFacts_H& Facts, FStringView MountPath)
{
	return Facts.FindOwnerRoot ? Facts.FindOwnerRoot(FindMountOf(Facts.View, MountPath)) : 0u;
}

// Nothing is there that the file at MountPath could be taken for.
[[nodiscard]] bool IsFree (const CRegistryView& View, FStringView MountPath)
{
	return !View.FindFile(MountPath) && !View.FindFolder(MountPath);
}

[[nodiscard]] AssetCommandItem_D MakeItem (const SelectionEntry_D& Entry)
{
	AssetCommandItem_D item;
	item.Asset = Entry.Asset;
	item.From = Entry.Asset.IsValid() ? FString() : Entry.Path;
	return item;
}


// The files among Entries. A part or a row whose own file is one of them goes where the file goes: what is done to files has
// nothing to do for it.
class SelectedFiles_T
{
public:
	explicit SelectedFiles_T (std::span<const SelectionEntry_D> Entries)
	{
		if (std::ranges::none_of(Entries, &SelectedFiles_T::IsInFile))
		{
			return;
		}
		for (const SelectionEntry_D& entry : Entries)
		{
			if (entry.Asset.IsValid() && entry.Asset.IsMainAsset())
			{
				Files.insert(entry.Asset.Guid);
			}
		}
	}

	[[nodiscard]] bool HasFileOf (const SelectionEntry_D& Entry) const
	{
		return IsInFile(Entry) && Files.contains(Entry.Asset.Guid);
	}

private:
	[[nodiscard]] static bool IsInFile (const SelectionEntry_D& Entry) noexcept
	{
		return Entry.Asset.IsValid() && !Entry.Asset.IsMainAsset();
	}

	std::set<SGuid> Files;
};


// The name of an imported file, which came from the disk.
[[nodiscard]] FString GetFileName (const std::filesystem::path& File)
{
	return FString::FromPath(File.filename(), EPathStyle::Generic);
}
}


BrowserTargets_D MakeBrowserTargets (
	const BrowserFacts_H& Facts,
	std::span<const SelectionEntry_D> Entries,
	const SelectionEntry_D* Focused)
{
	const CRegistryView& view = Facts.View;
	BrowserTargets_D targets;
	targets.Entries.reserve(Entries.size());
	const auto note = [] (FString& Reason, auto&& Make)
	{
		if (Reason.IsEmpty())
		{
			Reason = Make();
		}
	};
	// A selection is mostly of one mount, and the answer for it costs a look at the repairs.
	std::unordered_map<MountId, bool> writable;
	const auto noteMount = [&] (FStringView MountPath, MountId Mount)
	{
		const auto [known, bNew] = writable.try_emplace(Mount, true);
		if (bNew && Facts.FindOwnerRoot)
		{
			known->second = Facts.FindOwnerRoot(Mount).has_value();
		}
		if (!known->second)
		{
			note(targets.ReadOnly, [&] { return DescribeReadOnly(Facts, MountPath); });
		}
	};
	KnownBuilds_T builds(Facts);
	const SelectedFiles_T files(Entries);

	for (const SelectionEntry_D& selected : Entries)
	{
		const SelectionEntry_D entry = WithoutField(selected);
		// The first one stands in until the focused one comes, which may be none of them.
		const bool bFocus = targets.Entries.empty() || (Focused != nullptr && entry == WithoutField(*Focused));
		FString path;
		if (!entry.Asset.IsValid())
		{
			SFolderData folder;
			const std::optional<uint32> row = view.FindFolder(entry.Path);
			if (!row || !view.GetFolder(*row, folder))
			{
				continue;
			}
			path = entry.Path;
			++targets.FolderCount;
			noteMount(path, folder.Mount);
			if (GetMountPathParent(path).IsEmpty())
			{
				note(targets.Fixed, [] { return FString(kIsMount); });
			}
			if (bFocus)
			{
				targets.FocusedRecord = {};
				targets.FocusedFile = {};
				targets.bModel = targets.bTable = targets.bCsv = false;
			}
		}
		else
		{
			const std::optional<SRecordId> record = view.Find(entry.Asset);
			SAssetData data;
			if (!record || !view.GetRecord(*record, data))
			{
				continue;
			}
			const SRecordId owner = view.GetOwner(*record);
			SAssetData file;
			if (!record->IsSubEntry() || !view.GetRecord(owner, file))
			{
				file = data;
			}
			path = file.MountPath;
			noteMount(path, FindMountOf(view, path));
			const bool bHasBuild = (!targets.bBuilds || !targets.bFailed) && builds.Has(entry.Asset, data.Type, path);
			targets.bBuilds |= bHasBuild;
			targets.bFailed = targets.bFailed || (bHasBuild && HasFailed(Facts, entry.Asset));
			const reflect::SCoreTypeIds& core = reflect::core_types::Get();
			targets.ModelCount += file.Type == core.Model ? 1u : 0u;
			if (!record->IsSubEntry())
			{
				++targets.FileCount;
				note(targets.NoPin, [&] { return ExplainNoPin(view, entry.Asset); });
				if (data.Type == core.Model)
				{
					view.ForEachSubEntry(*record, [&] (SRecordId Part)
					{
						SAssetData part;
						const bool bMaterial = view.GetRecord(Part, part) && IsMaterialOfSource(part.Name);
						targets.MaterialPartCount += bMaterial ? 1u : 0u;
					});
				}
			}
			else if (file.Type == core.DataTable)
			{
				++targets.RowCount;
				if (!files.HasFileOf(entry))
				{
					note(targets.Row, [] { return FString(kRowsInFile); });
				}
			}
			else
			{
				++targets.PartCount;
				targets.MaterialPartCount += IsMaterialOfSource(data.Name) ? 1u : 0u;
				if (!files.HasFileOf(entry))
				{
					note(
						targets.Fixed,
						[&] { return FString::Format("part of {}", unicode::ToDisplayText(GetMountPathLeaf(path))); });
				}
			}
			if (bFocus)
			{
				targets.FocusedRecord = *record;
				targets.FocusedFile = file.Id;
				targets.bModel = file.Type == core.Model;
				targets.bTable = !record->IsSubEntry() && file.Type == core.DataTable;
				targets.bCsv = file.Type == core.DataTable && path.View().EndsWith<ESearchCase::IgnoreCase>(".csv");
			}
		}
		if (Facts.IsTouched && targets.Touched.IsEmpty() && Facts.IsTouched(entry.Asset, path))
		{
			targets.Touched = FString(kIsTouched);
		}
		if (bFocus)
		{
			targets.Focused = entry;
			targets.FocusedPath = path;
		}
		targets.Entries.push_back(entry);
	}
	return targets;
}

BrowserVerdict_D JudgeBrowserAction (
	const BrowserFacts_H& Facts,
	const BrowserTargets_D& Targets,
	BrowserAction_E Action)
{
	if (Targets.Entries.empty())
	{
		return {};
	}
	const bool bFolders = Targets.FolderCount == Targets.Entries.size();
	const bool bFolder = !Targets.Focused.Asset.IsValid();
	const bool bAssets = Targets.FolderCount == 0u;
	const bool bFiles = Targets.FileCount == Targets.Entries.size();
	const bool bSingle = Targets.Entries.size() == 1u;
	const auto shownIf = [] (bool bShown, std::initializer_list<FStringView> Refusals = {})
	{
		BrowserVerdict_D verdict { bShown, {} };
		for (const FStringView refusal : Refusals)
		{
			if (bShown && verdict.Refusal.IsEmpty())
			{
				verdict.Refusal = FString(refusal);
			}
		}
		return verdict;
	};
	const FStringView single = bSingle ? "" : "one at a time";
	const bool bBuilds = bAssets && Targets.RowCount == 0u && Targets.bBuilds;
	switch (Action)
	{
		case BrowserAction_E::Open:
		{
			const bool bCanOpen = bFolder || Targets.bTable || kbImportSettings || !Facts.IsInspectable
				|| Facts.IsInspectable(Targets.FocusedRecord);
			return shownIf(true, { bCanOpen ? "" : "its settings are in its .meta file for now" });
		}
		case BrowserAction_E::Create:
		case BrowserAction_E::Import:
		case BrowserAction_E::NewFolder: return shownIf(bFolders && bSingle, { Targets.ReadOnly, Targets.Touched });
		case BrowserAction_E::Rename:
			return shownIf(
				true,
				{
					single, kbRowCommands ? "" : Targets.Row.View(), Targets.Fixed, Targets.ReadOnly, Targets.Touched
				});
		case BrowserAction_E::Duplicate:
		case BrowserAction_E::Delete:
			return shownIf(
				true, { kbRowCommands ? "" : Targets.Row.View(), Targets.Fixed, Targets.ReadOnly, Targets.Touched });
		case BrowserAction_E::EditSource: return shownIf(bAssets, { single, Targets.ReadOnly, Targets.Touched });
		case BrowserAction_E::OpenFolderRules:
		{
			// One that is there can be read where nothing can be written.
			SFolderData folder;
			const std::optional<uint32> row = bFolder ? Facts.View.FindFolder(Targets.FocusedPath) : std::nullopt;
			const bool bThere = row && Facts.View.GetFolder(*row, folder) && folder.RuleFile != InvalidRow;
			return shownIf(
				bFolders && bSingle, { bThere ? "" : Targets.ReadOnly.View(), bThere ? "" : Targets.Touched.View() });
		}
		case BrowserAction_E::ShowInExplorer: return shownIf(true, { single });
		case BrowserAction_E::ExpandAll: return shownIf(bFolders && bSingle);
		case BrowserAction_E::CopyReference: return shownIf(bAssets);
		case BrowserAction_E::CopyCppReference: return shownIf(bFiles, { Targets.NoPin });
		case BrowserAction_E::CopyCppPath: return shownIf(bFiles);
		case BrowserAction_E::FindReferences: return shownIf(!bFolder && bSingle);
		case BrowserAction_E::ShowInReferenceViewer: return shownIf(!bFolder && bSingle && Facts.bReferenceViewer);
		case BrowserAction_E::ReplaceReferences: return shownIf(!bFolder && bSingle, { Targets.Touched });
		case BrowserAction_E::RefreshReferences:
			return shownIf(Targets.PartCount == 0u && Targets.RowCount == 0u, { Targets.ReadOnly, Targets.Touched });
		case BrowserAction_E::Rebuild: return shownIf(bBuilds, { Targets.Touched });
		case BrowserAction_E::RetryBuild: return shownIf(bBuilds && Targets.bFailed, { Targets.Touched });
		case BrowserAction_E::RebuildEveryTime:
			return shownIf(bBuilds && bFiles, { Targets.ReadOnly, Targets.Touched });
		case BrowserAction_E::ExplainSettings: return shownIf(!bFolder && bSingle && Targets.RowCount == 0u);
		case BrowserAction_E::ExtractMaterials:
			return shownIf(
				Targets.ModelCount == Targets.Entries.size(),
				{ Targets.MaterialPartCount > 0u ? "" : "it has no materials", Targets.ReadOnly, Targets.Touched });
		case BrowserAction_E::EditInSpreadsheet:
			return shownIf(Targets.bCsv && Targets.bTable && bSingle, { Targets.ReadOnly, Targets.Touched });
		case BrowserAction_E::ConfirmRename:
			return shownIf(
				(Targets.bModel || (Targets.bCsv && Targets.bTable)) && bSingle, { Targets.ReadOnly, Targets.Touched });
		case BrowserAction_E::Count: break;
	}
	return {};
}

FString RefuseBrowserFolder (const BrowserFacts_H& Facts, FStringView Folder)
{
	if (Folder.IsEmpty() || !Facts.View.FindFolder(Folder))
	{
		return FString(kChooseFolder);
	}
	if (!FindOwnerRoot(Facts, Folder))
	{
		return DescribeReadOnly(Facts, Folder);
	}
	return Facts.IsTouched && Facts.IsTouched({}, Folder) ? FString(kIsTouched) : FString();
}

std::optional<SAssetCommand> MakeBrowserCommand (
	const BrowserFacts_H& Facts,
	const BrowserTargets_D& Targets,
	BrowserAction_E Action)
{
	if (!JudgeBrowserAction(Facts, Targets, Action).CanRun())
	{
		return std::nullopt;
	}
	SAssetCommand command;
	const auto forAll = [&] (AssetCommandKind_E Kind)
	{
		const SelectedFiles_T files(Targets.Entries);
		command.Kind = Kind;
		for (const SelectionEntry_D& entry : Targets.Entries)
		{
			if (!files.HasFileOf(entry))
			{
				command.Items.push_back(MakeItem(entry));
			}
		}
	};
	// Of several, those that it is about.
	const auto forBuilds = [&] (AssetCommandKind_E Kind, bool bOnlyFailed)
	{
		KnownBuilds_T builds(Facts);
		command.Kind = Kind;
		for (const SelectionEntry_D& entry : Targets.Entries)
		{
			if ((!bOnlyFailed || HasFailed(Facts, entry.Asset)) && builds.Has(entry.Asset))
			{
				command.Items.push_back(MakeItem(entry));
			}
		}
	};
	const auto forFocused = [&] (AssetCommandKind_E Kind, const SAssetId& Asset)
	{
		command.Kind = Kind;
		command.Items.emplace_back().Asset = Asset;
	};
	switch (Action)
	{
		case BrowserAction_E::Duplicate: forAll(AssetCommandKind_E::Duplicate); break;
		case BrowserAction_E::Delete: forAll(AssetCommandKind_E::Delete); break;
		case BrowserAction_E::RefreshReferences: forAll(AssetCommandKind_E::RefreshReferences); break;
		case BrowserAction_E::Rebuild: forBuilds(AssetCommandKind_E::Rebuild, false); break;
		case BrowserAction_E::RetryBuild: forBuilds(AssetCommandKind_E::RetryBuild, true); break;
		case BrowserAction_E::EditSource:
		case BrowserAction_E::EditInSpreadsheet: forFocused(AssetCommandKind_E::EditSource, Targets.FocusedFile); break;
		case BrowserAction_E::ReplaceReferences:
			forFocused(AssetCommandKind_E::ReplaceReferences, Targets.Focused.Asset);
			break;
		case BrowserAction_E::ConfirmRename: forFocused(AssetCommandKind_E::ConfirmRename, Targets.FocusedFile); break;
		case BrowserAction_E::RebuildEveryTime:
		{
			// One that no build had yet: whatever is cached is of another key.
			reflect::CDataTreeBuilder builder;
			(void)builder.Scalar(SGuid::NewRandom().ToString(), reflect::EScalarStyle::Plain, 1u, 1u);
			forBuilds(AssetCommandKind_E::SetMeta, false);
			command.Edit.FieldPath = "RebuildNonce";
			(void)builder.Finish(command.Edit.Value);
			break;
		}
		case BrowserAction_E::ExtractMaterials:
			command.Kind = AssetCommandKind_E::ExtractMaterials;
			for (const SelectionEntry_D& entry : Targets.Entries)
			{
				const auto add = [&] (SRecordId Record)
				{
					SAssetData part;
					if (Facts.View.GetRecord(Record, part) && IsMaterialOfSource(part.Name))
					{
						command.Items.emplace_back().Asset = part.Id;
					}
				};
				if (const std::optional<SRecordId> record = Facts.View.Find(entry.Asset))
				{
					record->IsSubEntry() ? add(*record) : Facts.View.ForEachSubEntry(*record, add);
				}
			}
			break;
		default: return std::nullopt;
	}
	return command;
}


// ---------------- Names ----------------

BrowserName_D SplitBrowserName (FStringView MountPath, bool bFolder)
{
	const FStringView leaf = GetMountPathLeaf(MountPath);
	uint32 dot = leaf.Len();
	while (!bFolder && dot > 0u && leaf[dot - 1u] != '.')
	{
		--dot;
	}
	// A name of an extension alone is a name.
	return bFolder || dot <= 1u
		? BrowserName_D { FString(leaf), {} }
		: BrowserName_D { FString(leaf.Left(dot - 1u)), FString(leaf.RightChop(dot - 1u)) };
}

FString FindNameAlias (const CRegistryView& View, SRecordId Record)
{
	SAssetData data;
	return !Record.IsSubEntry() && View.GetRecord(Record, data)
			&& GetPrimaryName(View, Record) == GetAssetStem(GetMountPathLeaf(data.MountPath))
		? FString(GetPrimaryAlias(data.AssetType, data.Type))
		: FString();
}

FString FindNameAlias (FStringView DocumentType, FStringView RowType)
{
	const SDocumentRoute route = RouteDocument(DocumentType, RowType);
	return FString(GetPrimaryAlias(route.AssetType, route.Type));
}

FString RefuseBrowserName (
	const CRegistryView& View,
	FStringView Folder,
	FStringView Name,
	FStringView From,
	bool bFolder,
	FStringView Alias)
{
	const FString name = unicode::ToDisplayText(Name);
	const BrowserName_D parts = SplitBrowserName(Name, bFolder);
	const bool bExtensionAlone = !bFolder && Name.StartsWith('.') && Name.Mid(1u).SplitFirst('.').Right.IsEmpty();
	if (bExtensionAlone || parts.Stem.View().TrimStartAndEnd().IsEmpty())
	{
		return "it needs a name";
	}
	if (const FStringView reason = GetNonPortableNameReason(Name); !reason.IsEmpty())
	{
		return FString(reason);
	}
	if (parts.Stem.View().StartsWith(' ') || parts.Stem.View().EndsWith(' '))
	{
		return "a space at an end is not seen";
	}
	if (Name.StartsWith('.'))
	{
		return "a name with a dot in front is not read";
	}
	if (!bFolder && Name.EndsWith<ESearchCase::IgnoreCase>(kMetaExtension))
	{
		return "a .meta file belongs to an asset";
	}
	if (!bFolder && From.IsEmpty() && IsRuleFileName(Name))
	{
		return "that is the name of a folder's rules";
	}
	const FString path = MakeChildMountPath(Folder, Name);
	if (path == From)
	{
		return {};
	}
	const uint32 length = path.Len() - GetMountNameOf(path).Len() - 2u;   // "/Project/" is not a part of it
	if (length > PortablePathMaxBytes)
	{
		return FString::Format("the path has {} bytes, and at most {} are portable", length, PortablePathMaxBytes);
	}
	if (string_impl::EqualsPath(path, From))
	{
		return bFolder ? "rename the folder to another name first, then to this one" : "";
	}
	if (!IsFree(View, path))
	{
		return FString::Format("there is a {} already", name);
	}
	const FString other = FindNamesake(View, Alias, GetAssetStem(Name));   // "Rifle" of Rifle.v2.frt
	return other.IsEmpty() || other == From
		? FString()
		: FString::Format("{} has that name already", unicode::ToDisplayText(other));
}

FString FindFreeName (
	const CRegistryView& View,
	FStringView Folder,
	FStringView Stem,
	FStringView Extension,
	FStringView Alias)
{
	const FString whole = FString::Format("{}{}", Stem, Extension);
	// The number changes the name by which a file's asset is found, which ends at the first dot. A folder has none.
	const FStringView stem = Extension.IsEmpty() ? whole.View() : GetAssetStem(whole);
	const FStringView rest = whole.View().RightChop(stem.Len());
	FString name = whole;
	for (uint32 i = 1u;
		!IsFree(View, MakeChildMountPath(Folder, name)) || !FindNamesake(View, Alias, GetAssetStem(name)).IsEmpty();
		++i)
	{
		name = FString::Format("{}_{}{}", stem, i, rest);
	}
	return name;
}

std::optional<SAssetCommand> MakeRenameCommand (
	const CRegistryView& View,
	const SelectionEntry_D& Entry,
	FStringView Name)
{
	const bool bFolder = !Entry.Asset.IsValid();
	FString from = Entry.Path;
	FString alias;
	if (!bFolder)
	{
		const std::optional<SRecordId> record = View.Find(Entry.Asset);
		SAssetData data;
		if (!record || record->IsSubEntry() || !View.GetRecord(*record, data))
		{
			return std::nullopt;
		}
		from = data.MountPath;
		alias = FindNameAlias(View, *record);
	}
	const FString folder(GetMountPathParent(from));
	FString to = MakeChildMountPath(folder, Name);
	if (folder.IsEmpty() || to == from || !RefuseBrowserName(View, folder, Name, from, bFolder, alias).IsEmpty())
	{
		return std::nullopt;
	}
	SAssetCommand command;
	command.Kind = AssetCommandKind_E::Move;
	command.Items.push_back(MakeItem(Entry));
	command.Items.back().To = std::move(to);
	return command;
}


// ---------------- What is created ----------------

std::span<const CreateKind_D> GetCreateKinds ()
{
	static constexpr CreateKind_D kKinds[] = {
		{ "Material", "frt.Material", "M_New" },
		{ "Data asset...", "", "New", true },
		{ "Data table...", "frt.DataTable", "NewTable", false, true },
		{ "Input action", "frt.InputAction", "IA_New" },
		{ "Input action map", "frt.InputActionMap", "IM_New" },
	};
	return kKinds;
}

std::vector<FString> FindCreatableTypes (bool bRow)
{
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const reflect::ETypeRole role = bRow ? reflect::ETypeRole::TableRow : reflect::ETypeRole::DataAsset;
	std::vector<FString> names;
	for (reflect::TypeId type = 0u; type < types.GetCount(); ++type)
	{
		// The type of a game module that is not loaded is not bound.
		if (const reflect::STypeInfo* const info = types.Get(type);
			info != nullptr && info->Role == role && IsBoundRecordType(type))
		{
			names.emplace_back(info->Name);
		}
	}
	// What has an entry of its own in the menu is not offered a second time.
	std::erase_if(names, [] (const FString& Name)
	{
		return std::ranges::any_of(
			GetCreateKinds(), [&Name] (const CreateKind_D& Kind) { return Kind.DocumentType == Name; });
	});
	std::ranges::sort(names, {}, [] (const FString& Name) { return MakeDisplayKey(GetShortTypeName(Name)); });
	return names;
}

SAssetCommand MakeCreateCommand (FStringView MountPath, FStringView DocumentType, FStringView RowType)
{
	SAssetCommand command;
	command.Kind = AssetCommandKind_E::Create;
	command.Items.emplace_back().To = FString(MountPath);
	command.Options.DocumentType = FString(DocumentType);
	command.Options.RowType = FString(RowType);
	return command;
}


// ---------------- What is dragged ----------------

BrowserDrop_D JudgeBrowserDrop (
	const BrowserFacts_H& Facts,
	std::span<const SelectionEntry_D> Dragged,
	FStringView Folder,
	bool bDuplicate)
{
	const CRegistryView& view = Facts.View;
	const auto refuse = [] (FString Refusal) { return BrowserDrop_D { {}, std::move(Refusal), std::nullopt }; };
	if (FString refusal = RefuseBrowserFolder(Facts, Folder); !refusal.IsEmpty())
	{
		return refuse(std::move(refusal));
	}
	const SelectedFiles_T files(Dragged);
	std::vector<SelectionEntry_D> entries;
	std::ranges::copy_if(
		Dragged, std::back_inserter(entries), [&] (const SelectionEntry_D& Entry) { return !files.HasFileOf(Entry); });
	const BrowserTargets_D targets = MakeBrowserTargets(Facts, entries);
	if (targets.Entries.empty())
	{
		return refuse("it is gone");
	}
	if (targets.RowCount > 0u)
	{
		return refuse("a row stays in its table");
	}
	if (!targets.Fixed.IsEmpty())
	{
		return refuse(targets.Fixed);
	}
	if (!targets.Touched.IsEmpty())
	{
		return refuse(targets.Touched);
	}
	const std::optional<uint32> root = FindOwnerRoot(Facts, Folder);
	SAssetCommand command;
	command.Kind = bDuplicate ? AssetCommandKind_E::Duplicate : AssetCommandKind_E::Move;
	uint32 folders = 0u;
	FString only;
	// Files of several folders may have one name.
	std::unordered_set<FString, SPathHash, SPathEqual> taken;
	for (const SelectionEntry_D& entry : targets.Entries)
	{
		const bool bFolder = !entry.Asset.IsValid();
		FString from = entry.Path;
		if (!bFolder)
		{
			SAssetData data;
			(void)view.GetRecord(*view.Find(entry.Asset), data);
			from = data.MountPath;
		}
		if (bFolder && IsMountPathAtOrBelow(Folder, from))
		{
			return refuse("a folder cannot go into itself");
		}
		const bool bHere = GetMountPathParent(from) == Folder;
		if (bHere && !bDuplicate)
		{
			continue;
		}
		if (!bDuplicate && FindOwnerRoot(Facts, from) != root)
		{
			// Also out of one that is read-only, which a copy leaves as it is.
			return refuse(FString::Format(
				"it cannot leave /{}: duplicate it there (Ctrl)", unicode::ToDisplayText(GetMountNameOf(from))));
		}
		AssetCommandItem_D item = MakeItem(entry);
		const FStringView leaf = GetMountPathLeaf(from);
		if (!bDuplicate)
		{
			item.To = MakeChildMountPath(Folder, leaf);
			if (!IsFree(view, item.To))
			{
				return refuse(FString::Format(
					"there is a {} in {} already", unicode::ToDisplayText(leaf), unicode::ToDisplayText(Folder)));
			}
			if (!taken.insert(item.To).second)
			{
				return refuse(FString::Format("two of them are called {}", unicode::ToDisplayText(leaf)));
			}
		}
		else if (!bHere)
		{
			// Which names are free only the plan knows: that of a data asset may be taken in another folder.
			item.To = MakeChildMountPath(Folder, leaf);
			item.OnTaken = OnTaken_E::KeepBoth;
		}
		only = FString(leaf);
		folders += bFolder ? 1u : 0u;
		command.Items.push_back(std::move(item));
	}
	if (command.Items.empty())
	{
		return refuse("already here");
	}
	const FString things = CountThings(folders, static_cast<uint32>(command.Items.size()) - folders, only);
	return {
		FString::Format("{} {} to {}", bDuplicate ? "Duplicate" : "Move", things, unicode::ToDisplayText(Folder)), {},
		std::move(command)
	};
}

DroppedAssets_D SortDroppedFiles (
	const CRegistryView& View,
	const CMountTable& Mounts,
	std::span<const std::filesystem::path> Files)
{
	DroppedAssets_D dropped;
	for (const std::filesystem::path& file : Files)
	{
		const FString name = GetFileName(file);
		if (name.View().EndsWith<ESearchCase::IgnoreCase>(kMetaExtension))
		{
			std::filesystem::path source = file;
			source.replace_extension();
			if (std::ranges::find(Files, source) != Files.end())
			{
				continue;
			}
		}
		const std::optional<FString> path = Mounts.ToMountPath(file);
		if (!path)
		{
			dropped.Outside.push_back(file);
			continue;
		}
		SFolderData folder;
		SFileData row;
		SAssetData data;
		if (const std::optional<uint32> found = View.FindFolder(*path); found && View.GetFolder(*found, folder))
		{
			dropped.Inside.push_back({ {}, FString(folder.MountPath) });
		}
		else if (const std::optional<uint32> at = View.FindFile(*path);
			at && View.GetFile(*at, row) && View.GetRecord(row.Record, data))
		{
			dropped.Inside.push_back({ data.Id, {} });
		}
		else
		{
			++dropped.UnknownCount;
		}
	}
	return dropped;
}

SAssetCommand MakeImportCommand (std::span<const std::filesystem::path> Files, FStringView Folder)
{
	SAssetCommand command;
	command.Kind = AssetCommandKind_E::Import;
	for (const std::filesystem::path& file : Files)
	{
		AssetCommandItem_D& item = command.Items.emplace_back();
		item.From = FString::FromPath(file, EPathStyle::Generic);
		item.To = MakeChildMountPath(Folder, GetFileName(file));
	}
	return command;
}


// ---------------- What is copied ----------------

FString MakeCppReference (const CRegistryView& View, const SAssetId& Asset, bool bPathOnly)
{
	const std::optional<SRecordId> record = View.Find(Asset);
	SAssetData data;
	if (!record || record->IsSubEntry() || !View.GetRecord(*record, data)
		|| (!bPathOnly && !ExplainNoPin(View, Asset).IsEmpty()))
	{
		return {};
	}
	// Written by what mends the code's uses, so that both write a path in the same way.
	const std::optional<FString> pinned = PinCodeArguments("\"/\"", data.Id.Guid, data.MountPath);
	if (!pinned)
	{
		return {};
	}
	const FStringView arguments = *pinned;
	const FStringView path = bPathOnly ? arguments.SplitFirst(',').Right.TrimStart() : arguments;
	return FString::Format("FRT_ASSET({})", path);
}

FString MakeReferenceTexts (const CRegistryView& View, std::span<const SelectionEntry_D> Entries)
{
	FString texts;
	for (const SelectionEntry_D& entry : Entries)
	{
		if (const std::optional<SRecordId> record = View.Find(entry.Asset))
		{
			texts.Append(texts.IsEmpty() ? "" : "\n").Append(MakeReferenceText(View, *record));
		}
	}
	return texts;
}
}
#endif
