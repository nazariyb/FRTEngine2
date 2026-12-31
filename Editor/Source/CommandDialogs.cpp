#include "CommandDialogs.h"

#include <algorithm>
#include <iterator>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Assets/AssetTypes.h"
#include "Assets/Browsing/PickerQuery.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Registry/RegistryView.h"
#include "Reflect/TypeRegistry.h"
#include "Unicode/Ascii.h"
#include "Unicode/DisplayText.h"


namespace frt::editor
{
namespace
{
using assets::AssetCommandItem_D;
using assets::AssetCommandKind_E;
using assets::AssetCommandPlan_D;
using assets::AssetUse_D;
using assets::AssetUseKind_E;
using assets::CRegistryView;
using assets::PlanChoice_D;
using assets::SAssetCommand;

// How long a plan may take before the line of the commands says that it is being made, and before a dialog does. One that comes
// up for a moment only to be another at once is no help.
constexpr double kQuietSeconds = 0.2;
constexpr double kPatienceSeconds = 1.0;
// How long one that was made again for a change of the registry is left alone.
constexpr double kRestSeconds = 0.25;
// So many things are named in a title, and the rest counted.
constexpr size_t kNamedInTitle = 3u;
// So many refusals stand as sentences, and more as a list.
constexpr size_t kMaxSingleRefusals = 3u;

// So many references to a row are rewritten at once; the planner of the command has the same rule.
constexpr size_t kMaxRowReferences = 50u;

constexpr FStringLiteral kCancel = "Cancel";
constexpr FStringLiteral kClose = "Close";
constexpr FStringLiteral kDelete = "Delete";
constexpr FStringLiteral kReplaceAndDelete = "Replace and delete";
constexpr FStringLiteral kMove = "Move";
constexpr FStringLiteral kMoveTogether = "Move together";
constexpr FStringLiteral kCopyTogether = "Copy together";
constexpr FStringLiteral kSaveAndContinue = "Save and continue";
constexpr FStringLiteral kReplace = "Replace";
constexpr FStringLiteral kReplaceTheRest = "Replace the rest";

constexpr FStringLiteral kTextPaths = "Paths written as plain text in code are not found.";
constexpr FStringLiteral kChanged = "Changed since you asked: ";

constexpr FStringLiteral kReplaceContents = "Replace its contents";
constexpr FStringLiteral kSkip = "Skip";
// ConfirmRename: the last of a line's options, after the new names.
constexpr FStringLiteral kLeaveOut = "leave it out";


// How a CSV file may be read: what the menu says, and the character.
struct CsvSign_D
{
	FStringLiteral Name;
	char Sign = 0;
};


constexpr CsvSign_D kDelimiters[] = { { ",", ',' }, { ";", ';' }, { "Tab", '\t' }, { "|", '|' } };
constexpr CsvSign_D kDecimalSigns[] = { { ".", '.' }, { ",", ',' } };


// ---------------- Words ----------------

// "1 asset", "2 assets"
[[nodiscard]] FString Count (size_t Number, FStringView One)
{
	return FString::Format("{} {}{}", Number, One, Number == 1u ? "" : "s");
}

// "T_Rust.png", "Crate.gltf#material:Wood/Dark": a slash behind the file belongs to the part's own name.
[[nodiscard]] FStringView GetLeaf (FStringView MountPath) noexcept
{
	const FStringView parent = assets::GetMountPathParent(MountPath.SplitFirst('#').Left);
	return parent.IsEmpty() ? MountPath : MountPath.RightChop(parent.Len() + 1u);
}

// The name of a file on the disk.
[[nodiscard]] FStringView GetFileName (FStringView File) noexcept
{
	uint32 at = File.Len();
	while (at > 0u && File[at - 1u] != '/' && File[at - 1u] != '\\')
	{
		--at;
	}
	return File.RightChop(at);
}

[[nodiscard]] std::optional<assets::SAssetData> FindRecord (const CRegistryView& View, const assets::SAssetId& Asset)
{
	const std::optional<assets::SRecordId> record = Asset.IsValid() ? View.Find(Asset) : std::nullopt;
	assets::SAssetData data;
	if (!record || !View.GetRecord(*record, data))
	{
		return std::nullopt;
	}
	return data;
}

[[nodiscard]] FString GetItemPath (const CRegistryView& View, const AssetCommandItem_D& Item)
{
	const std::optional<assets::SAssetData> data = FindRecord(View, Item.Asset);
	return data ? FString(data->MountPath) : Item.From;
}

// As the item is called in a sentence: "T_Rust.png", "material:Skin", "Rifle".
[[nodiscard]] FString GetItemName (const CRegistryView& View, const AssetCommandItem_D& Item)
{
	const std::optional<assets::SAssetData> data = FindRecord(View, Item.Asset);
	if (!data && Item.Asset.IsValid())
	{
		// From is no name of it: in a replacement it is the file that refers to it.
		return FString::Format("the missing asset {}", Item.Asset.Guid.ToString());
	}
	return data && data->Record.IsSubEntry() ? FString(data->Name) : FString(GetLeaf(GetItemPath(View, Item)));
}

[[nodiscard]] bool IsFolder (const CRegistryView& View, const AssetCommandItem_D& Item)
{
	return !Item.Asset.IsValid() && View.FindFolder(Item.From).has_value();
}

[[nodiscard]] FString JoinNames (const CRegistryView& View, const std::vector<AssetCommandItem_D>& Items)
{
	FString names;
	for (size_t i = 0u; i < std::min(Items.size(), kNamedInTitle); ++i)
	{
		names.Append(i == 0u ? "" : ", ").Append(GetItemName(View, Items[i]));
	}
	if (Items.size() > kNamedInTitle)
	{
		names += FString::Format(" and {} more", Items.size() - kNamedInTitle);
	}
	return names;
}

// "no assets", "1 asset", "3,000 assets"
[[nodiscard]] FString CountAssets (uint32 Number)
{
	const FString digits = FString::Format("{}", Number);
	FString grouped;
	for (uint32 i = 0u; i < digits.Len(); ++i)
	{
		if (i != 0u && (digits.Len() - i) % 3u == 0u)
		{
			grouped += ',';
		}
		grouped += digits[i];
	}
	return FString::Format("{} asset{}", Number == 0u ? FString("no") : grouped, Number == 1u ? "" : "s");
}

// Item itself, or the assets in the folder that it is and in those below it.
[[nodiscard]] uint32 GetAssetCount (const CRegistryView& View, const AssetCommandItem_D& Item)
{
	const std::optional<uint32> folder = !Item.Asset.IsValid() ? View.FindFolder(Item.From) : std::nullopt;
	if (!folder.has_value())
	{
		return 1u;
	}
	uint32 found = 0u;
	View.ForEachFileUnder(*folder, [&] (uint32 Row)
	{
		assets::SFileData file;
		found += View.GetFile(Row, file) && file.Record.IsValid() ? 1u : 0u;
	});
	return found;
}

// JoinNames, with what goes with each folder: a name alone does not say that thousands do.
[[nodiscard]] FString JoinDeleted (const CRegistryView& View, const std::vector<AssetCommandItem_D>& Items)
{
	FString names;
	uint32 more = 0u;
	bool bMoreFolders = false;
	for (size_t i = 0u; i < Items.size(); ++i)
	{
		const bool bFolder = IsFolder(View, Items[i]);
		if (i >= kNamedInTitle)
		{
			more += GetAssetCount(View, Items[i]);
			bMoreFolders = bMoreFolders || bFolder;
			continue;
		}
		names.Append(i == 0u ? "" : ", ").Append(GetItemName(View, Items[i]));
		if (bFolder)
		{
			names += FString::Format(" ({})", CountAssets(GetAssetCount(View, Items[i])));
		}
	}
	if (Items.size() > kNamedInTitle)
	{
		names += FString::Format(" and {} more", Items.size() - kNamedInTitle);
	}
	return bMoreFolders ? FString::Format("{} ({})", names, CountAssets(more)) : names;
}

// "2 assets", "1 folder and 2 assets"
[[nodiscard]] FString CountItems (const CRegistryView& View, const std::vector<AssetCommandItem_D>& Items)
{
	const size_t folders =
		static_cast<size_t>(std::ranges::count_if(Items, [&] (const auto& Item) { return IsFolder(View, Item); }));
	const size_t assets = Items.size() - folders;
	return folders == 0u ? Count(assets, "asset")
		: assets == 0u ? Count(folders, "folder")
		: FString::Format("{} and {}", Count(folders, "folder"), Count(assets, "asset"));
}


// ---------------- Lists ----------------

template <typename TPredicate>
[[nodiscard]] DialogList_D ListUses (const AssetCommandPlan_D& Plan, TPredicate Takes)
{
	// The name of a file is enough, but where files of several folders have the same.
	std::unordered_map<FString, FStringView> paths;
	std::vector<FString> shared;
	for (const AssetUse_D& use : Plan.Uses)
	{
		const auto [path, bNew] = paths.try_emplace(FString(GetFileName(use.UserPath.View().SplitFirst('#').Left)));
		const FStringView file = use.UserPath.View().SplitFirst('#').Left;
		if (!bNew && path->second != file)
		{
			shared.push_back(path->first);
		}
		path->second = file;
	}
	DialogList_D list;
	for (const AssetUse_D& use : Plan.Uses)
	{
		if (!Takes(use))
		{
			continue;
		}
		const FString file(GetFileName(use.UserPath.View().SplitFirst('#').Left));
		const bool bShared = std::ranges::find(shared, file) != shared.end();
		const bool bCode = use.Kind == AssetUseKind_E::Code;
		const FStringView name = bShared ? use.UserPath.View()
			: bCode ? GetFileName(use.UserPath)
			: GetLeaf(use.UserPath);
		list.Lines.push_back({
			bCode ? FString::Format("{}:{}", name, use.Where.View().SplitFirst(':').Left) : FString(name),
			bCode ? FString("FRT_ASSET") : use.Where
		});
	}
	return list;
}

template <typename TPredicate>
[[nodiscard]] size_t CountUsers (const AssetCommandPlan_D& Plan, TPredicate Takes)
{
	std::vector<FStringView> users;
	for (const AssetUse_D& use : Plan.Uses)
	{
		if (Takes(use))
		{
			users.push_back(use.UserPath);
		}
	}
	std::ranges::sort(users);
	return static_cast<size_t>(std::ranges::unique(users).begin() - users.begin());
}

constexpr auto kAnyUse = [] (const AssetUse_D&) { return true; };
constexpr auto kFileUse = [] (const AssetUse_D& Use) { return Use.Kind == AssetUseKind_E::Path; };
// Those that a move changes: a file, or a line of code, that has the path in it.
constexpr auto kPathUse = [] (const AssetUse_D& Use) { return kFileUse(Use) || Use.Kind == AssetUseKind_E::Code; };

// "Used by 3 assets and 1 line of code:"
[[nodiscard]] DialogList_D ListUsers (const AssetCommandPlan_D& Plan)
{
	DialogList_D list = ListUses(Plan, kAnyUse);
	const size_t code = static_cast<size_t>(std::ranges::count(Plan.Uses, AssetUseKind_E::Code, &AssetUse_D::Kind));
	const size_t assets = CountUsers(Plan, [] (const AssetUse_D& Use) { return Use.Kind != AssetUseKind_E::Code; });
	const FString lines = FString::Format("{} line{} of code", code, code == 1u ? "" : "s");
	list.Text = code == 0u ? FString::Format("Used by {}:", Count(assets, "asset"))
		: assets == 0u ? FString::Format("Used by {}:", lines)
		: FString::Format("Used by {} and {}:", Count(assets, "asset"), lines);
	return list;
}

// Of an asset that no known reference is to: a document that cannot be read may have one.
[[nodiscard]] FString DescribeNoUsers (const AssetCommandPlan_D& Plan)
{
	return std::ranges::any_of(Plan.Notes, assets::IsAboutUnreadDocuments)
		? "Nothing that can be read uses it"
		: "Nothing refers to it";
}

[[nodiscard]] DialogList_D ListPaths (FString Text, const std::vector<FString>& Paths)
{
	DialogList_D list;
	list.Text = std::move(Text);
	for (const FString& path : Paths)
	{
		list.Lines.push_back({ path, {} });
	}
	return list;
}

[[nodiscard]] DialogList_D ListLeftBehind (const AssetCommandPlan_D& Plan)
{
	DialogList_D list = ListPaths("These files are used by it and would stay behind:", Plan.LeftBehind);
	for (size_t i = 0u; i < list.Lines.size(); ++i)
	{
		list.Lines[i].Where = assets::DescribeInstead(Plan, Plan.LeftBehind[i]);
	}
	return list;
}

void AddRefusals (const AssetCommandPlan_D& Plan, EditorDialog_D& Dialog)
{
	if (Plan.Refusals.size() > kMaxSingleRefusals)
	{
		DialogList_D& list = Dialog.Lists.emplace_back();
		list.Text = FString::Format("{}:", Count(Plan.Refusals.size(), "problem"));
		for (const SDiagnostic& refusal : Plan.Refusals)
		{
			list.Lines.push_back({
				refusal.Message,
				refusal.Line == 0u ? FString() : FString::Format("line {}, column {}", refusal.Line, refusal.Column)
			});
		}
		return;
	}
	for (const SDiagnostic& refusal : Plan.Refusals)
	{
		Dialog.Refusals.push_back(
			refusal.Line == 0u
				? refusal.Message
				: FString::Format("Line {}, column {}: {}", refusal.Line, refusal.Column, refusal.Message));
	}
}

// What may take the place of all of them; nullopt: nothing may, they are of several types or no assets.
[[nodiscard]] std::optional<assets::PickerRequest_D> MakeReplacementRequest (
	const CRegistryView& View,
	const std::vector<AssetCommandItem_D>& Items)
{
	assets::PickerRequest_D request;
	for (const AssetCommandItem_D& item : Items)
	{
		const std::optional<assets::SAssetData> data = FindRecord(View, item.Asset);
		if (!data || (&item != Items.data() && data->Type != request.Target))
		{
			return std::nullopt;
		}
		const reflect::STypeInfo* const type = reflect::CTypeRegistry::Get().Get(data->Type);
		request.Target = data->Type;
		request.bRow = data->Record.IsSubEntry() && type != nullptr && type->Role == reflect::ETypeRole::TableRow;
		request.Excluded.push_back(data->Id);
	}
	return Items.empty() ? std::nullopt : std::optional(request);
}

// Why the references to a row cannot be made to name another row or another key; empty: as far as Uses tells, they can.
[[nodiscard]] FString GetRewriteRefusal (const AssetCommandPlan_D& Plan)
{
	for (const AssetUse_D& use : Plan.Uses)
	{
		const FStringView file = use.UserPath.View().SplitFirst('#').Left;
		if (use.Kind == AssetUseKind_E::Code)
		{
			return FString::Format(
				"{}:{} names it, and code is not written", GetFileName(file), use.Where.View().SplitFirst(':').Left);
		}
		if (file.EndsWith<ESearchCase::IgnoreCaseAscii>(".csv"))
		{
			return FString::Format("{} names it, and CSV tables are not written", GetFileName(file));
		}
	}
	return Plan.Uses.size() <= kMaxRowReferences
		? FString()
		: FString::Format("it has {} references, and {} are the most", Plan.Uses.size(), kMaxRowReferences);
}

// The new name that a line of ConfirmRename has; empty: none was chosen.
[[nodiscard]] FStringView GetNewName (const DialogLineChoice_D& Choice) noexcept
{
	return static_cast<size_t>(Choice.Chosen) + 1u < Choice.Options.size()
		? Choice.Options[Choice.Chosen].View()
		: FStringView();
}

// One that two lines have; empty: there is none.
[[nodiscard]] FString FindSharedName (const std::vector<DialogLineChoice_D>& Choices)
{
	std::vector<FStringView> names;
	for (const DialogLineChoice_D& choice : Choices)
	{
		names.push_back(GetNewName(choice));
	}
	std::ranges::sort(names);
	const auto shared =
		std::ranges::adjacent_find(names, [] (FStringView A, FStringView B) { return !A.IsEmpty() && A == B; });
	return shared != names.end() ? FString(*shared) : FString();
}

// Why a folder cannot be called so; empty: the plan has the last word.
[[nodiscard]] FStringView GetNameRefusal (FStringView Name) noexcept
{
	return Name.IsEmpty() ? "It needs a name"
		: Name.Contains("/") || Name.Contains("\\") ? "A name has no slashes"
		: "";
}

[[nodiscard]] bool IsAmong (const std::vector<AssetCommandItem_D>& Items, const assets::SAssetId& Asset) noexcept
{
	return std::ranges::find(Items, Asset, &AssetCommandItem_D::Asset) != Items.end();
}


// ---------------- One function for each dialog ----------------

[[nodiscard]] bool IsRename (const SAssetCommand& Command, const CRegistryView& View)
{
	if (Command.Kind != AssetCommandKind_E::Move || Command.Items.size() != 1u)
	{
		return false;
	}
	const AssetCommandItem_D& item = Command.Items.front();
	return assets::GetMountPathParent(GetItemPath(View, item)) == assets::GetMountPathParent(item.To);
}

// Command as it will be carried out: without what its plan goes on without, which the plan's notes name.
[[nodiscard]] SAssetCommand WithoutLeftOut (
	const SAssetCommand& Command,
	const AssetCommandPlan_D& Plan,
	const CRegistryView& View)
{
	SAssetCommand done = Command;
	if (!Plan.LeftOut.empty())
	{
		std::set<FString> leftOut;   // no two names in a folder differ in case alone
		for (const FString& path : Plan.LeftOut)
		{
			leftOut.insert(path.FoldCase());
		}
		std::erase_if(
			done.Items,
			[&] (const AssetCommandItem_D& Item) { return leftOut.contains(GetItemPath(View, Item).FoldCase()); });
	}
	return done.Items.empty() ? Command : done;
}

[[nodiscard]] FString MakeTitle (const SAssetCommand& Command, const CRegistryView& View)
{
	const std::vector<AssetCommandItem_D>& items = Command.Items;
	const FString first = items.empty() ? FString() : GetItemName(View, items.front());
	switch (Command.Kind)
	{
		case AssetCommandKind_E::Delete:
			return FString::Format("Delete {}: {}", CountItems(View, items), JoinDeleted(View, items));
		case AssetCommandKind_E::Import:
			return FString::Format(
				"Import {} into {}", Count(items.size(), "file"),
				items.empty() ? FStringView() : assets::GetMountPathParent(items.front().To));
		case AssetCommandKind_E::Move:
			return IsRename(Command, View)
				? FString::Format("Rename {} to {}", first, GetLeaf(items.front().To))
				: FString::Format("Move {}", CountItems(View, items));
		case AssetCommandKind_E::Duplicate:
			return FString::Format("Duplicate {}", items.size() == 1u ? first : CountItems(View, items));
		case AssetCommandKind_E::ReplaceReferences: return FString::Format("Replace references to {}", first);
		case AssetCommandKind_E::Consolidate: return FString::Format("Replace and delete {}", JoinNames(View, items));
		case AssetCommandKind_E::ExtractMaterials:
		{
			const std::optional<assets::SAssetData> data =
				items.empty() ? std::nullopt : FindRecord(View, items.front().Asset);
			assets::SAssetData owner;
			const bool bOwner = data && View.GetRecord(View.GetOwner(data->Record), owner);
			return FString::Format(
				"Extract materials of {}", bOwner ? GetLeaf(owner.MountPath) : FStringView("a model"));
		}
		case AssetCommandKind_E::ConfirmRename: return FString::Format("Confirm renames in {}", first);
		case AssetCommandKind_E::RenameRow:
			return FString::Format("Rename {} to {}", first, items.empty() ? FString() : items.front().To);
		case AssetCommandKind_E::DeleteRows:
			return FString::Format("Delete {}: {}", Count(items.size(), "row"), JoinNames(View, items));
		case AssetCommandKind_E::ImportCsv:
			return FString::Format(
				"Import {} into {}", items.empty() ? FStringView() : GetFileName(items.front().From), first);
		default: break;
	}
	// Any other kind is only here with unsaved documents.
	return items.empty()
		? FString(enum_::ToString(Command.Kind))
		: FString::Format("{} {}", enum_::ToString(Command.Kind), JoinNames(View, items));
}

// "Not renamed: cancelled", in the words of a refusal of the same command.
[[nodiscard]] FString DescribeCancelled (const SAssetCommand& Command, const CRegistryView& View)
{
	FStringView done = "applied";
	switch (Command.Kind)
	{
		case AssetCommandKind_E::Move: done = IsRename(Command, View) ? "renamed" : "moved"; break;
		case AssetCommandKind_E::RenameRow: done = "renamed"; break;
		case AssetCommandKind_E::Duplicate: done = "duplicated"; break;
		case AssetCommandKind_E::Delete:
		case AssetCommandKind_E::DeleteRows: done = "deleted"; break;
		case AssetCommandKind_E::Import:
		case AssetCommandKind_E::ImportCsv: done = "imported"; break;
		case AssetCommandKind_E::ReplaceReferences:
		case AssetCommandKind_E::Consolidate: done = "replaced"; break;
		case AssetCommandKind_E::ExtractMaterials: done = "extracted"; break;
		case AssetCommandKind_E::ConfirmRename: done = "confirmed"; break;
		default: break;
	}
	return FString::Format("Not {}: cancelled", done);
}

[[nodiscard]] bool AsksToSave (const SAssetCommand& Command, const AssetCommandPlan_D& Plan) noexcept
{
	return Plan.Refusals.empty() && !Plan.DirtyDocuments.empty() && !Command.Options.bSaveDirty;
}

void MakeSaveDialog (const AssetCommandPlan_D& Plan, EditorDialog_D& Dialog)
{
	if (Plan.DirtyDocuments.size() == 1u)
	{
		Dialog.Text = FString::Format("{} has unsaved changes.", GetLeaf(Plan.DirtyDocuments.front()));
	}
	else
	{
		Dialog.Lists.push_back(ListPaths("These files have unsaved changes:", Plan.DirtyDocuments));
	}
	Dialog.Buttons = { { kSaveAndContinue }, { kCancel } };
}

void MakeDeleteDialog (
	const SAssetCommand& Command,
	const AssetCommandPlan_D& Plan,
	const CRegistryView& View,
	EditorDialog_D& Dialog)
{
	if (Plan.Uses.empty())
	{
		// A plan that is refused may not have looked.
		Dialog.Text = !Plan.Refusals.empty()
			? FString()
			: FString::Format(
				"Nothing {}uses {}.",
				std::ranges::any_of(Plan.Notes, assets::IsAboutUnreadDocuments) ? "that can be read " : "",
				WithoutLeftOut(Command, Plan, View).Items.size() == 1u ? "it" : "them");
	}
	else
	{
		Dialog.Lists.push_back(ListUsers(Plan));
		if (std::optional<assets::PickerRequest_D> request = MakeReplacementRequest(View, Command.Items))
		{
			request->bExact = true;   // it is found by the other's id and names then
			Dialog.Pick = DialogPick_D { "Replace with:", true, false, false, std::move(*request), {}, {}, {} };
		}
	}
	Dialog.Buttons = { { kDelete, {}, true }, { kCancel } };
}

void MakeImportDialog (const SAssetCommand& Command, const AssetCommandPlan_D& Plan, EditorDialog_D& Dialog)
{
	Dialog.Lines = Plan.Choices;
	for (size_t i = 0u; i < Dialog.Lines.size(); ++i)
	{
		PlanChoice_D& line = Dialog.Lines[i];
		DialogLineChoice_D& choice = Dialog.Choices.emplace_back();
		choice.Label = FString(GetFileName(line.Subject));
		if (!line.Refusal.IsEmpty())
		{
			choice.Text = "not imported";
		}
		else if (line.Candidates.empty())
		{
			if (const FStringView name = GetLeaf(line.Proposed); !name.IsEmpty() && choice.Label != name)
			{
				choice.Label += FString::Format(" -> {}", name);
			}
			choice.Text = line.Uses == 0u ? FString("new")
				: line.Uses == 1u ? FString("new, with 1 file that stands next to it")
				: FString::Format("new, with {} files that stand next to it", line.Uses);
		}
		else
		{
			choice.Text = "already here:";
			choice.Options = {
				FString(kReplaceContents), FString::Format("Keep both, as {}", GetLeaf(line.Proposed)), FString(kSkip)
			};
			const auto item = std::ranges::find(Command.Items, line.Subject, &AssetCommandItem_D::From);
			const assets::OnTaken_E taken = item != Command.Items.end() ? item->OnTaken : assets::OnTaken_E::Ask;
			choice.Chosen = taken == assets::OnTaken_E::ReplaceContents ? 0u
				: taken == assets::OnTaken_E::Skip ? 2u
				: 1u;
		}
	}
	Dialog.Buttons = { { "Import" }, { kCancel } };
}

// The buttons where files would break: Together says how many more it takes along, and is not offered where it cannot be done.
void AddTogether (const AssetCommandPlan_D& Plan, FStringView Together, FStringView Anyway, EditorDialog_D& Dialog)
{
	if (!Plan.WhyNotTogether.IsEmpty())
	{
		Dialog.Notes.push_back(FString::Format("There is no \"{}\": {}.", Together, Plan.WhyNotTogether));
		Dialog.Buttons = { { FString(Anyway) }, { kCancel } };
		return;
	}
	if (const size_t along = Plan.GoAlong.size(); along != 0u)
	{
		Dialog.Notes.push_back(
			FString::Format("\"{}\" takes {} more file{} along.", Together, along, along == 1u ? "" : "s"));
	}
	Dialog.Buttons = { { FString(Together) }, { FString(Anyway) }, { kCancel } };
}

void MakeMoveDialog (
	const SAssetCommand& Command,
	const AssetCommandPlan_D& Plan,
	const CRegistryView& View,
	EditorDialog_D& Dialog)
{
	const size_t users = CountUsers(Plan, kPathUse);
	DialogList_D uses = ListUses(Plan, kPathUse);
	const FString files = FString::Format("{} file{}", users, users == 1u ? " uses" : "s use");
	if (IsRename(Command, View))
	{
		if (!uses.Lines.empty())
		{
			uses.Text = FString::Format("{} {} by its path:", files, GetItemName(View, Command.Items.front()));
			Dialog.Lists.push_back(std::move(uses));
			Dialog.Notes.emplace_back("They keep working through the old path.");
			Dialog.Notes.emplace_back(kTextPaths);
		}
		Dialog.Buttons = { { Dialog.Lists.empty() ? "Rename" : "Rename anyway" }, { kCancel } };
		return;
	}
	Dialog.Text = FString::Format(
		"Move {} to {}.", CountItems(View, WithoutLeftOut(Command, Plan, View).Items),
		Command.Items.empty() ? FStringView() : assets::GetMountPathParent(Command.Items.front().To));
	if (!uses.Lines.empty())
	{
		uses.Text = FString::Format("{} what you move by its path:", files);
		Dialog.Lists.push_back(std::move(uses));
		Dialog.Notes.emplace_back(kTextPaths);
	}
	if (!Plan.LeftBehind.empty())
	{
		Dialog.Lists.push_back(ListLeftBehind(Plan));
	}
	if (Dialog.Lists.empty())
	{
		Dialog.Buttons = { { kMove }, { kCancel } };
	}
	else if (Plan.LeftBehind.empty() && std::ranges::none_of(Plan.Uses, kFileUse))
	{
		Dialog.Buttons = { { "Move anyway" }, { kCancel } };   // code does not come along
	}
	else
	{
		AddTogether(Plan, kMoveTogether, "Move anyway", Dialog);
	}
}

// The copy of a folder gets the first name that is free where it goes, "Props_1", until the user types another one.
void NameFolderCopy (const CRegistryView& View, SAssetCommand& Command)
{
	if (Command.Kind != AssetCommandKind_E::Duplicate || Command.Items.size() != 1u
		|| !IsFolder(View, Command.Items.front()))
	{
		return;
	}
	AssetCommandItem_D& item = Command.Items.front();
	if (!item.To.IsEmpty() && item.OnTaken != assets::OnTaken_E::KeepBoth)
	{
		return;
	}
	const FString wanted = item.To.IsEmpty() ? item.From : item.To;
	item.To = wanted;
	for (uint32 number = 1u; View.FindFolder(item.To).has_value(); ++number)
	{
		item.To = FString::Format("{}_{}", wanted, number);
	}
	item.OnTaken = assets::OnTaken_E::Ask;   // from here on it is the name in the field, which may be refused
}

[[nodiscard]] uint32 CountFilesUnder (const CRegistryView& View, FStringView Folder)
{
	uint32 files = 0u;
	if (const std::optional<uint32> row = View.FindFolder(Folder))
	{
		View.ForEachFileUnder(*row, [&] (uint32 File)
		{
			assets::SFileData data;
			// A meta goes with its file and is not counted.
			files += View.GetFile(File, data) && data.Class != assets::EFileClass::Meta ? 1u : 0u;
		});
	}
	return files;
}

void MakeDuplicateDialog (
	const SAssetCommand& Command,
	const AssetCommandPlan_D& Plan,
	const CRegistryView& View,
	EditorDialog_D& Dialog)
{
	const std::vector<AssetCommandItem_D> copied = WithoutLeftOut(Command, Plan, View).Items;
	uint32 files = 0u;
	for (const AssetCommandItem_D& item : copied)
	{
		files += IsFolder(View, item) ? CountFilesUnder(View, item.From) : 1u;
	}
	const bool bFolder = std::ranges::any_of(copied, [&View] (const auto& Item) { return IsFolder(View, Item); });
	Dialog.Text = FString::Format("{}. References between them will point at the copies.", Count(files, "file"));
	// One that lies there already names no place: its copy stands beside it.
	const auto placed =
		std::ranges::find_if(copied, [] (const AssetCommandItem_D& Item) { return !Item.To.IsEmpty(); });
	if (!bFolder && !Plan.LeftBehind.empty() && placed != copied.end())
	{
		Dialog.Text =
			FString::Format("Copy {} to {}.", CountItems(View, copied), assets::GetMountPathParent(placed->To));
	}
	else if (Command.Items.size() == 1u)
	{
		const AssetCommandItem_D& item = Command.Items.front();
		const FStringView folder = assets::GetMountPathParent(item.To);
		Dialog.Name = DialogName_D {
			folder == assets::GetMountPathParent(item.From)
				? FString::Format("Duplicate {} as", item.From)
				: FString::Format("Duplicate {} to {} as", item.From, folder),
			FString(GetLeaf(item.To)), {}
		};
	}
	else
	{
		Dialog.Text =
			FString::Format("Copy {}, each under the next free name: {}", JoinNames(View, copied), Dialog.Text);
	}
	if (!Plan.Choices.empty())
	{
		DialogList_D renamed;
		renamed.Text = "These get a new name, because the old one is taken in their type:";
		for (const PlanChoice_D& choice : Plan.Choices)
		{
			renamed.Lines.push_back({ FString::Format("{} becomes {}", choice.Subject, choice.Proposed), {} });
		}
		Dialog.Lists.push_back(std::move(renamed));
	}
	Dialog.Buttons = { { "Duplicate" }, { kCancel } };
	if (!Plan.LeftBehind.empty())
	{
		Dialog.Lists.push_back(ListLeftBehind(Plan));
		AddTogether(Plan, kCopyTogether, "Copy anyway", Dialog);
	}
}

void MakeReplaceDialog (
	const SAssetCommand& Command,
	const AssetCommandPlan_D& Plan,
	const CRegistryView& View,
	EditorDialog_D& Dialog)
{
	const AssetCommandItem_D& item = Command.Items.front();
	const FString name = GetItemName(View, item);
	DialogPick_D pick { FString::Format("Replace {} with", name), false, false, true, {}, {}, {}, {} };
	pick.Request = MakeReplacementRequest(View, { item }).value_or(assets::PickerRequest_D {});
	if (const std::optional<assets::SAssetData> with = FindRecord(View, item.With))
	{
		pick.Picked = with->Id;
		pick.PickedText = FString(with->Name);
	}
	Dialog.Pick = std::move(pick);
	std::vector<std::pair<FString, FString>> fixed;   // a reason, and the names of those that it holds for
	for (const PlanChoice_D& choice : Plan.Choices)
	{
		if (choice.Refusal.IsEmpty())
		{
			Dialog.Lines.push_back(choice);
			continue;
		}
		auto reason = std::ranges::find(fixed, choice.Refusal, &std::pair<FString, FString>::first);
		if (reason == fixed.end())
		{
			reason = fixed.insert(fixed.end(), { choice.Refusal, FString() });
		}
		reason->second.Append(reason->second.IsEmpty() ? "" : ", ").Append(GetLeaf(choice.Subject));
	}
	Dialog.Text = Plan.Choices.empty()
		? FString(Plan.Refusals.empty() ? DescribeNoUsers(Plan) + "." : "")
		: FString::Format("in {}{}", Count(Dialog.Lines.size(), "file"), Dialog.Lines.empty() ? "." : ":");
	Dialog.bTicks = true;
	for (const auto& [reason, names] : fixed)
	{
		Dialog.Notes.push_back(FString::Format(
			"Cannot be changed: {}. {}{}.", names, ascii::ToUpper(reason[0]), reason.View().RightChop(1u)));
	}
	Dialog.Buttons = { { fixed.empty() ? kReplace : kReplaceTheRest }, { kCancel } };
}

void MakeExtractDialog (const AssetCommandPlan_D& Plan, EditorDialog_D& Dialog)
{
	Dialog.Lines = Plan.Choices;
	Dialog.bTicks = true;
	for (PlanChoice_D& line : Dialog.Lines)
	{
		DialogLineChoice_D& choice = Dialog.Choices.emplace_back();
		choice.bGrey = !line.Refusal.IsEmpty();
		line.bSelected = line.bSelected && !choice.bGrey;
	}
	Dialog.Notes.emplace_back("The model looks the same until you change a file.");
	Dialog.Buttons = { { "Extract" }, { kCancel } };
}

void MakeConfirmDialog (
	const SAssetCommand& Command,
	const AssetCommandPlan_D& Plan,
	const CRegistryView& View,
	EditorDialog_D& Dialog)
{
	if (!Plan.Choices.empty())
	{
		Dialog.Text = FString::Format(
			"These names are gone from {}, and something uses them:", GetItemName(View, Command.Items.front()));
	}
	Dialog.Lines = Plan.Choices;
	for (const PlanChoice_D& line : Dialog.Lines)
	{
		DialogLineChoice_D& choice = Dialog.Choices.emplace_back();
		choice.bMenu = true;
		choice.Options = line.Candidates;
		if (!choice.Options.empty())
		{
			choice.Options.emplace_back(kLeaveOut);
		}
		choice.Text = FString::Format(
			"used by {}, {}", line.Uses, line.Candidates.empty() ? "and there is no new name for it" : "is now");
		const bool bShared = std::ranges::count(Dialog.Lines, line.Proposed, &PlanChoice_D::Proposed) > 1;
		const auto proposed = std::ranges::find(choice.Options, line.Proposed);
		choice.Chosen =
			proposed != choice.Options.end() && !bShared ? static_cast<uint32>(proposed - choice.Options.begin()) : ~0u;
	}
	Dialog.Buttons = { { "Confirm" }, { kCancel } };
}

void MakeRenameRowDialog (const AssetCommandPlan_D& Plan, EditorDialog_D& Dialog)
{
	const size_t references =
		Plan.Uses.size() - static_cast<size_t>(std::ranges::count(Plan.Uses, AssetUseKind_E::Code, &AssetUse_D::Kind));
	Dialog.Lists.push_back(ListUsers(Plan));
	Dialog.Notes.emplace_back("\"Rename\" keeps the old name working.");
	Dialog.Buttons = {
		{ "Rename" },
		{ FString::Format("Rename and update {}", Count(references, "reference")) },
		{ kCancel },
	};
}

void MakeDeleteRowsDialog (
	const SAssetCommand& Command,
	const AssetCommandPlan_D& Plan,
	const CRegistryView& View,
	EditorDialog_D& Dialog)
{
	Dialog.Lists.push_back(ListUsers(Plan));
	const std::optional<assets::PickerRequest_D> request = MakeReplacementRequest(View, Command.Items);
	const FString refusal = GetRewriteRefusal(Plan);
	if (request && !refusal.IsEmpty())
	{
		Dialog.Notes.push_back(FString::Format("Another row cannot take its place: {}.", refusal));
	}
	else if (request)
	{
		Dialog.Pick = DialogPick_D { "Use this row instead:", true, false, false, *request, {}, {}, {} };
	}
	Dialog.Buttons = { { kDelete, {}, true }, { kCancel } };
}

template <size_t N>
[[nodiscard]] DialogMenu_D MakeSignMenu (FStringView Label, const CsvSign_D (&Signs)[N], char Chosen)
{
	DialogMenu_D menu;
	menu.Label = FString(Label);
	for (const auto& [name, sign] : Signs)
	{
		if (sign == Chosen)
		{
			menu.Chosen = static_cast<uint32>(menu.Options.size());
		}
		menu.Options.emplace_back(name);
	}
	return menu;
}

void MakeCsvDialog (
	const SAssetCommand& Command,
	const AssetCommandPlan_D& Plan,
	const CRegistryView& View,
	const CsvPreview_D& Csv,
	EditorDialog_D& Dialog)
{
	const AssetCommandItem_D& item = Command.Items.front();
	Dialog.Menus = {
		MakeSignMenu("Delimiter", kDelimiters, Command.Options.CsvDelimiter),
		MakeSignMenu("Decimal sign", kDecimalSigns, Command.Options.CsvDecimalSign),
	};
	if (!Plan.Refusals.empty())
	{
		Dialog.Text = FString::Format("{} cannot be read into {}:", GetFileName(item.From), GetItemName(View, item));
		Dialog.Buttons = { { kClose } };
		return;
	}
	Dialog.Text = FString::Format(
		"{} into {}: {} new, {} changed, {} not in the file.", GetFileName(item.From), GetItemName(View, item), Csv.New,
		Csv.Changed, Csv.Missing);
	if (!Csv.Table.Rows.empty())
	{
		Dialog.Table = Csv.Table;
	}
	Dialog.Check = DialogCheck_D { "Delete rows that are not in the file", Command.Options.bDeleteMissingRows };
	Dialog.Buttons = { { "Apply" }, { kCancel } };
}

// Whether Answered touches more than what was planned.
[[nodiscard]] bool TakesMoreAlong (const SAssetCommand& Planned, const SAssetCommand& Answered) noexcept
{
	// The file that is replaced may be open with unsaved changes, which nobody has asked about yet.
	const auto replaces = [] (const SAssetCommand& Command)
	{
		return std::ranges::any_of(
			Command.Items,
			[] (const AssetCommandItem_D& Item) { return Item.OnTaken == assets::OnTaken_E::ReplaceContents; });
	};
	const auto hasWith = [] (const SAssetCommand& Command)
	{
		return std::ranges::any_of(Command.Items, [] (const AssetCommandItem_D& Item) { return Item.With.IsValid(); });
	};
	return Answered.Kind != Planned.Kind
		|| (Answered.Kind == AssetCommandKind_E::Import && replaces(Answered) && !replaces(Planned))
		|| (Answered.Options.bMoveTogether && !Planned.Options.bMoveTogether)
		|| (Answered.Options.bUpdateReferences && !Planned.Options.bUpdateReferences)
		|| (Answered.Kind == AssetCommandKind_E::DeleteRows && hasWith(Answered) && !hasWith(Planned));
}

// Of an answer that cannot be carried out: there is nothing more to decide.
[[nodiscard]] EditorDialog_D MakeRefusedDialog (
	const SAssetCommand& Command,
	const AssetCommandPlan_D& Plan,
	const CRegistryView& View)
{
	EditorDialog_D dialog;
	dialog.Title = MakeTitle(WithoutLeftOut(Command, Plan, View), View);
	AddRefusals(Plan, dialog);
	dialog.Buttons = { { kClose } };
	return dialog;
}

[[nodiscard]] uint64 GetDocumentStamp (const CommandDialogsHost_H& Host, const SAssetCommand& Command)
{
	return Host.GetDocumentStamp ? Host.GetDocumentStamp(Command) : 0u;
}

[[nodiscard]] bool IsPressed (const EditorDialog_D& Dialog, uint32 Button, FStringView Label) noexcept
{
	return Button < Dialog.Buttons.size() && Dialog.Buttons[Button].Label == Label;
}
}


bool AsksSomething (const SAssetCommand& Command, const AssetCommandPlan_D& Plan, const CRegistryView& View)
{
	if (Command.Items.empty())
	{
		return false;
	}
	if (AsksToSave(Command, Plan))
	{
		return true;
	}
	switch (Command.Kind)
	{
		case AssetCommandKind_E::Delete:
		case AssetCommandKind_E::ReplaceReferences:
		case AssetCommandKind_E::ExtractMaterials:
		case AssetCommandKind_E::ConfirmRename:
		case AssetCommandKind_E::ImportCsv: return true;
		case AssetCommandKind_E::Duplicate:
			return !Plan.LeftBehind.empty()
				|| std::ranges::any_of(Command.Items, [&] (const auto& Item) { return IsFolder(View, Item); });
		case AssetCommandKind_E::Import:
			return std::ranges::any_of(Plan.Choices, [&] (const PlanChoice_D& Choice)
			{
				const auto item = std::ranges::find(Command.Items, Choice.Subject, &AssetCommandItem_D::From);
				const bool bDecided = item != Command.Items.end() && item->OnTaken != assets::OnTaken_E::Ask;
				return !Choice.Refusal.IsEmpty() || (!Choice.Candidates.empty() && !bDecided);
			});
		case AssetCommandKind_E::Move:
			return !Plan.LeftBehind.empty() || std::ranges::any_of(Plan.Uses, kPathUse)
				|| (!IsRename(Command, View)
					&& (Command.Items.size() > assets::kLargeEditAssets
						|| std::ranges::any_of(
							Command.Items, [&] (const auto& Item) { return IsFolder(View, Item); })));
		case AssetCommandKind_E::RenameRow:
		case AssetCommandKind_E::DeleteRows: return !Plan.Uses.empty();
		default: return false;
	}
}

EditorDialog_D MakeCommandDialog (
	const SAssetCommand& Command,
	const AssetCommandPlan_D& Plan,
	const CRegistryView& View,
	const CsvPreview_D& Csv)
{
	EditorDialog_D dialog;
	dialog.Title = MakeTitle(WithoutLeftOut(Command, Plan, View), View);
	if (AsksToSave(Command, Plan))
	{
		MakeSaveDialog(Plan, dialog);
		return dialog;
	}
	switch (Command.Kind)
	{
		case AssetCommandKind_E::Delete: MakeDeleteDialog(Command, Plan, View, dialog); break;
		case AssetCommandKind_E::Import: MakeImportDialog(Command, Plan, dialog); break;
		case AssetCommandKind_E::Move: MakeMoveDialog(Command, Plan, View, dialog); break;
		case AssetCommandKind_E::Duplicate: MakeDuplicateDialog(Command, Plan, View, dialog); break;
		case AssetCommandKind_E::ReplaceReferences: MakeReplaceDialog(Command, Plan, View, dialog); break;
		case AssetCommandKind_E::ExtractMaterials: MakeExtractDialog(Plan, dialog); break;
		case AssetCommandKind_E::ConfirmRename: MakeConfirmDialog(Command, Plan, View, dialog); break;
		case AssetCommandKind_E::RenameRow: MakeRenameRowDialog(Plan, dialog); break;
		case AssetCommandKind_E::DeleteRows: MakeDeleteRowsDialog(Command, Plan, View, dialog); break;
		case AssetCommandKind_E::ImportCsv: MakeCsvDialog(Command, Plan, View, Csv, dialog); break;
		default: dialog.Buttons = { { "Continue" }, { kCancel } }; break;
	}
	for (const FString& note : Plan.Notes)
	{
		dialog.Notes.push_back(note);
	}
	AddRefusals(Plan, dialog);
	return dialog;
}

void UpdateCommandDialog (const SAssetCommand& Command, const AssetCommandPlan_D& Plan, EditorDialog_D& Dialog)
{
	if (AsksToSave(Command, Plan))
	{
		return;
	}
	const FString planRefusal = Plan.Refusals.empty() ? FString() : Plan.Refusals.front().Message;
	DialogButton_D& first = Dialog.Buttons.front();
	FString missing;   // what the command cannot even be planned without
	FString refusal;   // what the first button cannot do as the dialog is
	FString second;    // and the one beside it
	const bool bTicked = Dialog.Pick && Dialog.Pick->bTicked;
	const bool bPickedItself =
		Dialog.Pick && Dialog.Pick->Picked.IsValid() && IsAmong(Command.Items, Dialog.Pick->Picked);
	const bool bAnyTick = std::ranges::any_of(Dialog.Lines, &PlanChoice_D::bSelected);
	const FString pickRefusal = !Dialog.Pick || (Dialog.Pick->bTick && !bTicked) ? FString()
		: !Dialog.Pick->Picked.IsValid() ? FString("Pick what takes its place first")
		: bPickedItself ? FString("It cannot take its own place")
		: !Dialog.Pick->Refusal.IsEmpty() ? FString::Format("{}: {}", Dialog.Pick->PickedText, Dialog.Pick->Refusal)
		: FString();
	switch (Command.Kind)
	{
		case AssetCommandKind_E::Delete:
		{
			Dialog.Notes = { FString(kTextPaths) };
			// A note of the plan says where the others lead.
			size_t broken = 0u;
			size_t code = 0u;
			for (const AssetUse_D& use : Plan.Uses)
			{
				(use.Kind == AssetUseKind_E::Code ? code : broken) += use.LeadsTo.IsEmpty() ? 1u : 0u;
			}
			if (broken != 0u && !bTicked)
			{
				Dialog.Notes.push_back(FString::Format("{} will be reported as REF001.", Count(broken, "reference")));
			}
			if (code != 0u && !bTicked)
			{
				Dialog.Notes.push_back(
					FString::Format("{} use{} in code will be reported as REF008.", code, code == 1u ? "" : "s"));
			}
			// Where they lead is no matter once the picked one takes them over.
			const std::vector<FString> leads =
				bTicked ? assets::DescribeLedgerLeads(Plan.Uses) : std::vector<FString>();
			std::ranges::copy_if(
				Plan.Notes, std::back_inserter(Dialog.Notes),
				[&leads] (const FString& Note) { return std::ranges::find(leads, Note) == leads.end(); });
			Dialog.Notes.emplace_back("The files go to the Recycle Bin. Undo brings them back.");
			first.Label = FString(bTicked ? kReplaceAndDelete : kDelete);
			refusal = pickRefusal;
			break;
		}
		case AssetCommandKind_E::DeleteRows: refusal = pickRefusal; break;
		case AssetCommandKind_E::RenameRow: second = GetRewriteRefusal(Plan); break;
		case AssetCommandKind_E::ReplaceReferences:
			missing = !Plan.Refusals.empty() || !Dialog.Lines.empty() ? pickRefusal
				: Plan.Choices.empty() ? DescribeNoUsers(Plan)
				: FString("None of them can be changed");
			refusal = bAnyTick ? "" : "No file is ticked";
			break;
		case AssetCommandKind_E::ExtractMaterials: refusal = bAnyTick ? "" : "No material is ticked"; break;
		case AssetCommandKind_E::Import:
		{
			bool bAny = false;
			for (size_t i = 0u; i < Dialog.Lines.size(); ++i)
			{
				const DialogLineChoice_D& choice = Dialog.Choices[i];
				bAny = bAny
					|| (Dialog.Lines[i].Refusal.IsEmpty()
						&& (choice.Chosen >= choice.Options.size() || choice.Options[choice.Chosen] != kSkip));
			}
			refusal = bAny ? "" : "No file is left to import";
			break;
		}
		case AssetCommandKind_E::ConfirmRename:
			if (const FString shared = FindSharedName(Dialog.Choices); !shared.IsEmpty())
			{
				refusal = FString::Format("{} is chosen twice", shared);
			}
			else if (std::ranges::all_of(
				Dialog.Choices,
				[] (const DialogLineChoice_D& Choice) { return GetNewName(Choice).IsEmpty(); }))
			{
				refusal = "Choose a new name first";
			}
			break;
		case AssetCommandKind_E::Duplicate:
			if (Dialog.Name)
			{
				missing = FString(GetNameRefusal(Dialog.Name->Value));
				Dialog.Name->Refusal = Dialog.Name->Value.IsEmpty() ? FString() : missing;
			}
			break;
		default: break;
	}
	for (size_t i = 0u; i + 1u < Dialog.Buttons.size(); ++i)
	{
		DialogButton_D& button = Dialog.Buttons[i];
		button.Refusal = i == 0u && !missing.IsEmpty() ? missing
			: !planRefusal.IsEmpty() ? planRefusal
			: i == 0u ? refusal
			: second;
	}
}

bool ReadPlannedInput (const EditorDialog_D& Dialog, SAssetCommand& Command)
{
	if (Command.Items.empty())
	{
		return false;
	}
	const SAssetCommand before = Command;
	AssetCommandItem_D& item = Command.Items.front();
	if (Command.Kind == AssetCommandKind_E::Duplicate && Dialog.Name && GetNameRefusal(Dialog.Name->Value).IsEmpty())
	{
		const FStringView folder = assets::GetMountPathParent(item.To.IsEmpty() ? item.From : item.To);
		item.To = FString::Format("{}/{}", folder, Dialog.Name->Value);
	}
	if (Command.Kind == AssetCommandKind_E::ReplaceReferences && Dialog.Pick)
	{
		item.With = Dialog.Pick->Picked;
	}
	if (Command.Kind == AssetCommandKind_E::ImportCsv)
	{
		if (Dialog.Menus.size() == 2u && Dialog.Menus[0].Chosen < std::size(kDelimiters)
			&& Dialog.Menus[1].Chosen < std::size(kDecimalSigns))
		{
			Command.Options.CsvDelimiter = kDelimiters[Dialog.Menus[0].Chosen].Sign;
			Command.Options.CsvDecimalSign = kDecimalSigns[Dialog.Menus[1].Chosen].Sign;
		}
		Command.Options.bDeleteMissingRows = Dialog.Check ? Dialog.Check->bSet : Command.Options.bDeleteMissingRows;
	}
	return Command != before;
}

void KeepChanges (const EditorDialog_D& Old, const CRegistryView& View, EditorDialog_D& Dialog)
{
	for (size_t i = 0u; i < Dialog.Lines.size(); ++i)
	{
		const auto old = std::ranges::find(Old.Lines, Dialog.Lines[i].Subject, &PlanChoice_D::Subject);
		if (old == Old.Lines.end())
		{
			continue;
		}
		const size_t place = static_cast<size_t>(old - Old.Lines.begin());
		const bool bGrey = i < Dialog.Choices.size() && Dialog.Choices[i].bGrey;
		Dialog.Lines[i].bSelected = old->bSelected && !bGrey;
		if (i >= Dialog.Choices.size() || place >= Old.Choices.size())
		{
			continue;
		}
		const DialogLineChoice_D& before = Old.Choices[place];
		DialogLineChoice_D& now = Dialog.Choices[i];
		if (before.Chosen >= before.Options.size())
		{
			continue;
		}
		if (!now.bMenu && now.Options.size() == before.Options.size())
		{
			now.Chosen = before.Chosen;   // the same three, whatever the next free name is
			continue;
		}
		const auto option = std::ranges::find(now.Options, before.Options[before.Chosen]);
		now.Chosen = option != now.Options.end() ? static_cast<uint32>(option - now.Options.begin()) : now.Chosen;
	}
	if (Dialog.Name && Old.Name)
	{
		Dialog.Name->Value = Old.Name->Value;
	}
	if (Dialog.Pick && Old.Pick)
	{
		Dialog.Pick->bTicked = Old.Pick->bTicked;
		Dialog.Pick->Picked = Old.Pick->Picked;
		Dialog.Pick->PickedText = Old.Pick->PickedText;
		if (const std::optional<assets::SAssetData> data = FindRecord(View, Old.Pick->Picked))
		{
			Dialog.Pick->PickedText = FString(data->Name);
			(void)assets::CanPick(View, Dialog.Pick->Request, data->Record, &Dialog.Pick->Refusal);
		}
		else if (Old.Pick->Picked.IsValid())
		{
			Dialog.Pick->Refusal = "it is not there any more";
		}
	}
	for (DialogMenu_D& menu : Dialog.Menus)
	{
		const auto old = std::ranges::find(Old.Menus, menu.Label, &DialogMenu_D::Label);
		menu.Chosen = old != Old.Menus.end() ? old->Chosen : menu.Chosen;
	}
	if (Dialog.Check && Old.Check)
	{
		Dialog.Check->bSet = Old.Check->bSet;
	}
}

std::optional<SAssetCommand> MakeAnsweredCommand (
	const SAssetCommand& Command,
	const EditorDialog_D& Dialog,
	uint32 Button)
{
	if (Button + 1u >= Dialog.Buttons.size())
	{
		return std::nullopt;
	}
	SAssetCommand answered = Command;
	(void)ReadPlannedInput(Dialog, answered);
	if (IsPressed(Dialog, Button, kSaveAndContinue))
	{
		answered.Options.bSaveDirty = true;
		return answered;
	}
	const bool bPicked = Dialog.Pick && Dialog.Pick->Picked.IsValid() && (!Dialog.Pick->bTick || Dialog.Pick->bTicked);
	switch (Command.Kind)
	{
		case AssetCommandKind_E::Delete:
		case AssetCommandKind_E::DeleteRows:
			if (bPicked)
			{
				answered.Kind =
					Command.Kind == AssetCommandKind_E::Delete ? AssetCommandKind_E::Consolidate : Command.Kind;
				for (AssetCommandItem_D& item : answered.Items)
				{
					item.With = Dialog.Pick->Picked;
				}
			}
			break;
		case AssetCommandKind_E::Import:
			answered.Items.clear();
			for (size_t i = 0u; i < Dialog.Lines.size(); ++i)
			{
				const PlanChoice_D& line = Dialog.Lines[i];
				const DialogLineChoice_D& choice = Dialog.Choices[i];
				const auto item = std::ranges::find(Command.Items, line.Subject, &AssetCommandItem_D::From);
				const bool bTaken = !choice.Options.empty();
				if (item == Command.Items.end() || !line.Refusal.IsEmpty() || (bTaken && choice.Chosen == 2u))
				{
					continue;
				}
				AssetCommandItem_D& kept = answered.Items.emplace_back(*item);
				if (bTaken)
				{
					kept.OnTaken =
						choice.Chosen == 0u ? assets::OnTaken_E::ReplaceContents : assets::OnTaken_E::KeepBoth;
					kept.To = choice.Chosen == 0u ? line.Candidates.front() : line.Proposed;
				}
			}
			break;
		case AssetCommandKind_E::Move: answered.Options.bMoveTogether = IsPressed(Dialog, Button, kMoveTogether); break;
		case AssetCommandKind_E::Duplicate:
			answered.Options.bMoveTogether = IsPressed(Dialog, Button, kCopyTogether);
			break;
		case AssetCommandKind_E::ReplaceReferences:
		{
			const AssetCommandItem_D all = answered.Items.front();
			answered.Items.clear();
			for (const PlanChoice_D& line : Dialog.Lines)
			{
				if (line.bSelected)
				{
					answered.Items.push_back({ all.Asset, line.Subject, {}, all.With });
				}
			}
			answered.Options.bSkipUnwritable = IsPressed(Dialog, Button, kReplaceTheRest);
			break;
		}
		case AssetCommandKind_E::ExtractMaterials:
		{
			// The lines stand in the order of the items.
			std::vector<AssetCommandItem_D> items;
			for (size_t i = 0u; i < std::min(Dialog.Lines.size(), Command.Items.size()); ++i)
			{
				if (Dialog.Lines[i].bSelected && !Dialog.Choices[i].bGrey)
				{
					items.push_back(Command.Items[i]);
					items.back().To = Dialog.Lines[i].Proposed;
				}
			}
			answered.Items = std::move(items);
			break;
		}
		case AssetCommandKind_E::ConfirmRename:
		{
			const assets::SAssetId file = Command.Items.front().Asset;
			answered.Items.clear();
			for (size_t i = 0u; i < Dialog.Lines.size(); ++i)
			{
				if (const FStringView name = GetNewName(Dialog.Choices[i]); !name.IsEmpty())
				{
					answered.Items.push_back({ file, Dialog.Lines[i].Subject, FString(name) });
				}
			}
			break;
		}
		case AssetCommandKind_E::RenameRow: answered.Options.bUpdateReferences = Button == 1u; break;
		default: break;
	}
	return answered;
}


namespace
{
// Changes as the first note of Dialog, in the place of an older one.
void TellChanges (const FString& Changes, EditorDialog_D& Dialog)
{
	std::erase_if(Dialog.Notes, [] (const FString& Note) { return Note.StartsWith(kChanged); });
	if (!Changes.IsEmpty())
	{
		Dialog.Notes.insert(Dialog.Notes.begin(), Changes);
	}
}
}


CommandDialogs_T::AskedFiles_T CommandDialogs_T::ReadAskedFiles (
	const CRegistryView& View,
	const SAssetCommand& Command)
{
	AskedFiles_T files;
	const auto read = [&] (uint32 Row)
	{
		assets::SFileData file;
		if (View.GetFile(Row, file) && file.Class != assets::EFileClass::Meta)
		{
			files.try_emplace(
				FString(file.MountPath), AskedFile_D { file.ContentHash, file.MetaHash, file.Size, file.MTime });
		}
	};
	for (const AssetCommandItem_D& item : Command.Items)
	{
		const std::optional<uint32> folder = !item.Asset.IsValid() ? View.FindFolder(item.From) : std::nullopt;
		if (folder.has_value())
		{
			View.ForEachFileUnder(*folder, read);
		}
		else if (
			const std::optional<uint32> file = View.FindFileExact(GetItemPath(View, item).View().SplitFirst('#').Left))
		{
			read(*file);
		}
	}
	return files;
}

FString CommandDialogs_T::DescribeChanges (const AskedFiles_T& Asked, const AskedFiles_T& Now)
{
	// What the registry only learns later is no change: a hash, or the meta of a file that is new.
	const auto isSame = [] (const AskedFile_D& A, const AskedFile_D& B)
	{
		const bool bHashed = A.ContentHash.IsValid() && B.ContentHash.IsValid();
		return (bHashed ? A.ContentHash == B.ContentHash : A.Size == B.Size && A.MTime == B.MTime)
			&& (A.MetaHash == B.MetaHash || A.MetaHash == 0u || B.MetaHash == 0u);
	};
	std::set<FStringView> changed;
	for (const auto& [path, file] : Asked)
	{
		if (const auto now = Now.find(path); now == Now.end() || !isSame(file, now->second))
		{
			changed.insert(path);
		}
	}
	for (const auto& [path, file] : Now)
	{
		if (!Asked.contains(path))
		{
			changed.insert(path);
		}
	}
	if (changed.empty())
	{
		return {};
	}
	FString text(kChanged);
	size_t named = 0u;
	for (const FStringView path : changed)
	{
		if (named == kNamedInTitle)
		{
			text += FString::Format(" and {} more", changed.size() - named);
			break;
		}
		text.Append(named++ == 0u ? "" : ", ").Append(GetLeaf(path));
	}
	return text;
}

void CommandDialogs_T::Open (SAssetCommand Command)
{
	Command_D& command = Commands.emplace_back();
	command.Command = std::move(Command);
}

void CommandDialogs_T::RequestPlan (const CommandDialogsHost_H& Host, Command_D& Command)
{
	Command.bStale = false;
	Command.Revision = Host.View->GetRevision();
	Command.DocumentStamp = GetDocumentStamp(Host, Command.Command);
	Command.Ticket = Host.RequestPlan(Command.Command);
}

void CommandDialogs_T::Ask (DialogQueue_T& Queue, Command_D& Command, EditorDialog_D Dialog)
{
	Command_D* const command = &Command;   // the first of a deque that only grows at its end until it is answered
	Command.bAnswered = false;
	Command.Dialog = Queue.Ask(std::move(Dialog), [command] (const EditorDialog_D& Answered, uint32 Button)
	{
		command->bAnswered = true;
		command->Answered = command->bWaits ? std::nullopt : MakeAnsweredCommand(command->Command, Answered, Button);
	}, [command] (EditorDialog_D& Changed)
	{
		if (command->bWaits)
		{
			return;
		}
		if (ReadPlannedInput(Changed, command->Command))
		{
			command->bStale = true;
			Changed.bBusy = true;
		}
		UpdateCommandDialog(command->Command, command->Plan, Changed);
		TellChanges(command->Changes, Changed);
	});
}

bool CommandDialogs_T::TakePlan (const CommandDialogsHost_H& Host, DialogQueue_T& Queue, Command_D& Command)
{
	const AssetCommandPlan_D* const plan = Host.GetPlan(Command.Ticket);
	if (plan == nullptr)
	{
		return Host.GetState && Host.GetState(Command.Ticket) == assets::AssetCommandState_E::Forgotten;
	}
	Command.Ticket = 0u;
	Command.Plan = *plan;
	EditorDialog_D* const shown = Command.Dialog != 0u ? Queue.Find(Command.Dialog) : nullptr;
	const bool bAsks = Command.bConfirmed
		? !Command.Plan.Refusals.empty() || AsksToSave(Command.Command, Command.Plan)
		: AsksSomething(Command.Command, Command.Plan, *Host.View);
	if ((shown == nullptr || Command.bWaits) && !bAsks)
	{
		const bool bOld = Command.Revision != Host.View->GetRevision()
			|| Command.DocumentStamp != GetDocumentStamp(Host, Command.Command);
		if (bOld && Command.Replans < assets::kMaxReplans)
		{
			++Command.Replans;
			RequestPlan(Host, Command);
			return false;
		}
		Host.Submit(Command.Command);
		return true;
	}
	Command.bPlanned = true;
	Command.Changes = DescribeChanges(Command.AskedFiles, ReadAskedFiles(*Host.View, Command.Command));
	const bool bWaited = std::exchange(Command.bWaits, false);
	const CsvPreview_D csv =
		Command.Plan.Csv && Host.DescribeCsv ? Host.DescribeCsv(*Command.Plan.Csv) : CsvPreview_D {};
	EditorDialog_D dialog = Command.bConfirmed && !Command.Plan.Refusals.empty()
		? MakeRefusedDialog(Command.Command, Command.Plan, *Host.View)
		: MakeCommandDialog(Command.Command, Command.Plan, *Host.View, csv);
	if (shown != nullptr && !bWaited)
	{
		KeepChanges(*shown, *Host.View, dialog);
	}
	UpdateCommandDialog(Command.Command, Command.Plan, dialog);
	TellChanges(Command.Changes, dialog);
	if (shown == nullptr)
	{
		Ask(Queue, Command, std::move(dialog));
		return false;
	}
	*shown = std::move(dialog);
	return false;
}

void CommandDialogs_T::Update (const CommandDialogsHost_H& Host, DialogQueue_T& Queue)
{
	FString before = std::exchange(Preparing, {});
	if (Host.View == nullptr)
	{
		for (const Command_D& command : Commands)
		{
			Queue.Drop(command.Dialog);
		}
		Commands.clear();
	}
	while (!Commands.empty())
	{
		Command_D& command = Commands.front();
		if (command.bAnswered)
		{
			std::optional<SAssetCommand> answered = std::move(command.Answered);
			const bool bSaves = answered && answered->Options.bSaveDirty && !command.Command.Options.bSaveDirty;
			const bool bMore = answered && TakesMoreAlong(command.Command, *answered);
			const bool bConfirmed = command.bConfirmed || bMore;
			if (command.bWaits)
			{
				Cancelled = DescribeCancelled(command.Command, *Host.View);
			}
			Commands.pop_front();
			if (bSaves || bMore)
			{
				// It may ask something else, now that this is said.
				Command_D& again = Commands.emplace_front();
				again.Command = std::move(*answered);
				again.bConfirmed = bConfirmed;
			}
			else if (answered && !answered->Items.empty())
			{
				Host.Submit(std::move(*answered));
			}
			continue;
		}
		if (!command.bPlanned && command.Ticket == 0u)
		{
			command.Asked = Host.Seconds;
			NameFolderCopy(*Host.View, command.Command);
			command.AskedFiles = ReadAskedFiles(*Host.View, command.Command);
			RequestPlan(Host, command);
		}
		if (command.Ticket != 0u && TakePlan(Host, Queue, command))
		{
			Queue.Drop(command.Dialog);
			Commands.pop_front();
			continue;
		}
		EditorDialog_D* const shown = Queue.Find(command.Dialog);
		if (command.Ticket == 0u && shown != nullptr && !command.bConfirmed)
		{
			// One plan at a time: while the registry moves on, the next is asked for when the last is there.
			const bool bMoved = command.Revision != Host.View->GetRevision() && Host.Seconds >= command.Rests;
			if (command.bStale || bMoved || command.DocumentStamp != GetDocumentStamp(Host, command.Command))
			{
				command.Rests = bMoved ? Host.Seconds + kRestSeconds : command.Rests;
				RequestPlan(Host, command);
			}
			shown->bBusy = command.Ticket != 0u;
		}
		else if (shown == nullptr && !command.bPlanned && Host.Seconds - command.Asked > kPatienceSeconds)
		{
			EditorDialog_D dialog;
			dialog.Title = MakeTitle(command.Command, *Host.View);
			dialog.Text = FString::Format("Preparing: {}", dialog.Title);
			dialog.Buttons = { { kCancel } };
			dialog.bBusy = true;
			dialog.bWaits = true;
			command.bWaits = true;
			Ask(Queue, command, std::move(dialog));
		}
		else if (shown == nullptr && !command.bPlanned && Host.Seconds - command.Asked > kQuietSeconds)
		{
			Preparing = !before.IsEmpty()
				? std::move(before)
				: FString::Format("Preparing: {}", MakeTitle(command.Command, *Host.View));
		}
		return;
	}
}
}
