#include "Assets/Meta/AssetCommandPlanners.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Browsing/PickerQuery.h"
#include "Assets/Discovery/MountScanner.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Discovery/ScanTypes.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/DocumentWriters.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/MigrateModels.h"
#include "Assets/Meta/ReferenceRewriter.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Pipeline/RuleTypes.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/ReferenceCandidates.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Platform/FileSystem.h"
#include "Reflect/Csv.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/DocumentIO.h"
#include "Reflect/TypeRegistry.h"


#if FRT_WITH_DEV_TOOLS
// The planners of the commands that change what refers to what.
namespace frt::assets
{
namespace
{
using reflect::CDataTree;
using reflect::CDataTreeEdit;
using unicode::ToDisplayText;

constexpr FStringLiteral kAssetKey = "$asset";
constexpr FStringLiteral kNoteKey = "$note";
constexpr FStringLiteral kRemapKey = "Remap";
constexpr FStringLiteral kRenamedKey = "Renamed";
constexpr FStringLiteral kOverridesKey = "Overrides";
// Where the field path of a reference that stands in a meta begins (ApplySubAssetOverrides).
constexpr FStringLiteral kMetaField = "SubAssets.";
constexpr FStringLiteral kRemapField = "SubAssets.Remap.";
constexpr FStringLiteral kBaseField = "base";
constexpr FStringLiteral kMaterialKind = "material:";
constexpr FStringLiteral kRowKind = "row:";
constexpr FStringLiteral kVariantKind = "variant:";
constexpr FStringLiteral kTwoRoots = "These files are in engine and project: do it in two steps";
constexpr FStringLiteral kCodeUnread = "the source code has not been read yet: it may still name what would go";
constexpr FStringLiteral kCodeNotListed = "The source code has not been read yet: what it names is not listed.";
constexpr FStringLiteral kNewerEngine = "a newer engine wrote it: this one does not write it";
constexpr FStringLiteral kChanged = "it has changed since it was read: try again";
// How many names a sentence has before "and 12 more".
constexpr size_t kMaxNamed = 5u;
// What leads to a file that is made from another one, or not ready before it.
constexpr EDepFlags kNeeds = EDepFlags::Hard | EDepFlags::Build;

// "'a', 'b' and 3 more".
[[nodiscard]] FString ListNames (std::span<const FString> Names)
{
	FString list;
	for (size_t index = 0u; index < std::min(Names.size(), kMaxNamed); ++index)
	{
		list += list.IsEmpty() ? "" : ", ";
		list += FString::Format("'{}'", ToDisplayText(Names[index]));
	}
	if (Names.size() > kMaxNamed)
	{
		list += FString::Format(" and {} more", Names.size() - kMaxNamed);
	}
	return list;
}

template <typename T>
void AddOnce (std::vector<T>& List, T Value)
{
	if (std::ranges::find(List, Value) == List.end())
	{
		List.push_back(std::move(Value));
	}
}

// The same of names and paths, of which two that differ in case alone are one.
void AddNameOnce (std::vector<FString>& List, FStringView Name)
{
	if (std::ranges::none_of(List, [Name] (const FString& Other) { return EqualPortable(Other, Name); }))
	{
		List.emplace_back(Name);
	}
}

// The name of a type as a person knows it: "Texture", "table of WeaponRow".
[[nodiscard]] FString DescribeType (const CRegistryView& View, const SAssetData& Asset)
{
	const reflect::TypeId row = View.GetRowType(Asset.Record);
	return row != reflect::InvalidTypeId
		? FString::Format("table of {}", GetShortTypeName(GetTypeName(row)))
		: FString(GetShortTypeName(GetTypeName(Asset.Type)));
}

[[nodiscard]] bool IsRowType (reflect::TypeId Type)
{
	const reflect::STypeInfo* const type = reflect::CTypeRegistry::Get().Get(Type);
	return type != nullptr && type->Role == reflect::ETypeRole::TableRow;
}

// Every well-formed reference in the tree at Node, at any depth; what a `$note` holds is none.
void ForEachReference (reflect::HDataNode Node, TFunctionRef<void(const SArchiveRef&)> Visit)
{
	if (Node.IsMap())
	{
		SArchiveRef reference;
		if (Node.FindChild(kAssetKey) && reflect::ReadAssetRefNode(Node, reference) && !reference.IsNull())
		{
			Visit(reference);
		}
	}
	if (Node.IsMap() || Node.IsSequence())
	{
		for (const reflect::SDataChild& child : Node.GetChildren())
		{
			if (child.Key != kNoteKey.View())
			{
				ForEachReference(child.Value, Visit);
			}
		}
	}
}

// Whether anything in the tree at Node refers to Asset, a record without a part or a row: a reference by a GUID that it has or
// had, or a text that is its path or its name.
[[nodiscard]] bool RefersTo (const CRegistryView& View, reflect::HDataNode Node, SRecordId Asset)
{
	if (Node.IsScalar())
	{
		return FindByReferenceText(View, Node.GetText()) == Asset;
	}
	SArchiveRef reference;
	if (Node.IsMap() && Node.FindChild(kAssetKey) && reflect::ReadAssetRefNode(Node, reference) && !reference.IsNull()
		&& View.Find(SAssetId { reference.Id.Guid, 0u }) == Asset)
	{
		return true;
	}
	if (Node.IsMap() || Node.IsSequence())
	{
		for (const reflect::SDataChild& child : Node.GetChildren())
		{
			if (child.Key != kNoteKey.View() && RefersTo(View, child.Value, Asset))
			{
				return true;
			}
		}
	}
	return false;
}


/**
 * What the planners of this file share: the assets that a command names, who refers to them, and the files that are written.
 * A path that it gives or takes is a mount path. Refuse says why the command cannot run; a planner goes on after one, so that a
 * person hears every reason at once.
 */
class ReferencePlanner_T
{
public:
	ReferencePlanner_T (const PlanContext_H& InContext, const SAssetCommand& InCommand, AssetCommandPlan_D& InOut)
		: Context(InContext)
		, Command(InCommand)
		, Out(InOut)
	{}

protected:
	using Needed_T = std::unordered_map<uint32, bool>;   // FindNeeded


	// A meta as it is on disk, to be changed.
	struct Meta_D
	{
		FString Path;
		SAssetMeta Meta;
		hash::SContentHash Hash;
		bool bCommented = false;
	};


	// One edge that leads to an asset, with the file that it stands in.
	struct Use_D
	{
		SRecordId Owner;
		FString File;
		SDependencyView Edge;   // its texts are the view's
	};


	// False, with the reason, in a process that writes no files there.
	[[nodiscard]] bool IsReady ()
	{
		if (Context.View == nullptr || Context.Mounts == nullptr)
		{
			Refuse({}, "the assets are still being read");
		}
		else if (Context.Writer == nullptr)
		{
			Refuse({}, "this process writes no files there");
		}
		return Out.Refusals.empty();
	}

	void Refuse (FStringView Subject, FString Message, uint32 Code = 0u)
	{
		SDiagnostic problem;
		if (Context.Writer != nullptr)
		{
			problem = MakeProblem(*Context.Writer, ESeverity::Error, Code, Subject, std::move(Message));
		}
		else
		{
			problem.Severity = ESeverity::Error;
			problem.Code = Code;
			problem.Subject = FString(Subject);
			problem.Message = std::move(Message);
		}
		Out.Refusals.push_back(std::move(problem));
	}

	void Note (FString Sentence) { AddOnce(Out.Notes, std::move(Sentence)); }

	// That a document which may refer to one of Targets cannot be read, but for Targets themselves.
	void NoteUnread (std::span<const FString> Targets)
	{
		FString unread = DescribeUnreadDocuments(*Context.View, Targets, [&Targets] (FStringView Path)
		{
			return std::ranges::any_of(Targets, [Path] (const FString& Target) { return Target == Path; });
		});
		if (!unread.IsEmpty())
		{
			Note(std::move(unread));
		}
	}

	// Ends a plan: True when nothing refuses it.
	[[nodiscard]] bool End ()
	{
		if (Out.Refusals.empty())
		{
			// Said here, since the plan may still wait for an answer, and whoever gives it saves them first.
			for (const SAssetOpStep& step : Out.Op.Steps)
			{
				if (std::ranges::find(Context.DirtyDocuments, step.Path) != Context.DirtyDocuments.end())
				{
					AddOnce(Out.DirtyDocuments, step.Path);
				}
			}
		}
		if (Out.Refusals.empty() && !Commented.empty())
		{
			Note(DescribeLostComments(Commented));
		}
		std::ranges::sort(Out.LeftBehind);
		const auto left = std::ranges::unique(Out.LeftBehind);
		Out.LeftBehind.erase(left.begin(), left.end());
		return Out.Refusals.empty();
	}

	// ---- What is there ----

	[[nodiscard]] const CRegistryView& View () const { return *Context.View; }

	[[nodiscard]] std::optional<SAssetData> FindAsset (const SAssetId& Id) const
	{
		const std::optional<SRecordId> record = Id.IsValid() ? View().Find(Id) : std::nullopt;
		return record.has_value() ? GetData(*record) : std::nullopt;
	}

	[[nodiscard]] std::optional<SAssetData> GetData (SRecordId Record) const
	{
		SAssetData data;
		return View().GetRecord(Record, data) ? std::optional(std::move(data)) : std::nullopt;
	}

	// The asset that a sub-asset or a row belongs to, or the asset itself.
	[[nodiscard]] std::optional<SAssetData> GetOwnerData (SRecordId Record) const
	{
		return GetData(View().GetOwner(Record));
	}

	// Whether Id's asset is there, and not only another one that took its place; else refused.
	[[nodiscard]] bool CheckThere (const SAssetId& Id)
	{
		FString gone = ExplainGoneAsset(View(), Id.Guid);
		const bool bThere = gone.IsEmpty();
		if (!bThere)
		{
			Refuse({}, std::move(gone));
		}
		return bThere;
	}

	// An item's asset, which has to be a whole one; nullopt: refused.
	[[nodiscard]] std::optional<SAssetData> FindWholeAsset (const SAssetId& Id)
	{
		return CheckThere(Id) ? FindWholeAssetNow(Id) : std::nullopt;
	}

	// The same of what is to take a place: the one that Id finds now, by an alias too.
	[[nodiscard]] std::optional<SAssetData> FindWholeAssetNow (const SAssetId& Id)
	{
		std::optional<SAssetData> asset = FindAsset(Id);
		if (!asset.has_value())
		{
			Refuse({}, FString::Format("the asset {} is not here any more", Id.Guid.ToString()));
		}
		else if (asset->Record.IsSubEntry())
		{
			Refuse(
				asset->MountPath,
				FString::Format(
					"'{}' is a part of its file: this is done with whole assets", ToDisplayText(asset->MountPath)));
			asset.reset();
		}
		return asset;
	}

	// Whether the labels of the file are known: a source that waits for its tool, or that could not be read, has none.
	[[nodiscard]] bool KnowsLabels (const SAssetData& Asset) const
	{
		const std::optional<SStoredFile> stored = FindStoredFile(View(), Asset.MountPath);
		return stored.has_value() && stored->ImportStatus == EImportStatus::Analyzed
			&& !HasAnyFlags(stored->Flags, ERecordFlags::LabelsPending);
	}

	// Whether this command writes the files of the mount that MountPath lies in.
	[[nodiscard]] bool CanWrite (FStringView MountPath) const
	{
		return ResolveIn(*Context.Writer, MountPath).has_value() && Context.Writer->FindProvider(MountPath) != nullptr;
	}

	// The same for what lies in Folder, which may be the mount itself.
	[[nodiscard]] bool CanWriteIn (FStringView Folder) const { return CanWrite(FString::Format("{}/_", Folder)); }

	// ---- Who refers to it ----

	// The uses of the asset, or of the sub-asset or row, that stand in other files.
	[[nodiscard]] std::vector<Use_D> FindUses (SRecordId Record) const
	{
		std::vector<Use_D> uses;
		const SRecordId owner = View().GetOwner(Record);
		View().ForEachReferencer(
			Record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge) { AddEdge(uses, Edge, owner); });
		return uses;
	}

	// The uses of a sub-asset or row in its own file that somebody wrote there: a row names another, a model's meta has it use one
	// of its materials for another. That a model uses its own by itself is none.
	[[nodiscard]] std::vector<Use_D> FindOwnUses (SRecordId Part) const
	{
		std::vector<Use_D> uses;
		const SRecordId owner = View().GetOwner(Part);
		const bool bTable = View().GetRowType(owner) != reflect::InvalidTypeId;
		View().ForEachReferencer(Part, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			if (View().GetOwner(Edge.From) == owner && (bTable || Edge.bGuidTarget))
			{
				AddEdge(uses, Edge, SRecordId {});
			}
		});
		return uses;
	}

	// Every edge of the registry that Concerns says yes to: for what leads to nothing, which nobody lists.
	[[nodiscard]] std::vector<Use_D> FindEdges (TFunctionRef<bool(const SDependencyView&)> Concerns) const
	{
		std::vector<Use_D> uses;
		View().ForEachRecord([&] (SRecordId Record)
		{
			View().ForEachDependency(Record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
			{
				if (Concerns(Edge))
				{
					AddEdge(uses, Edge, SRecordId {});
				}
			});
		});
		return uses;
	}

	void AddEdge (std::vector<Use_D>& Uses, const SDependencyView& Edge, SRecordId Except) const
	{
		const SRecordId owner = View().GetOwner(Edge.From);
		if (owner == Except)
		{
			return;
		}
		if (std::optional<SAssetData> data = GetData(owner))
		{
			Uses.push_back(Use_D { owner, std::move(data->MountPath), Edge });
		}
	}

	// The label that the text of an edge by path names, "/Project/Hero.gltf#mesh:Body"; empty: the whole file.
	[[nodiscard]] FStringView GetLabelOfPath (const SDependencyView& Edge) const
	{
		return !Edge.bGuidTarget && !Edge.bNameTarget ? GetLabelOfPath(Edge.TargetPath) : FStringView();
	}

	[[nodiscard]] FStringView GetLabelOfPath (FStringView Text) const
	{
		// A file's name may have a '#' as well: the label begins behind the first one before which there is a file.
		for (uint32 at = Text.Find('#'); at != FStringView::NotFound && at + 1u < Text.Len();)
		{
			if (View().FindByPath(Text.Left(at)).has_value())
			{
				return Text.RightChop(at + 1u);
			}
			const uint32 next = Text.RightChop(at + 1u).Find('#');
			at = next == FStringView::NotFound ? next : at + 1u + next;
		}
		return {};
	}

	// Whether New has an entry of just this id: one that it finds by an id which the entry had before does not count.
	[[nodiscard]] bool HasEntry (const SAssetData& New, uint64 SubId) const
	{
		const std::optional<SAssetData> entry = FindAsset(SAssetId { New.Id.Guid, SubId });
		return entry.has_value() && entry->Id == SAssetId { New.Id.Guid, SubId };
	}

	/**
	 * What Edge, which leads to an asset or into it, leads to when New stands in that asset's place: New itself, or the
	 * sub-asset or row of it that has the id, the label or the key; nullopt: New has none.
	 */
	[[nodiscard]] std::optional<SRecordId> FindCounterpart (const SDependencyView& Edge, const SAssetData& New) const
	{
		std::optional<SRecordId> found = New.Record;
		if (Edge.bNameTarget)
		{
			const SStringSplit split = Edge.TargetPath.SplitLast('#');
			found = split.bFound ? View().FindRowRedirected(New.Record, split.Right) : found;
		}
		else if (Edge.bGuidTarget)
		{
			found = Edge.TargetId.SubId != 0u ? View().Find(SAssetId { New.Id.Guid, Edge.TargetId.SubId }) : found;
		}
		else if (const FStringView label = GetLabelOfPath(Edge); !label.IsEmpty())
		{
			found = View().FindByPath(FString::Format("{}#{}", New.MountPath, label));
		}
		const bool bPart = Edge.TargetSub != 0u;
		return found.has_value() && View().GetOwner(*found) == New.Record && found->IsSubEntry() == bPart
			? found
			: std::nullopt;
	}

	/**
	 * What Asset is made from or loaded with, and what that needs in its turn, by record, Asset itself among it. A material that is
	 * based on one of a model is made from the model's source: not from the files that the model's meta has it use for its
	 * materials, among which the material itself is, once it was extracted. So a file is needed for its source alone (false), or
	 * for all that it uses (true). Successors: the assets that go, and those that take their places.
	 */
	[[nodiscard]] Needed_T FindNeeded (SRecordId Asset, const std::map<uint32, SRecordId>& Successors = {}) const
	{
		Needed_T needed;
		std::vector<std::pair<SRecordId, bool>> next;
		const auto add = [&needed, &next] (SRecordId Record, bool bAll)
		{
			const auto [found, bNew] = needed.try_emplace(Record.Value, bAll);
			if (bNew || (bAll && !found->second))
			{
				found->second = bAll;
				next.emplace_back(Record, bAll);
			}
		};
		add(Asset, true);
		while (!next.empty())
		{
			const auto [record, bAll] = next.back();
			next.pop_back();
			if (const auto successor = Successors.find(record.Value); successor != Successors.end())
			{
				add(successor->second, bAll);
				continue;
			}
			View().ForEachDependency(record, EDepFlags {}, EDepFlags::Unresolved, [&] (const SDependencyView& Edge)
			{
				// What a file has of its own says nothing of what it needs it for.
				if (Edge.To.IsValid() && View().GetOwner(Edge.To) != record && IsNeededBy(Edge, bAll))
				{
					const bool bBase = HasAnyFlags(Edge.Flags, EDepFlags::Build) && Edge.FieldPath == kBaseField.View();
					add(View().GetOwner(Edge.To), !bBase);
				}
			});
		}
		return needed;
	}

	// Whether the file that Edge stands in needs what it leads to; bAll: as FindNeeded has it of the file.
	[[nodiscard]] static bool IsNeededBy (const SDependencyView& Edge, bool bAll)
	{
		return HasAnyFlags(Edge.Flags, kNeeds) && (bAll || !Edge.FieldPath.StartsWith(kRemapField.View()));
	}

	void AddUse (const Use_D& Use)
	{
		if (std::optional<SAssetData> user = GetData(Use.Edge.From))
		{
			const AssetUseKind_E kind = HasAnyFlags(Use.Edge.Flags, EDepFlags::Row) || IsNameOfRow(Use.Edge)
					? AssetUseKind_E::Row
				: Use.Edge.bGuidTarget || Use.Edge.bNameTarget ? AssetUseKind_E::Reference
				: AssetUseKind_E::Path;
			Out.Uses.push_back(AssetUse_D { user->Id, std::move(user->MountPath), FString(Use.Edge.FieldPath), kind });
		}
	}

	void AddUse (const CodeUse_D& Use)
	{
		Out.Uses.push_back(
			AssetUse_D { {}, Use.File, FString::Format("{}:{}", Use.Line, Use.Column), AssetUseKind_E::Code });
	}

	// Each use once, by the names of the users: the edges of a view have no order.
	void SortUses ()
	{
		const auto getKey = [] (const AssetUse_D& Use)
		{
			return std::tuple(Use.Kind == AssetUseKind_E::Code, Use.UserPath.View(), Use.Where.View(), Use.Kind);
		};
		std::ranges::stable_sort(
			Out.Uses, [&getKey] (const AssetUse_D& A, const AssetUse_D& B) { return getKey(A) < getKey(B); });
		const auto same = std::ranges::unique(
			Out.Uses, [&getKey] (const AssetUse_D& A, const AssetUse_D& B) { return getKey(A) == getKey(B); });
		Out.Uses.erase(same.begin(), same.end());
	}

	[[nodiscard]] static bool IsNameOfRow (const SDependencyView& Edge)
	{
		return Edge.bNameTarget && Edge.TargetPath.Contains('#');
	}

	[[nodiscard]] bool IsAsRead (std::optional<uint32> Row) const
	{
		SFileData file;
		return !Row.has_value() || !View().GetFile(*Row, file) || IsAsRead(file);
	}

	// Whether the file is still the one that the registry read; true as well when it is gone.
	[[nodiscard]] bool IsAsRead (const SFileData& File) const
	{
		const std::optional<std::filesystem::path> path = Context.Mounts->FromMountPath(File.MountPath);
		const std::optional<platform::SFileStat> stat = path.has_value() ? platform::Stat(*path) : std::nullopt;
		return !stat.has_value() || (stat->Size == File.Size && stat->LastWriteTime == File.MTime);
	}

	// Whether old ids of the asset at MountPath are kept in an id ledger.
	[[nodiscard]] bool HasLedger (FStringView MountPath) const
	{
		return Context.Rules != nullptr && Context.Rules->GetSafety(GetMountNameOf(MountPath)).bIdLedger;
	}

	// The id ledger gets from the registry what is about to go with the file Row (KeepRetiredIds): what the registry has not read
	// from it yet would be lost. Refuses then.
	void CheckKnownToLedger (FStringView MountPath, std::optional<uint32> Row)
	{
		SFileData file;
		if (HasLedger(MountPath) && Row.has_value() && View().GetFile(*Row, file) && !IsAsRead(file))
		{
			Refuse(
				MountPath,
				FString::Format(
					"'{}' has changed and is not read again yet: try again", ToDisplayText(file.MountPath)));
		}
	}

	// ---- What is written ----

	// The meta of the file at Source, to be changed; nullopt, with the reason: there is none that this engine may write.
	[[nodiscard]] std::optional<Meta_D> ReadMeta (FStringView Source, FString& OutWhy) const
	{
		const std::optional<uint32> row = View().FindMetaOfSource(Source);
		SFileData file;
		if (!row.has_value() || !View().GetFile(*row, file))
		{
			OutWhy = "it has no meta yet";
			return std::nullopt;
		}
		Meta_D meta { FString(file.MountPath), {}, {}, false };
		const std::optional<FString> bytes = ReadBytes(meta.Path);
		if (!bytes.has_value())
		{
			OutWhy = FString::Format("'{}' cannot be read", ToDisplayText(meta.Path));
			return std::nullopt;
		}
		SMetaParseResult parsed;
		ParseMeta(*bytes, parsed);
		if (parsed.State != EMetaParseState::Ok || parsed.bNewerFormat)
		{
			const auto why = std::ranges::find(parsed.Diagnostics, Meta004, &SDiagnostic::Code);
			OutWhy = parsed.bNewerFormat ? FString::Format("'{}': {}", ToDisplayText(meta.Path), kNewerEngine)
				: FindConflictLine(*bytes) != 0u
					? FString::Format(
						"{} has merge conflicts: resolve them first", ToDisplayText(GetMountPathLeaf(meta.Path)))
				: FString::Format(
					"'{}' is broken: {}", ToDisplayText(meta.Path),
					why != parsed.Diagnostics.end() ? why->Message : FString("it cannot be read"));
			return std::nullopt;
		}
		const std::optional<SRecordId> record = View().FindByPath(Source);
		if (const std::optional<SAssetData> asset = record.has_value() ? GetData(*record) : std::nullopt;
			asset.has_value() && asset->Id.Guid != parsed.Meta.Guid)
		{
			// Whatever is planned from the one that the registry knows would be said of the other.
			OutWhy = FString::Format(
				"'{}' has another GUID than the asset: it was changed, or two files have one GUID",
				ToDisplayText(meta.Path));
			return std::nullopt;
		}
		meta.Meta = std::move(parsed.Meta);
		meta.Hash = hash::HashContent(bytes->View().AsBytes());
		meta.bCommented = HasTextComments(*bytes);
		return meta;
	}

	/**
	 * The reason why Key of the meta's `SubAssets` takes no line: something else than a map stands there, and what was meant by
	 * it only a person knows. Empty: it takes one.
	 */
	[[nodiscard]] static FString ExplainNoMap (const SAssetMeta& Meta, FStringView Key)
	{
		const reflect::HDataNode node = Meta.SubAssets.GetRoot().FindChild(Key);
		return !node.IsValid() || node.IsMap() || node.IsNull()
			? FString()
			: FString::Format("'SubAssets.{}' in its meta is no map: mend it by hand", Key);
	}

	[[nodiscard]] std::optional<FString> ReadBytes (FStringView MountPath) const
	{
		const std::optional<std::filesystem::path> path = Context.Mounts->FromMountPath(MountPath);
		FString bytes;
		const bool bRead = path.has_value()
			&& platform::ReadFileChunksStable(*path, [&bytes] (std::span<const uint8> Chunk)
		{
			bytes += FStringView(reinterpret_cast<const char*>(Chunk.data()), static_cast<uint32>(Chunk.size()));
		}) == platform::EStableRead::Stable;
		return bRead ? std::optional(std::move(bytes)) : std::nullopt;
	}

	// Text for the file at Path in place of the bytes of that hash (not valid: of no file). Nothing if it holds them already.
	[[nodiscard]] static bool AddWrite (
		FStringView Path,
		FStringView Text,
		const hash::SContentHash& Prior,
		std::vector<SAssetOpStep>& OutSteps,
		FString& OutWhy)
	{
		if (Prior.IsValid() && hash::HashContent(Text.AsBytes()) == Prior)
		{
			return true;
		}
		SAssetOpStep step = MakeStep(EAssetOpStep::WriteFile, Path);
		step.Bytes.assign(Text.AsBytes().begin(), Text.AsBytes().end());
		step.Prior = Prior.IsValid() ? EAssetOpPrior::Holds : EAssetOpPrior::Absent;
		step.PriorHash = Prior;
		if (!FitsOpJournalFrame(step))
		{
			OutWhy = FString::Format("'{}' is too large for an operation", ToDisplayText(Path));
			return false;
		}
		OutSteps.push_back(std::move(step));
		return true;
	}

	[[nodiscard]] static bool AddMeta (const Meta_D& Meta, std::vector<SAssetOpStep>& OutSteps, FString& OutWhy)
	{
		FString text;
		SDiagnostic error;
		if (!EmitMeta(Meta.Meta, text, &error))
		{
			OutWhy = FString::Format("'{}' cannot be written: {}", ToDisplayText(Meta.Path), error.Message);
			return false;
		}
		return AddWrite(Meta.Path, text, Meta.Hash, OutSteps, OutWhy);
	}

	// The file at Path goes to the trash. Its hash is what the registry knows of it, while it is still that file; else whoever
	// makes the operation reads it.
	[[nodiscard]] SAssetOpStep MakeTrash (FStringView Path) const
	{
		SAssetOpStep step = MakeStep(EAssetOpStep::Trash, Path);
		const std::optional<std::filesystem::path> absolute = Context.Mounts->FromMountPath(Path);
		const std::optional<platform::SFileStat> stat = absolute.has_value() ? platform::Stat(*absolute) : std::nullopt;
		const std::optional<uint32> row = View().FindFileExact(Path);
		SFileData file;
		if (stat.has_value() && row.has_value() && View().GetFile(*row, file) && file.Size == stat->Size
			&& file.MTime == stat->LastWriteTime)
		{
			step.Hash = file.ContentHash;
		}
		return step;
	}

	/**
	 * Changes the references in the file at Path, in its meta where bInMeta says that some stand there, and in the file itself
	 * where bInFile does. All or nothing: false, with the reason, when one of the two cannot be written, holds something that no
	 * change can be made to, or may hold a reference that nobody has looked at: a change of a whole asset would change it too.
	 */
	[[nodiscard]] bool Rewrite (
		const FString& Path,
		std::span<const ReferenceChange_D> Changes,
		bool bInMeta,
		bool bInFile,
		std::vector<SAssetOpStep>& OutSteps,
		FString& OutWhy)
	{
		std::vector<SAssetOpStep> steps;
		std::vector<FString> commented;
		std::vector<FString> left;
		if (std::ranges::any_of(Changes, &ReferenceChange_D::bWholeAsset)
			&& ((bInFile && !IsAsRead(View().FindFile(Path))) || (bInMeta && !IsAsRead(View().FindMetaOfSource(Path)))))
		{
			OutWhy = FString(kChanged);
			return false;
		}
		if (bInMeta)
		{
			std::optional<Meta_D> meta = ReadMeta(Path, OutWhy);
			if (!meta.has_value())
			{
				return false;
			}
			CDataTreeEdit edit(meta->Meta.SubAssets);
			if (RewriteReferences(edit, Changes, left))
			{
				if (!edit.Finish(meta->Meta.SubAssets) || !AddMeta(*meta, steps, OutWhy))
				{
					return false;
				}
				if (meta->bCommented)
				{
					commented.push_back(meta->Path);
				}
			}
		}
		if (bInFile && !RewriteDocument(Path, Changes, steps, commented, left, OutWhy))
		{
			return false;
		}
		if (!left.empty())
		{
			OutWhy = FString::Format("what stands at '{}' is no reference that can be changed", left.front());
			return false;
		}
		std::ranges::move(steps, std::back_inserter(OutSteps));
		std::ranges::move(commented, std::back_inserter(Commented));
		return true;
	}

	/**
	 * The reference to Record that a file gets. A sub-asset whose label leads to another one is named by the label that it had
	 * first, whose id it has: the native id, which MakeReference writes of such a one, does not say of what kind it is, and the
	 * `base:` of a material takes none.
	 */
	[[nodiscard]] SArchiveRef MakeReferenceTo (SRecordId Record) const
	{
		SArchiveRef reference = MakeReference(View(), Record);
		const std::optional<SAssetData> owner = GetOwnerData(Record);
		if (reference.Id.SubId == 0u || !reference.Sub.IsEmpty() || reference.IsRow() || !owner.has_value())
		{
			return reference;
		}
		FString why;
		const std::optional<Meta_D> meta = ReadMeta(owner->MountPath, why);
		const reflect::HDataNode renamed =
			meta.has_value() ? meta->Meta.SubAssets.GetRoot().FindChild(kRenamedKey) : reflect::HDataNode();
		for (const reflect::SDataChild& entry : renamed.GetChildren())
		{
			const std::optional<FStringView> old = entry.Value.AsText();
			if (old.has_value() && MakeSubId(*old) == reference.Id.SubId)
			{
				return SArchiveRef::MakeSub(owner->Id.Guid, *old, owner->MountPath);
			}
		}
		return reference;
	}

	/**
	 * The reason why the file that Edge stands in cannot get another reference in its place; empty: it can. Only a reference
	 * by GUID can be written, and only where a document or a meta holds it.
	 */
	[[nodiscard]] static FString ExplainUnwritable (FStringView File, const SDependencyView& Edge)
	{
		const auto hasExtension = [File] (FStringView Extension)
		{
			return File.EndsWith<ESearchCase::IgnoreCase>(Extension);
		};
		if (Edge.bGuidTarget && (IsDocumentPath(File) || StandsInMeta(Edge)))
		{
			return {};
		}
		if (hasExtension(".csv"))
		{
			return "a CSV table is changed in a spreadsheet or a text editor";
		}
		if (hasExtension(".gltf") || hasExtension(".glb"))
		{
			return "the model names it by its path: change it in the tool that wrote the model";
		}
		return Edge.bGuidTarget ? "it is a file of an older format: `migrate documents` first"
			: Edge.bNameTarget ? "it names it by its name, not by a reference: pick it there"
			: "it names it by its path, not by a reference: pick it there";
	}

	[[nodiscard]] static bool StandsInMeta (const SDependencyView& Edge)
	{
		return Edge.bGuidTarget && Edge.FieldPath.StartsWith(kMetaField.View());
	}

	const PlanContext_H& Context;
	const SAssetCommand& Command;
	AssetCommandPlan_D& Out;
	std::vector<FString> Commented;   // files that are written and lose a `#` comment by it

private:
	[[nodiscard]] bool RewriteDocument (
		const FString& Path,
		std::span<const ReferenceChange_D> Changes,
		std::vector<SAssetOpStep>& OutSteps,
		std::vector<FString>& OutCommented,
		std::vector<FString>& OutLeft,
		FString& OutWhy) const
	{
		SDocumentRead document;
		SDiagnostic error;
		if (!ReadDocumentForWrite(*Context.Mounts, Path, document, &error))
		{
			OutWhy = error.Message;
			return false;
		}
		if (IsNewerDocument(document.Type, document.Tree.GetRoot()))
		{
			OutWhy = FString(kNewerEngine);
			return false;
		}
		CDataTreeEdit edit(document.Tree);
		if (!RewriteReferences(edit, Changes, OutLeft))
		{
			return true;
		}
		CDataTree tree;
		FString text;
		if (!edit.Finish(tree, &error) || !reflect::EmitDocument(tree, document.Route.Type, text, &error))
		{
			OutWhy = FString::Format("it cannot be written: {}", error.Message);
			return false;
		}
		if (HasTextComments(document.Bytes))
		{
			OutCommented.push_back(Path);
		}
		return AddWrite(Path, text, document.Hash, OutSteps, OutWhy);
	}
};


// ---------------- Consolidate ----------------


/**
 * "Replace with...": an asset goes, and another one takes over all by which it could be found, so that no referrer is written:
 * its GUID and those it took over itself, its path and its former ones, its name and its former ones.
 */
class ConsolidatePlanner_T : public ReferencePlanner_T
{
public:
	using ReferencePlanner_T::ReferencePlanner_T;

	[[nodiscard]] bool Plan ()
	{
		Out.Op = MakeOp("consolidate");
		if (!IsReady())
		{
			return false;
		}
		if (Context.CodeUses == nullptr)
		{
			Refuse({}, FString(kCodeUnread));
			return false;
		}
		ReadPairs();
		for (const Pair_D& pair : Pairs)
		{
			Successors.emplace(pair.Gone.Record.Value, Takers.at(pair.Taker).Asset.Record);
		}
		for (const Pair_D& pair : Pairs)
		{
			CheckPair(pair);
		}
		std::vector<FString> gone;
		for (const Pair_D& pair : Pairs)
		{
			TakeOver(pair);
			AddUsesOf(pair.Gone);
			gone.emplace_back(pair.Gone.MountPath);
		}
		NoteUnread(gone);
		SortUses();
		for (const uint32 record : TakerOrder)
		{
			FString why;
			const Taker_D& taker = Takers.at(record);
			if (taker.Meta.has_value() && !AddMeta(*taker.Meta, Out.Op.Steps, why))
			{
				Refuse(taker.Asset.MountPath, std::move(why));
			}
			Out.Op.PlannedGuids.push_back(taker.Asset.Id.Guid);
		}
		for (const Pair_D& pair : Pairs)
		{
			Out.Op.Steps.push_back(MakeTrash(pair.Gone.MountPath));
			if (pair.Meta.has_value())
			{
				Out.Op.Steps.push_back(MakeTrash(pair.Meta->Path));
				Out.Op.Steps.back().Hash = pair.Meta->Hash;
			}
		}
		return End();
	}

private:
	struct Pair_D
	{
		SAssetData Gone;
		std::optional<Meta_D> Meta;   // the gone one's
		uint32 Taker = InvalidRow;
	};


	struct Taker_D
	{
		SAssetData Asset;
		std::optional<Meta_D> Meta;
	};


	void ReadPairs ()
	{
		for (const AssetCommandItem_D& item : Command.Items)
		{
			std::optional<SAssetData> gone = FindWholeAsset(item.Asset);
			if (gone.has_value() && !item.With.IsValid())
			{
				Refuse(
					gone->MountPath,
					FString::Format("choose what takes the place of '{}'", ToDisplayText(gone->MountPath)));
				continue;
			}
			std::optional<SAssetData> taker = gone.has_value() ? FindWholeAssetNow(item.With) : std::nullopt;
			if (!taker.has_value())
			{
				continue;
			}
			if (!GoneRecords.insert(gone->Record.Value).second)
			{
				Refuse(
					gone->MountPath,
					FString::Format("two assets cannot take the place of '{}'", ToDisplayText(gone->MountPath)));
				continue;
			}
			Pair_D& pair = Pairs.emplace_back(Pair_D { std::move(*gone), std::nullopt, taker->Record.Value });
			FString why;
			pair.Meta = ReadMeta(pair.Gone.MountPath, why);
			if (!pair.Meta.has_value())
			{
				RefuseMeta(pair.Gone.MountPath, std::move(why));
			}
			if (Takers.contains(taker->Record.Value))
			{
				continue;
			}
			TakerOrder.push_back(taker->Record.Value);
			Taker_D& added = Takers[taker->Record.Value];
			added.Asset = std::move(*taker);
			added.Meta = ReadMeta(added.Asset.MountPath, why);
			if (!added.Meta.has_value())
			{
				RefuseMeta(added.Asset.MountPath, std::move(why));
			}
			else if (added.Meta->bCommented)
			{
				Commented.push_back(added.Meta->Path);
			}
		}
	}

	void RefuseMeta (const FString& MountPath, FString Why)
	{
		Refuse(MountPath, FString::Format("'{}' cannot be replaced: {}", ToDisplayText(MountPath), Why));
	}

	void CheckPair (const Pair_D& Pair)
	{
		const SAssetData& gone = Pair.Gone;
		const SAssetData& taker = Takers.at(Pair.Taker).Asset;
		const FString goneName = ToDisplayText(gone.MountPath);
		const FString takerName = ToDisplayText(taker.MountPath);
		if (GoneRecords.contains(Pair.Taker))
		{
			Refuse(
				gone.MountPath,
				gone.Record == taker.Record
					? FString::Format("'{}' cannot take its own place", goneName)
					: FString::Format("'{}' is to go itself: it cannot take the place of '{}'", takerName, goneName));
			return;
		}
		if (!CanWrite(gone.MountPath) || !CanWrite(taker.MountPath))
		{
			Refuse(gone.MountPath, FString(kTwoRoots));
			return;
		}
		if (gone.AssetType != taker.AssetType || gone.Type != taker.Type
			|| View().GetRowType(gone.Record) != View().GetRowType(taker.Record))
		{
			Refuse(
				gone.MountPath,
				FString::Format(
					"'{}' is a {}, and '{}' a {}: only an asset of the same type can take its place", goneName,
					DescribeType(View(), gone), takerName, DescribeType(View(), taker)));
			return;
		}
		if (FindNeeded(taker.Record, Successors).contains(gone.Record.Value))
		{
			Refuse(
				gone.MountPath,
				FString::Format("'{}' needs '{}' itself: it would refer to itself in its place", takerName, goneName));
			return;
		}
		CheckKnownToLedger(gone.MountPath, View().FindFile(gone.MountPath));
		CheckKnownToLedger(gone.MountPath, View().FindMetaOfSource(gone.MountPath));
		CheckCounterparts(gone, taker);
	}

	/**
	 * Whether the reference that Edge is, which leads to Part of Gone, finds the same in Taker. A GUID that was taken over leads
	 * on with the id of the part as it is said, and to an entry of just that id: Taker has to have one with the id of Part, and
	 * the reference has to say that. Where it says one that Part had before, only the id ledger still leads from it to Part's.
	 */
	[[nodiscard]] bool FindsItIn (
		const SAssetData& Taker,
		const SDependencyView& Edge,
		const SAssetData& Gone,
		const SAssetData& Part) const
	{
		if (!Edge.bGuidTarget)
		{
			return FindCounterpart(Edge, Taker).has_value();
		}
		return HasEntry(Taker, Part.Id.SubId)
			&& (Edge.TargetId.SubId == Part.Id.SubId
				|| (Edge.TargetId.Guid == Gone.Id.Guid && HasLedger(Gone.MountPath)));
	}

	// Whoever refers to a sub-asset or row of the one that goes has to find it in the other. What leads to nothing already is
	// no reason.
	void CheckCounterparts (const SAssetData& Gone, const SAssetData& Taker)
	{
		std::map<FString, FString> missing;   // the label, and somebody who refers to it
		std::map<FString, FString> before;    // the same of a part that is there, where the reference says an id that it had
		for (const Use_D& use : FindUses(Gone.Record))
		{
			if (GoneRecords.contains(use.Owner.Value) || use.Edge.TargetSub == 0u || !use.Edge.To.IsSubEntry())
			{
				continue;
			}
			if (const std::optional<SAssetData> part = GetData(use.Edge.To);
				part.has_value() && !FindsItIn(Taker, use.Edge, Gone, *part))
			{
				const bool bThere = use.Edge.bGuidTarget && HasEntry(Taker, part->Id.SubId);
				FString& user = (bThere ? before : missing)[part->Name];
				user = user.IsEmpty() || use.File < user ? use.File : user;
			}
		}
		for (const CodeUse_D& use : *Context.CodeUses)
		{
			const FStringView label = use.Resolved.Guid == Gone.Id.Guid && use.Resolved.SubId != 0u
				? GetLabelOfPath(use.Path)
				: FStringView();
			if (!label.IsEmpty() && !View().FindByPath(FString::Format("{}#{}", Taker.MountPath, label)).has_value())
			{
				missing.try_emplace(FString(label), FString::Format("{}:{}", use.File, use.Line));
			}
		}
		if (!before.empty())
		{
			const auto& [label, user] = *before.begin();
			Refuse(
				Gone.MountPath,
				FString::Format(
					"'{}' says an id that '{}' had before, which does not lead to it in '{}': replace the references first",
					ToDisplayText(user), ToDisplayText(label), ToDisplayText(Taker.MountPath)));
		}
		if (missing.empty())
		{
			return;
		}
		if (!KnowsLabels(Taker))
		{
			Refuse(
				Gone.MountPath,
				FString::Format(
					"what is in '{}' is not known yet: wait until it is imported", ToDisplayText(Taker.MountPath)));
			return;
		}
		FString list;
		size_t named = 0u;
		for (const auto& [label, user] : missing)
		{
			if (named++ < kMaxNamed)
			{
				const bool bOther = View().FindByPath(FString::Format("{}#{}", Taker.MountPath, label)).has_value();
				list += list.IsEmpty() ? "" : ", ";
				list += FString::Format(
					"'{}'{} ('{}' refers to it)", ToDisplayText(label), bOther ? ", which has another id there" : "",
					ToDisplayText(user));
			}
		}
		if (missing.size() > kMaxNamed)
		{
			list += FString::Format(" and {} more", missing.size() - kMaxNamed);
		}
		Refuse(Gone.MountPath, FString::Format("'{}' has nothing for {}", ToDisplayText(Taker.MountPath), list));
	}

	void TakeOver (const Pair_D& Pair)
	{
		Taker_D& taker = Takers.at(Pair.Taker);
		if (!Pair.Meta.has_value() || !taker.Meta.has_value())
		{
			return;
		}
		SAssetMeta& meta = taker.Meta->Meta;
		const auto addGuid = [&] (const SGuid& Guid)
		{
			if (Guid != meta.Guid)
			{
				AddOnce(meta.Aliases, Guid);
			}
		};
		addGuid(Pair.Meta->Meta.Guid);
		std::ranges::for_each(Pair.Meta->Meta.Aliases, addGuid);

		const auto addPath = [&] (const FString& Path)
		{
			if (!EqualPortable(Path, taker.Asset.MountPath))
			{
				AddNameOnce(meta.FormerPaths, Path);
			}
		};
		addPath(Pair.Gone.MountPath);
		std::ranges::for_each(Pair.Meta->Meta.FormerPaths, addPath);

		const FStringView alias = GetPrimaryAlias(Pair.Gone.AssetType, Pair.Gone.Type);
		if (alias.IsEmpty())
		{
			return;
		}
		const auto addName = [&] (FStringView Name)
		{
			if (!Name.IsEmpty() && !EqualPortable(Name, GetPrimaryName(View(), taker.Asset.Record)))
			{
				AddNameOnce(meta.FormerNames, Name);
				NoteOtherOwners(alias, Name, Pair.Gone, taker.Asset);
			}
		};
		addName(GetPrimaryName(View(), Pair.Gone.Record));
		std::ranges::for_each(Pair.Meta->Meta.FormerNames, addName);
	}

	// A former name that another asset has too finds that one, or nobody: NAME003, said before it is one. What the id ledger
	// keeps of others counts for nothing: the meta of the one that stays will have the name.
	void NoteOtherOwners (FStringView Alias, FStringView Name, const SAssetData& Gone, const SAssetData& Taker)
	{
		const SPrimaryNameMatch match = ResolvePrimaryName(GetTables(View()), Alias, Name);
		const uint32 owners = match.LiveCount + (match.Source == EFormerNameSource::Meta ? match.FormerCount : 0u);
		if (owners == 0u || (owners == 1u && match.Row == Gone.Record.Value))
		{
			return;
		}
		std::vector<FString> live;
		std::vector<FString> former;
		View().ForEachRecord([&] (SRecordId Record)
		{
			const std::optional<SAssetData> data = GetData(Record);
			if (!data.has_value() || Record == Taker.Record || GoneRecords.contains(Record.Value)
				|| !EqualPortable(GetPrimaryAlias(data->AssetType, data->Type), Alias))
			{
				return;
			}
			if (EqualPortable(GetPrimaryName(View(), Record), Name))
			{
				live.push_back(data->MountPath);
			}
			View().ForEachFormerName(Record, [&] (FStringView Former, EFormerNameSource Source, bool)
			{
				if (Source == EFormerNameSource::Meta && EqualPortable(Former, Name))
				{
					former.push_back(data->MountPath);
				}
			});
		});
		if (!live.empty())
		{
			Note(FString::Format(
				"The name '{}:{}' is that of {} now: it finds that asset, not '{}' (NAME003).", Alias, Name,
				ListNames(live), ToDisplayText(Taker.MountPath)));
		}
		else if (!former.empty())
		{
			Note(FString::Format(
				"The name '{}:{}' is also a former name of {}: it finds none of them until one drops it (NAME003).",
				Alias, Name, ListNames(former)));
		}
	}

	void AddUsesOf (const SAssetData& Gone)
	{
		for (const Use_D& use : FindUses(Gone.Record))
		{
			AddUse(use);
		}
		for (const CodeUse_D& use : *Context.CodeUses)
		{
			if (use.Resolved.Guid == Gone.Id.Guid)
			{
				AddUse(use);
			}
		}
		// What it is read together with stays: its buffer, its images.
		const auto leave = [&] (FStringView Path)
		{
			const std::optional<SRecordId> record = View().FindByPath(Path);
			if (!record.has_value() || !GoneRecords.contains(View().GetOwner(*record).Value))
			{
				Out.LeftBehind.emplace_back(Path);
			}
		};
		View().ForEachCompanion(Gone.Record, leave);
		View().ForEachDependency(
			Gone.Record, EDepFlags::Build | EDepFlags::Path, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			const std::optional<SAssetData> target = GetOwnerData(Edge.To);
			if (target.has_value() && target->Record != Gone.Record)
			{
				leave(target->MountPath);
			}
		});
	}

	std::vector<Pair_D> Pairs;
	std::unordered_map<uint32, Taker_D> Takers;   // by record
	std::vector<uint32> TakerOrder;
	std::unordered_set<uint32> GoneRecords;
	std::map<uint32, SRecordId> Successors;   // of each that goes
};


// ---------------- Replace references ----------------


/**
 * Every reference to one asset, sub-asset or row becomes a reference to another; the asset itself stays. A referrer is one line
 * of the plan; of a CSV table and of the source code, which only a person changes, it is each line that names the asset. One
 * that cannot be written holds the command back until somebody says to go on without it.
 */
class ReplacePlanner_T : public ReferencePlanner_T
{
public:
	using ReferencePlanner_T::ReferencePlanner_T;

	[[nodiscard]] bool Plan ()
	{
		Out.Op = MakeOp("replace-references");
		if (!IsReady() || !ReadReplacements())
		{
			return false;
		}
		std::vector<FString> targets;
		for (const Replacement_D& replacement : Replacements)
		{
			AddLines(replacement);
			targets.push_back(replacement.Asset.has_value() ? FString(replacement.Asset->MountPath) : FString());
		}
		NoteUnread(targets);
		SortUses();
		const bool bDone = FinishLines();
		return End() && bDone;   // also of a plan that waits it is said what goes with it
	}

private:
	struct Replacement_D
	{
		SAssetId Id;
		std::optional<SAssetData> Asset;   // none: a reference that leads to nothing
		SAssetId WithId;
		std::optional<SAssetData> With;   // none: nobody has chosen it yet
		std::unordered_set<FString> From;
		bool bFromAll = false;
		Needed_T NeededByWith;
	};


	struct Line_D
	{
		std::vector<ReferenceChange_D> Changes;
		std::vector<SAssetOpStep> Steps;
		FString Refusal;
		uint32 Uses = 0u;
		bool bInMeta = false;
		bool bInFile = false;
	};


	// Where the references of a line of the plan stand: a whole file, or one line of a file that only a person changes.
	struct Place_D
	{
		FString File;
		uint32 Line = 0u;

		[[nodiscard]] FString ToString () const { return Line != 0u ? FString::Format("{}:{}", File, Line) : File; }
	};


	struct LessPlace_T
	{
		bool operator() (const Place_D& A, const Place_D& B) const
		{
			return A.File != B.File ? LessPortableThenBytes(A.File, B.File) : A.Line < B.Line;
		}
	};


	// A CSV table as the importer reads it, for the lines of its cells.
	struct CsvTable_D
	{
		reflect::SCsvReadResult Table;
		std::unordered_map<FString, reflect::SDataChild> Rows;   // by key
	};


	[[nodiscard]] bool ReadReplacements ()
	{
		for (const AssetCommandItem_D& item : Command.Items)
		{
			const auto known = std::ranges::find(Replacements, item.Asset, &Replacement_D::Id);
			const bool bNew = known == Replacements.end();
			Replacement_D& replacement = bNew ? Replacements.emplace_back() : *known;
			if (bNew)
			{
				replacement.Id = item.Asset;
				replacement.WithId = item.With;
				replacement.Asset = FindAsset(item.Asset);
				if (!replacement.Asset.has_value() || CheckThere(item.Asset))
				{
					ReadWith(replacement);
				}
			}
			else if (replacement.WithId != item.With)
			{
				Refuse(
					replacement.Asset.has_value() ? replacement.Asset->MountPath.View() : FStringView(),
					"two assets cannot take one place at once");
			}
			replacement.bFromAll = replacement.bFromAll || item.From.IsEmpty();
			replacement.From.insert(item.From);
		}
		if (Replacements.empty())
		{
			Refuse({}, "nothing to replace");
		}
		return Out.Refusals.empty();
	}

	void ReadWith (Replacement_D& Replacement)
	{
		if (!Replacement.Id.IsValid())
		{
			Refuse({}, "nothing to replace");
			return;
		}
		if (!Replacement.WithId.IsValid())
		{
			return;   // the lines are shown before anything is chosen
		}
		Replacement.With = FindAsset(Replacement.WithId);
		if (!Replacement.With.has_value())
		{
			Refuse({}, FString::Format("the asset {} is not here any more", Replacement.WithId.Guid.ToString()));
			return;
		}
		if (Replacement.Asset.has_value() && Replacement.Asset->Record == Replacement.With->Record)
		{
			Refuse(
				Replacement.With->MountPath,
				FString::Format("'{}' cannot take its own place", ToDisplayText(Replacement.With->MountPath)));
			return;
		}
		Replacement.NeededByWith = FindNeeded(View().GetOwner(Replacement.With->Record));
	}

	// What a reference that leads to nothing may have meant, for who has to choose: by the path beside it, too.
	void NoteCandidates (const Replacement_D& Replacement, std::span<const Use_D> Uses)
	{
		SArchiveRef reference;
		reference.Id = Replacement.Id;
		reflect::TypeId wanted = reflect::InvalidTypeId;
		for (const Use_D& use : Uses)
		{
			if (reference.Path.IsEmpty() && !use.Edge.TargetPath.IsEmpty())
			{
				reference.Path = FString(use.Edge.TargetPath);
				wanted = use.Edge.ExpectedType;
			}
		}
		for (const ReferenceCandidate_D& candidate : FindReferenceCandidates(View(), reference, wanted))
		{
			Note(FString::Format(
				"It may be '{}': {}.", ToDisplayText(candidate.Path),
				candidate.Reason == ReferenceCandidateReason_E::OwnFile ? "the file that the model's image is in"
					: candidate.Reason == ReferenceCandidateReason_E::AtPath ? "it is at the path that the asset had"
					: candidate.Reason == ReferenceCandidateReason_E::FormerPath ? "it was at that path once"
					: candidate.Reason == ReferenceCandidateReason_E::Content ? "its file has the same bytes"
					: "its file has the same name"));
		}
	}

	void AddLines (const Replacement_D& Replacement)
	{
		const auto isWanted = [&Replacement] (const Place_D& Place)
		{
			return Replacement.bFromAll || Replacement.From.contains(Place.File)
				|| Replacement.From.contains(Place.ToString());
		};
		// A reference to a part that is gone leads to its file, so what leads to nothing is found by its id.
		std::vector<Use_D> uses = Replacement.Asset.has_value()
			? FindUses(Replacement.Asset->Record)
			: FindEdges([&Replacement] (const SDependencyView& Edge)
		{
			const SAssetId& id = Replacement.Id;
			return Edge.bGuidTarget && Edge.TargetId.Guid == id.Guid && !Edge.bCompanion
				&& (id.SubId == 0u || Edge.TargetId.SubId == id.SubId);
		});
		if (Replacement.Asset.has_value() && Replacement.Asset->Record.IsSubEntry())
		{
			std::ranges::move(FindOwnUses(Replacement.Asset->Record), std::back_inserter(uses));
		}
		if (!Replacement.Asset.has_value() && !Replacement.WithId.IsValid())
		{
			NoteCandidates(Replacement, uses);
		}
		for (const Use_D& use : uses)
		{
			const Place_D place { use.File, FindCsvLine(use) };
			if (!isWanted(place))
			{
				continue;
			}
			AddUse(use);
			Line_D& line = Lines[place];
			++line.Uses;
			line.bInMeta = line.bInMeta || StandsInMeta(use.Edge);
			line.bInFile = line.bInFile || !StandsInMeta(use.Edge);
			if (line.Refusal.IsEmpty())
			{
				line.Refusal = ExplainUnwritable(use.File, use.Edge);
			}
			if (line.Refusal.IsEmpty() && !CanWrite(use.File))
			{
				line.Refusal = FString::Format("it is in {}, which is not written here", GetMountNameOf(use.File));
			}
			if (line.Refusal.IsEmpty() && Replacement.With.has_value())
			{
				line.Refusal = AddChange(Replacement, use, line);
			}
		}
		AddCodeLines(Replacement, isWanted);
	}

	// The line of a CSV table that the use stands in; 0: the file is none, or the line cannot be told.
	[[nodiscard]] uint32 FindCsvLine (const Use_D& Use)
	{
		if (!Use.File.EndsWith<ESearchCase::IgnoreCase>(".csv") || StandsInMeta(Use.Edge))
		{
			return 0u;
		}
		const auto [found, bNew] = CsvTables.try_emplace(Use.File);
		CsvTable_D& csv = found->second;
		if (bNew)
		{
			ReadCsvTable(Use.File, csv);
		}
		// "Rows.<key>.<column>", and a key may have a '.' as well.
		constexpr FStringLiteral kRows = "Rows.";
		const FStringView path =
			Use.Edge.FieldPath.StartsWith(kRows.View()) ? Use.Edge.FieldPath.RightChop(kRows.Len()) : FStringView();
		for (uint32 at = 0u; at < path.Len(); ++at)
		{
			const auto row = path[at] == '.' ? csv.Rows.find(FString(path.Left(at))) : csv.Rows.end();
			if (row != csv.Rows.end())
			{
				const reflect::HDataNode cell = row->second.Value.FindChild(path.RightChop(at + 1u));
				return cell.IsValid() ? cell.GetLine() : row->second.KeyLine;
			}
		}
		return 0u;
	}

	void ReadCsvTable (const FString& Path, CsvTable_D& OutCsv) const
	{
		const std::optional<FString> text = ReadBytes(Path);
		std::vector<SDiagnostic> problems;
		const std::shared_ptr<const SScanScope> scope = text.has_value() && Context.Rules != nullptr
			? Context.Rules->OpenFolderScope(GetMountPathParent(Path), problems)
			: nullptr;
		if (scope == nullptr)
		{
			return;
		}
		FString why;
		const std::optional<Meta_D> meta = ReadMeta(Path, why);
		SFileFacts facts;
		facts.Type = reflect::core_types::Get().DataTable;
		facts.Meta = meta.has_value() ? &meta->Meta : nullptr;
		const SEffectiveFileSettings settings = Context.Rules->ResolveFile(*scope, Path, facts, false);
		const FStringView delimiter = FindSettingValue(settings.Settings, "Delimiter");
		const FStringView decimal = FindSettingValue(settings.Settings, "DecimalSeparator");
		reflect::SCsvReadOptions options;
		options.Delimiter = delimiter.Len() == 1u ? delimiter[0] : options.Delimiter;
		options.DecimalSeparator = decimal.Len() == 1u ? decimal[0] : options.DecimalSeparator;
		options.KeyColumn = FindSettingValue(settings.Settings, "KeyColumn");
		if (!reflect::ReadCsv(*text, options, OutCsv.Table))
		{
			return;
		}
		for (const reflect::SDataChild& row : OutCsv.Table.Tree.GetRoot().FindChild("Rows").GetChildren())
		{
			OutCsv.Rows.emplace(FString(row.Key), row);
		}
	}

	// The change that makes the use one of With; the reason, when it cannot be one.
	[[nodiscard]] FString AddChange (const Replacement_D& Replacement, const Use_D& Use, Line_D& Line) const
	{
		const SAssetData& with = *Replacement.With;
		const SDependencyView& edge = Use.Edge;
		const FString withName = ToDisplayText(with.MountPath);
		const bool bOwnFile = Use.Owner == View().GetOwner(with.Record);
		if (bOwnFile && (!with.Record.IsSubEntry() || edge.From == with.Record))
		{
			return "it is what takes the place, and cannot refer to itself";
		}
		if (const auto needed = Replacement.NeededByWith.find(Use.Owner.Value);
			!bOwnFile && needed != Replacement.NeededByWith.end() && IsNeededBy(edge, needed->second))
		{
			return FString::Format("'{}' needs it: the two would need each other", withName);
		}
		const bool bWholeForWhole = Replacement.Id.SubId == 0u && !with.Record.IsSubEntry();
		if (Replacement.Id.SubId == 0u && edge.TargetId.SubId != 0u && !bWholeForWhole)
		{
			return FString::Format("it refers to a part of it, and '{}' is one part", withName);
		}
		// The id ledger may lead from the id that is said to a part with another one: then that one's counterpart is meant.
		const std::optional<SAssetData> led =
			bWholeForWhole && edge.bGuidTarget && edge.To.IsSubEntry() ? GetData(edge.To) : std::nullopt;
		const bool bLed = led.has_value() && led->Id.SubId != edge.TargetId.SubId;
		const std::optional<SRecordId> target = bLed ? View().Find(SAssetId { with.Id.Guid, led->Id.SubId })
			: bWholeForWhole ? FindCounterpart(edge, with)
			: std::optional(with.Record);
		if (!target.has_value())
		{
			const std::optional<SAssetData> part = edge.To.IsSubEntry() ? GetData(edge.To) : std::nullopt;
			return part.has_value()
				? FString::Format("'{}' has no '{}'", withName, ToDisplayText(part->Name))
				: FString::Format("it refers to a part that '{}' does not have", withName);
		}
		const reflect::TypeId wanted = edge.ExpectedType != reflect::InvalidTypeId ? edge.ExpectedType
			: Replacement.Asset.has_value() ? Replacement.Asset->Type
			: reflect::InvalidTypeId;
		const std::optional<SAssetData> found = GetData(*target);
		if (wanted != reflect::InvalidTypeId && found.has_value() && found->Type != reflect::core_types::Get().Unknown
			&& !View().IsOfType(*target, GetTypeName(wanted)))
		{
			return FString::Format(
				"it wants a {}, and '{}' is a {}", GetShortTypeName(GetTypeName(wanted)), withName,
				GetShortTypeName(GetTypeName(found->Type)));
		}
		if (bWholeForWhole && !bLed)
		{
			Line.Changes.push_back(ReferenceChange_D::OfAsset(edge.TargetId.Guid, with.Id.Guid, with.MountPath));
		}
		else
		{
			Line.Changes.push_back(ReferenceChange_D::OfReference(edge.TargetId, MakeReferenceTo(*target)));
		}
		return {};
	}

	void AddCodeLines (const Replacement_D& Replacement, TFunctionRef<bool(const Place_D&)> IsWanted)
	{
		if (Context.CodeUses == nullptr)
		{
			Note(FString(kCodeNotListed));
			return;
		}
		for (const CodeUse_D& use : *Context.CodeUses)
		{
			const SAssetId named = use.Resolved.IsValid() ? use.Resolved : SAssetId { use.Guid, 0u };
			if (named.Guid != Replacement.Id.Guid
				&& (!Replacement.Asset.has_value() || named.Guid != Replacement.Asset->Id.Guid))
			{
				continue;
			}
			const uint64 sub = Replacement.Asset.has_value() ? Replacement.Asset->Id.SubId : Replacement.Id.SubId;
			const Place_D place { use.File, use.Line };
			if ((sub != 0u && named.SubId != sub) || !IsWanted(place))
			{
				continue;
			}
			AddUse(use);
			Line_D& line = CodeLines[place];
			++line.Uses;
			line.Refusal = "change it in your code editor";
		}
	}

	[[nodiscard]] bool FinishLines ()
	{
		const bool bChosen = std::ranges::all_of(
			Replacements, [] (const Replacement_D& Replacement) { return Replacement.With.has_value(); });
		std::vector<FString> unwritable;
		size_t writable = 0u;
		for (std::map<Place_D, Line_D, LessPlace_T>* const lines : { &Lines, &CodeLines })
		{
			for (auto& [place, line] : *lines)
			{
				const FString subject = place.ToString();
				if (bChosen && line.Refusal.IsEmpty()
					&& Rewrite(place.File, line.Changes, line.bInMeta, line.bInFile, line.Steps, line.Refusal)
					&& line.Steps.empty())
				{
					line.Refusal = FString(kChanged);
				}
				PlanChoice_D& choice = Out.Choices.emplace_back();
				choice.Subject = subject;
				choice.Refusal = line.Refusal;
				choice.Uses = line.Uses;
				if (!line.Refusal.IsEmpty())
				{
					unwritable.push_back(subject);
					continue;
				}
				++writable;
				std::ranges::move(line.Steps, std::back_inserter(Out.Op.Steps));
			}
		}
		if (Out.Choices.empty())
		{
			return bChosen;   // whoever shows the plan says that nothing refers to it
		}
		if (!bChosen || (!unwritable.empty() && !Command.Options.bSkipUnwritable))
		{
			return false;   // the lines say what waits for somebody
		}
		if (writable == 0u)
		{
			Refuse({}, FString::Format("none of what refers to it can be changed: {}", ListNames(unwritable)));
			return false;
		}
		if (!unwritable.empty())
		{
			Note(FString::Format("What cannot be changed still refers to it: {}.", ListNames(unwritable)));
		}
		return true;
	}

	std::vector<Replacement_D> Replacements;
	std::map<Place_D, Line_D, LessPlace_T> Lines;   // by the referrer
	std::map<Place_D, Line_D, LessPlace_T> CodeLines;
	std::map<FString, CsvTable_D> CsvTables;
};


// ---------------- Refresh references ----------------


/**
 * What refers to an asset by something it was once gets written as it is today: the GUID of the asset that took another's place,
 * a row's key and its pin, the `path` hint. That goes for all that the files of the command refer to, and for all that refers to
 * them. A label stays as it is written: whatever finds the sub-asset is right.
 */
class RefreshPlanner_T : public ReferencePlanner_T
{
public:
	using ReferencePlanner_T::ReferencePlanner_T;

	[[nodiscard]] bool Plan ()
	{
		Out.Op = MakeOp(Command.Options.bHintsOnly ? "fix-hints" : "fix-references");
		if (!IsReady() || !ReadScope())
		{
			return false;
		}
		std::vector<std::pair<FString, SRecordId>> files;
		View().ForEachRecord([&] (SRecordId Record)
		{
			if (std::optional<SAssetData> data = GetData(Record))
			{
				files.emplace_back(std::move(data->MountPath), Record);
			}
		});
		std::ranges::sort(files, [] (const auto& A, const auto& B) { return LessPortableThenBytes(A.first, B.first); });
		for (const auto& [path, record] : files)
		{
			RefreshFile(path, record);
		}
		if (!Elsewhere.empty())
		{
			Note(FString::Format("Not written here, and as they were: {}.", ListNames(Elsewhere)));
		}
		if (!ByText.empty())
		{
			Note(FString::Format(
				"By an old path or name, which only whoever wrote it can change: {}.", ListNames(ByText)));
		}
		return End();
	}

private:
	[[nodiscard]] bool ReadScope ()
	{
		for (const AssetCommandItem_D& item : Command.Items)
		{
			if (item.Asset.IsValid())
			{
				const std::optional<SAssetData> asset = FindAsset(item.Asset);
				const std::optional<SAssetData> owner = asset.has_value() ? GetOwnerData(asset->Record) : std::nullopt;
				if (owner.has_value())
				{
					Scope.insert(owner->MountPath);
				}
				else
				{
					Refuse({}, FString::Format("the asset {} is not here any more", item.Asset.Guid.ToString()));
				}
			}
			else if (View().FindFolder(item.From).has_value() || View().FindFile(item.From).has_value())
			{
				Scope.insert(item.From);
			}
			else
			{
				Refuse(item.From, FString::Format("'{}' is not there any more", ToDisplayText(item.From)));
			}
		}
		for (const FString& path : Scope)
		{
			if (!CanWriteIn(path))
			{
				Refuse(path, FString(kTwoRoots));
				break;
			}
		}
		return Out.Refusals.empty();
	}

	// Whether MountPath, or a folder above it, is one of the command's.
	[[nodiscard]] bool IsInScope (FStringView MountPath) const
	{
		while (!MountPath.IsEmpty() && !Scope.contains(FString(MountPath)))
		{
			MountPath = GetMountPathParent(MountPath);
		}
		return !MountPath.IsEmpty();
	}

	void RefreshFile (const FString& Path, SRecordId Record)
	{
		const bool bIn = IsInScope(Path);
		std::vector<ReferenceChange_D> changes;
		bool bInMeta = false;
		bool bInFile = false;
		bool bByText = false;
		View().ForEachDependency(Record, EDepFlags {}, EDepFlags::Unresolved, [&] (const SDependencyView& Edge)
		{
			const std::optional<SAssetData> owner = Edge.To.IsValid() ? GetOwnerData(Edge.To) : std::nullopt;
			if (!owner.has_value() || (!bIn && !IsInScope(owner->MountPath)))
			{
				return;
			}
			if (!ExplainUnwritable(Path, Edge).IsEmpty())
			{
				bByText = bByText || Edge.bRedirected;
				return;
			}
			AddChanges(Edge, *owner, changes);
			bInMeta = bInMeta || StandsInMeta(Edge);
			bInFile = bInFile || !StandsInMeta(Edge);
		});
		if (bByText)
		{
			ByText.push_back(Path);
		}
		if (changes.empty())
		{
			return;
		}
		const bool bWritten = CanWrite(Path);
		const size_t commented = Commented.size();
		std::vector<SAssetOpStep> steps;
		FString why;
		if (!Rewrite(Path, changes, bInMeta, bInFile, bWritten ? Out.Op.Steps : steps, why))
		{
			// The others of a whole project do not wait for one file that somebody has to look at.
			Note(FString::Format("'{}' stays as it is: {}.", ToDisplayText(Path), why));
		}
		else if (!steps.empty())
		{
			Commented.resize(commented);
			Elsewhere.push_back(Path);
		}
	}

	// What the reference that Edge is says today. Whether that is news only the file shows: the registry keeps one hint of
	// each target, that of the file it read first.
	void AddChanges (
		const SDependencyView& Edge,
		const SAssetData& Owner,
		std::vector<ReferenceChange_D>& Changes) const
	{
		if (Command.Options.bHintsOnly)
		{
			Changes.push_back(ReferenceChange_D::OfAsset(Edge.TargetId.Guid, Edge.TargetId.Guid, Owner.MountPath));
			return;
		}
		const std::optional<SAssetData> part = Edge.To.IsSubEntry() ? GetData(Edge.To) : std::nullopt;
		// The key that a pinned row had is as good a reference as the one it has. And behind the GUID of today the id ledger
		// does not lead on from an id of before: it would be another part, or none.
		if (part.has_value()
			&& (part->Id.SubId != Edge.TargetId.SubId
				|| (IsRowType(part->Type) && part->Id.SubId != MakeRowId(part->Name))))
		{
			Changes.push_back(ReferenceChange_D::OfReference(Edge.TargetId, MakeReferenceTo(Edge.To)));
		}
		Changes.push_back(ReferenceChange_D::OfAsset(Edge.TargetId.Guid, Owner.Id.Guid, Owner.MountPath));
	}

	std::unordered_set<FString> Scope;
	std::vector<FString> Elsewhere;
	std::vector<FString> ByText;
};


// ---------------- Prune aliases ----------------


// Takes GUIDs that an asset took over, and names that it had before, out of its meta, but none that somebody still finds it by.
class PrunePlanner_T : public ReferencePlanner_T
{
public:
	using ReferencePlanner_T::ReferencePlanner_T;

	[[nodiscard]] bool Plan ()
	{
		Out.Op = MakeOp("prune-aliases");
		if (!IsReady())
		{
			return false;
		}
		if (Context.CodeUses == nullptr)
		{
			Refuse({}, FString(kCodeUnread));
			return false;
		}
		ReadAssets();
		if (!Out.Refusals.empty())
		{
			return false;
		}
		FindSpeakers();
		bool bLedger = false;
		bool bEngine = false;
		for (auto& [record, asset] : Assets)
		{
			const size_t before = asset.Meta.Meta.Aliases.size() + asset.Meta.Meta.FormerNames.size();
			for (const FString& name : asset.Names)
			{
				if (const FString user = FindUserOfName(asset, name); !user.IsEmpty())
				{
					Refuse(
						asset.Path,
						FString::Format(
							"'{}' is still needed: '{}' finds '{}' by it", ToDisplayText(name), ToDisplayText(user),
							ToDisplayText(asset.Path)));
					continue;
				}
				if (const auto speaker = NameSpeakers.find(GetNameText(asset, name)); speaker != NameSpeakers.end())
				{
					Refuse(
						asset.Path,
						FString::Format(
							"'{}' may still be needed: '{}' {}", ToDisplayText(name),
							ToDisplayText(speaker->second.Name), speaker->second.bRead ? "has it" : "cannot be read"));
					continue;
				}
				std::erase_if(
					asset.Meta.Meta.FormerNames, [&name] (const FString& Other) { return EqualPortable(Other, name); });
			}
			for (const SGuid& alias : asset.Aliases)
			{
				if (const auto speaker = Speakers.find(alias); speaker == Speakers.end())
				{
					const FString other = FindOtherOfLedger(asset, alias);
					if (other.IsEmpty())
					{
						std::erase(asset.Meta.Meta.Aliases, alias);
						continue;
					}
					const FString why = FString::Format("without it the id ledger leads to '{}'", ToDisplayText(other));
					if (asset.bAll)
					{
						Note(FString::Format(
							"{} stays in '{}': {}.", alias.ToString(), ToDisplayText(asset.Meta.Path), why));
					}
					else
					{
						Refuse(asset.Path, FString::Format("{} is still needed: {}", alias.ToString(), why));
					}
				}
				else if (const FString who = ToDisplayText(speaker->second.Name); asset.bAll)
				{
					Note(FString::Format(
						"{} stays in '{}': '{}' {}.", alias.ToString(), ToDisplayText(asset.Meta.Path), who,
						speaker->second.bRead ? "still has it" : "cannot be read, and may have it"));
				}
				else
				{
					Refuse(
						asset.Path,
						speaker->second.bRead
							? FString::Format("{} is still needed: '{}' has it", alias.ToString(), who)
							: FString::Format("{} may still be needed: '{}' cannot be read", alias.ToString(), who));
				}
			}
			if (asset.Meta.Meta.Aliases.size() + asset.Meta.Meta.FormerNames.size() == before)
			{
				continue;
			}
			FString why;
			CheckKnownToLedger(asset.Path, View().FindMetaOfSource(asset.Path));
			if (!AddMeta(asset.Meta, Out.Op.Steps, why))
			{
				Refuse(asset.Path, std::move(why));
			}
			else if (asset.Meta.bCommented)
			{
				Commented.push_back(asset.Meta.Path);
			}
			const SMount* const mount = Context.Mounts->Find(GetMountNameOf(asset.Path));
			bEngine = bEngine || (mount != nullptr && mount->Kind == EMountKind::Engine);
			bLedger = bLedger || HasLedger(asset.Path);
		}
		if (!Out.Op.Steps.empty())
		{
			Out.DirtyDocuments = Context.DirtyDocuments;   // what is not saved yet may say an old id, and only the files are read
		}
		if (bLedger)
		{
			Note("The id ledger gets what it lacks first, so that the old ids still lead to these assets.");
		}
		if (bEngine)
		{
			Note("Only this project was looked at: another one may still say the old ids of an engine asset.");
		}
		return End();
	}

private:
	struct Asset_D
	{
		FString Path;
		Meta_D Meta;
		SRecordId Record;
		std::vector<SGuid> Aliases;   // the ones that the command names
		std::vector<FString> Names;   // the former names that it names
		bool bAll = false;
	};


	// Somebody who says a GUID, or who may: nobody could read the file.
	struct Speaker_D
	{
		FString Name;
		bool bRead = true;
	};


	void ReadAssets ()
	{
		for (const AssetCommandItem_D& item : Command.Items)
		{
			const std::optional<SAssetData> data = FindWholeAsset(item.Asset);
			if (!data.has_value())
			{
				continue;
			}
			if (!CanWrite(data->MountPath))
			{
				Refuse(data->MountPath, FString(kTwoRoots));
				continue;
			}
			const auto [found, bNew] = Assets.try_emplace(data->Record.Value);
			Asset_D& asset = found->second;
			if (bNew)
			{
				FString why;
				std::optional<Meta_D> meta = ReadMeta(data->MountPath, why);
				if (!meta.has_value())
				{
					Refuse(data->MountPath, std::move(why));
					continue;
				}
				asset.Path = data->MountPath;
				asset.Record = data->Record;
				asset.Meta = std::move(*meta);
			}
			const std::vector<SGuid>& all = asset.Meta.Meta.Aliases;
			if (item.From.IsEmpty())
			{
				asset.Aliases = all;
				asset.bAll = true;
				continue;
			}
			const std::optional<SGuid> alias = SGuid::Parse(item.From);
			if (alias.has_value() && std::ranges::find(all, *alias) != all.end())
			{
				AddOnce(asset.Aliases, *alias);
			}
			else if (std::ranges::any_of(
				asset.Meta.Meta.FormerNames,
				[&item] (const FString& Name) { return EqualPortable(Name, item.From); }))
			{
				AddNameOnce(asset.Names, item.From);
			}
			else
			{
				Refuse(
					data->MountPath,
					FString::Format(
						"'{}' is no alias and no former name of '{}'", ToDisplayText(item.From),
						ToDisplayText(data->MountPath)));
			}
		}
	}

	/**
	 * The asset that the id ledger would lead to from Alias once the meta does not have it: the ledger may say of one GUID that it
	 * became this asset and another one, as after two consolidations of which one was undone, and only the meta says which it is
	 * now. Empty: this asset, whose own line is there by then (KeepRetiredIds).
	 */
	[[nodiscard]] FString FindOtherOfLedger (const Asset_D& Asset, const SGuid& Alias)
	{
		if (!HasLedger(Asset.Path))
		{
			return {};
		}
		if (!LedgerLines.has_value())
		{
			LedgerLines.emplace(Context);   // one that cannot be read stops the command (KeepRetiredIds)
		}
		const std::optional<SAssetData> own = GetData(Asset.Record);
		const std::optional<SRecordId> found =
			LedgerLines->Find(SAssetId { Alias, 0u }, { Alias }, own.has_value() ? own->Id : SAssetId {});
		const std::optional<SAssetData> owner = found.has_value() ? GetOwnerData(*found) : std::nullopt;
		return owner.has_value() && owner->Record != Asset.Record ? owner->MountPath : FString();
	}

	// A file that says the name and finds the asset by it; empty: none does. Where several assets had the name, nobody does.
	[[nodiscard]] FString FindUserOfName (const Asset_D& Asset, const FString& Name) const
	{
		FString user;
		View().ForEachReferencer(Asset.Record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			FStringView alias;
			FStringView said;
			FStringView row;
			if (!Edge.bNameTarget || !SplitPrimaryText(Edge.TargetPath, alias, said, row) || !EqualPortable(said, Name))
			{
				return;
			}
			const std::optional<SAssetData> owner = GetOwnerData(Edge.From);
			user = owner.has_value() && (user.IsEmpty() || owner->MountPath < user) ? owner->MountPath : user;
		});
		return user;
	}

	// "Alias:Name", as a reference by name has it, in one case.
	[[nodiscard]] FString GetNameText (const Asset_D& Asset, const FString& Name) const
	{
		const std::optional<SAssetData> data = GetData(Asset.Record);
		const FStringView alias = data.has_value() ? GetPrimaryAlias(data->AssetType, data->Type) : FStringView();
		return FString::Format("{}:{}", alias, Name).FoldCase();
	}

	// Who says one of the GUIDs or of the names: a file of the registry, the source code, or a file that nobody could read as
	// what it is, or that has changed since it was read. Who is known to find an asset by a name FindUserOfName says.
	void FindSpeakers ()
	{
		std::set<SGuid> wanted;
		std::set<FString> names;
		for (const auto& [record, asset] : Assets)
		{
			wanted.insert(asset.Aliases.begin(), asset.Aliases.end());
			for (const FString& name : asset.Names)
			{
				names.insert(GetNameText(asset, name));
			}
		}
		if (wanted.empty() && names.empty())
		{
			return;
		}
		const auto addTo = [] (auto& To, const auto& Key, FString Name, bool bRead)
		{
			Speaker_D speaker { std::move(Name), bRead };
			const auto [found, bNew] = To.try_emplace(Key, speaker);
			// The one that is named: whoever certainly says it, and the first of those.
			if (std::tuple(!speaker.bRead, speaker.Name.View())
				< std::tuple(!found->second.bRead, found->second.Name.View()))
			{
				found->second = std::move(speaker);
			}
		};
		const auto add = [&] (const SGuid& Guid, FString Name, bool bRead = true)
		{
			addTo(Speakers, Guid, std::move(Name), bRead);
		};
		for (const Use_D& use : FindEdges([&wanted] (const SDependencyView& Edge)
			{
				return Edge.bGuidTarget && wanted.contains(Edge.TargetId.Guid);
			}))
		{
			add(use.Edge.TargetId.Guid, use.File);
		}
		for (const CodeUse_D& use : *Context.CodeUses)
		{
			if (wanted.contains(use.Guid))
			{
				add(use.Guid, FString::Format("{}:{}", use.File, use.Line));
			}
		}
		View().ForEachFile([&] (uint32 Row)
		{
			SFileData file;
			if (!View().GetFile(Row, file) || !(IsUnread(file) || HasChanged(file)))
			{
				return;
			}
			const FString path(file.MountPath);
			const std::optional<FString> bytes = ReadBytes(path);
			if (!bytes.has_value() && !IsThere(path))
			{
				return;
			}
			// A GUID can be written with capitals and with dashes.
			const FString text = bytes.has_value() ? bytes->Replace("-", "") : FString();
			for (const SGuid& guid : wanted)
			{
				if (!bytes.has_value() || text.Contains<ESearchCase::IgnoreCaseAscii>(guid.ToString()))
				{
					add(guid, path, bytes.has_value());
				}
			}
			const FString folded = bytes.has_value() && !names.empty() ? bytes->FoldCase() : FString();
			for (const FString& name : names)
			{
				if (!bytes.has_value() || folded.Contains(name))
				{
					addTo(NameSpeakers, name, path, bytes.has_value());
				}
			}
		});
	}

	// The files beside the metas that a reference can stand in.
	[[nodiscard]] static bool IsTextPath (FStringView MountPath)
	{
		return IsDocumentPath(MountPath) || MountPath.EndsWith<ESearchCase::IgnoreCase>(".csv");
	}

	/**
	 * Whether the registry has not read yet what is in a text file now, as right after a save. The metas that are to lose the
	 * GUIDs do not count: they were read again, and have them of course.
	 */
	[[nodiscard]] bool HasChanged (const SFileData& File) const
	{
		if ((File.Class != EFileClass::Meta && !IsTextPath(File.MountPath))
			|| std::ranges::any_of(
				Assets, [&File] (const auto& Entry) { return Entry.second.Meta.Path == File.MountPath; }))
		{
			return false;
		}
		return !IsAsRead(File);
	}

	[[nodiscard]] bool IsThere (FStringView MountPath) const
	{
		const std::optional<std::filesystem::path> path = Context.Mounts->FromMountPath(MountPath);
		return path.has_value() && platform::Stat(*path).has_value();
	}

	// A text file whose references the registry does not have: a broken meta, or a document or table that could not be read.
	[[nodiscard]] bool IsUnread (const SFileData& File) const
	{
		if (File.Class == EFileClass::Meta)
		{
			const std::optional<uint32> source = View().FindSourceOfMeta(File.MountPath);
			SFileData data;
			return source.has_value() && View().GetFile(*source, data) && data.MetaState == EMetaState::Broken;
		}
		const std::optional<SStoredFile> stored =
			IsTextPath(File.MountPath) ? FindStoredFile(View(), File.MountPath) : std::nullopt;
		return stored.has_value() && stored->ImportStatus != EImportStatus::Analyzed;
	}

	std::map<uint32, Asset_D> Assets;   // by record
	std::map<SGuid, Speaker_D> Speakers;
	std::map<FString, Speaker_D> NameSpeakers;   // by GetNameText
	std::optional<IdLedgerLines_T> LedgerLines;
};


// ---------------- Extract materials ----------------


/**
 * A model's own materials become files beside it that can be changed. Each is based on the one that it takes the place of and
 * says nothing itself, so nothing looks different.
 */
class ExtractPlanner_T : public ReferencePlanner_T
{
public:
	using ReferencePlanner_T::ReferencePlanner_T;

	[[nodiscard]] bool Plan ()
	{
		Out.Op = MakeOp("extract-materials");
		if (!IsReady())
		{
			return false;
		}
		for (const AssetCommandItem_D& item : Command.Items)
		{
			AddItem(item);
		}
		for (auto& [record, model] : Models)
		{
			FString why;
			if (!model.bChanged)
			{
				continue;
			}
			if (!model.SubAssets.Finish(model.Meta.Meta.SubAssets) || !AddMeta(model.Meta, MetaSteps, why))
			{
				Refuse(model.Asset.MountPath, why.IsEmpty() ? FString("its meta cannot be written") : std::move(why));
			}
			else if (model.Meta.bCommented)
			{
				Commented.push_back(model.Meta.Path);
			}
		}
		// The model finds each file when its meta says so.
		std::ranges::move(MetaSteps, std::back_inserter(Out.Op.Steps));
		return End();
	}

private:
	struct Model_D
	{
		SAssetData Asset;
		Meta_D Meta;
		CDataTreeEdit SubAssets;
		bool bChanged = false;
	};


	void AddItem (const AssetCommandItem_D& Item)
	{
		if (!CheckThere(Item.Asset))
		{
			return;
		}
		const std::optional<SAssetData> material = FindAsset(Item.Asset);
		if (!material.has_value())
		{
			Refuse({}, FString::Format("the material {} is not here any more", Item.Asset.Guid.ToString()));
			return;
		}
		const std::optional<SAssetData> owner = GetOwnerData(material->Record);
		if (!material->Record.IsSubEntry() || !owner.has_value() || !material->Name.StartsWith(kMaterialKind.View()))
		{
			Refuse(
				material->MountPath,
				FString::Format("'{}' is no material of a model", ToDisplayText(material->MountPath)));
			return;
		}
		Model_D* const model = OpenModel(*owner);
		if (model == nullptr)
		{
			return;
		}
		PlanChoice_D& choice = Out.Choices.emplace_back();
		choice.Subject = material->Name;
		choice.Uses = static_cast<uint32>(FindUses(material->Record).size());
		if (const std::optional<FString> target = FindRemapped(*model, material->Name))
		{
			choice.Proposed = *target;
			choice.Refusal = "it has a file already";
			return;
		}
		if (HasAnyFlags(material->Flags, ERecordFlags::NoBuild))
		{
			choice.Refusal = "the model does not import it: nothing uses it";
			return;
		}
		std::optional<FString> path =
			Item.To.IsEmpty() ? FindFreeName(*model, material->Name) : TakeName(Item.To, material->MountPath);
		if (const FString why = path.has_value() ? ExplainLeftOut(*path) : FString(); !why.IsEmpty())
		{
			RefuseName(material->MountPath, *path, why);
		}
		else if (std::optional<SDiagnostic> length =
			path.has_value() ? FindLengthProblem(*Context.Mounts, *path, false) : std::nullopt;
			length.has_value())
		{
			Refuse(
				material->MountPath,
				FString::Format("{}: choose a shorter name for the material's file", length->Message), length->Code);
		}
		else if (path.has_value())
		{
			choice.Proposed = *path;
			Extract(*model, *material, *path);
		}
	}

	// The model's meta, once for all of its materials; null: refused.
	[[nodiscard]] Model_D* OpenModel (const SAssetData& Asset)
	{
		const auto [found, bNew] = Models.try_emplace(Asset.Record.Value);
		Model_D& model = found->second;
		if (!bNew)
		{
			return model.Meta.Path.IsEmpty() ? nullptr : &model;
		}
		FString why;
		if (!CanWrite(Asset.MountPath))
		{
			why = "it is not written here";
		}
		else if (!KnowsLabels(Asset))
		{
			why = "what is in it is not known yet: wait until it is imported";
		}
		std::optional<Meta_D> meta = why.IsEmpty() ? ReadMeta(Asset.MountPath, why) : std::nullopt;
		if (meta.has_value())
		{
			why = ExplainNoMap(meta->Meta, kRemapKey);
		}
		if (!why.IsEmpty())
		{
			Refuse(
				Asset.MountPath,
				FString::Format("no material of '{}' can be extracted: {}", ToDisplayText(Asset.MountPath), why));
			return nullptr;
		}
		model.Asset = Asset;
		model.Meta = std::move(*meta);
		model.SubAssets = EditSubAssets(model.Meta.Meta);
		return &model;
	}

	// The file that the model uses for the label by its meta already, or gets by this command; as the reference says it if that
	// leads to nothing.
	[[nodiscard]] std::optional<FString> FindRemapped (const Model_D& Model, FStringView Label) const
	{
		const uint32 remap = Model.SubAssets.FindChild(Model.SubAssets.GetRoot(), kRemapKey);
		const uint32 entry = Model.SubAssets.FindChild(remap, Label);
		if (!Model.SubAssets.IsValid(entry))
		{
			return std::nullopt;
		}
		CDataTree tree;
		SArchiveRef target;
		(void)Model.SubAssets.FinishSubtree(entry, tree);
		(void)reflect::ReadAssetRefNode(tree.GetRoot(), target);
		const std::optional<SAssetData> asset = FindAsset(target.Id);
		return asset.has_value() ? asset->MountPath : target.Path;
	}

	// "Sponza_Fabric.frt" beside the model, else the first of "Sponza_Fabric_1.frt" and so on that is free. A material without
	// a name of its own has the label "material:#3": "Sponza_3.frt", since a '#' in a mount path begins the label of a part.
	[[nodiscard]] FString FindFreeName (const Model_D& Model, FStringView Label)
	{
		FString name(Model.Asset.Name);
		name += '_';
		for (const char character : Label.RightChop(kMaterialKind.Len()))
		{
			if (character == '#')
			{
				continue;
			}
			const uint8 byte = static_cast<uint8>(character);
			const bool bForbidden = byte < 0x20u || (byte < 0x80u && FStringView("<>:\"/\\|?*").Contains(character));
			name += FStringView(bForbidden ? "_" : &character, 1u);
		}
		const FStringView folder = GetMountPathParent(Model.Asset.MountPath);
		for (uint32 number = 0u;; ++number)
		{
			const FString path = number == 0u
				? FString::Format("{}/{}.frt", folder, name)
				: FString::Format("{}/{}_{}.frt", folder, name, number);
			if (!IsTaken(path))
			{
				Taken.insert(path.FoldCase());
				return path;
			}
		}
	}

	// A path that somebody chose; nullopt: refused.
	[[nodiscard]] std::optional<FString> TakeName (const FString& To, const FString& Material)
	{
		FString why;
		if (!IsWellFormedMountPath(To) || !IsDocumentPath(To) || !CanWrite(To))
		{
			why = "it is no path of a document that this command writes";
		}
		for (const FStringView segment : To.View().RightChop(1u).Split('/'))
		{
			if (const FStringView reason = GetNonPortableNameReason(segment); why.IsEmpty() && !reason.IsEmpty())
			{
				why = FString::Format("'{}' is not a portable name: {}", ToDisplayText(segment), reason);
			}
		}
		if (why.IsEmpty())
		{
			why = CheckFolders(To);
		}
		if (why.IsEmpty() && IsTaken(To))
		{
			why = "it is there already";
		}
		if (!why.IsEmpty())
		{
			RefuseName(Material, To, why);
			return std::nullopt;
		}
		Taken.insert(To.FoldCase());
		return To;
	}

	void RefuseName (const FString& Material, const FString& Path, const FString& Why)
	{
		Refuse(Material, FString::Format("'{}' cannot be the material's file: {}", ToDisplayText(Path), Why));
	}

	// Why the rules of its folder make no material of a file at Path, so that nobody would find it; empty: they do.
	[[nodiscard]] FString ExplainLeftOut (const FString& Path) const
	{
		std::vector<SDiagnostic> problems;
		const std::shared_ptr<const SScanScope> scope =
			Context.Rules != nullptr ? Context.Rules->OpenFolderScope(GetMountPathParent(Path), problems) : nullptr;
		if (scope == nullptr)
		{
			return {};
		}
		const std::optional<SFileVerdict> verdict = Context.Rules->Classify(*scope, Path);
		if (!verdict.has_value())
		{
			return FString::Format("the rules leave it out: {}", Context.Rules->Explain(*scope, Path).ExcludedBy);
		}
		return verdict->Class != EFileClass::Asset ? FString("the rules make no asset of it")
			: !Context.Rules->IsTypeIncluded(*scope, reflect::core_types::Get().Material)
				? FString("the rules leave out every Material there")
			: FString();
	}

	// The folder of a new file has to be there, and no folder above it may be a link: nothing behind one is ever scanned.
	[[nodiscard]] FString CheckFolders (FStringView Path) const
	{
		for (FStringView folder = GetMountPathParent(Path); !GetMountPathParent(folder).IsEmpty();
			folder = GetMountPathParent(folder))
		{
			const std::optional<std::filesystem::path> parent =
				Context.Mounts->FromMountPath(GetMountPathParent(folder));
			bool bFound = false;
			bool bLink = false;
			if (parent.has_value())
			{
				(void)platform::EnumerateDirectory(*parent, [&] (const platform::SDirectoryEntry& Entry)
				{
					if (Entry.Stat.bDirectory && EqualPortable(Entry.Name, GetMountPathLeaf(folder)))
					{
						bFound = true;
						bLink = Entry.bNameSurrogate;
					}
				});
			}
			if (!bFound || bLink)
			{
				return FString::Format(
					"'{}' {}", ToDisplayText(folder), bLink ? "is a link to another place" : "is no folder");
			}
		}
		return {};
	}

	// Whether something is in the way of a new document at Path: a file, a meta, or a primary asset of its name.
	[[nodiscard]] bool IsTaken (FStringView Path) const
	{
		const std::optional<std::filesystem::path> file = Context.Mounts->FromMountPath(Path);
		const std::optional<std::filesystem::path> meta = Context.Mounts->FromMountPath(GetMetaPath(Path));
		const reflect::TypeId type = reflect::core_types::Get().Material;
		const FStringView alias = GetPrimaryAlias(GetDefaultAssetType(type), type);
		uint32 row = InvalidRow;
		return Taken.contains(FString(Path).FoldCase()) || !file.has_value() || platform::Stat(*file).has_value()
			|| platform::Stat(*meta).has_value()
			|| (!alias.IsEmpty()
				&& FindPrimaryRows(GetTables(View()), alias, GetMountPathLeaf(Path).LeftChop(4u), row) != 0u);
	}

	void Extract (Model_D& Model, const SAssetData& Material, const FString& Path)
	{
		SAssetMeta meta;
		meta.Guid = SGuid::NewRandom();
		const reflect::TypeId type = reflect::core_types::Get().Material;
		const reflect::STypeInfo* const info = reflect::CTypeRegistry::Get().Get(type);
		FString version;
		version.AppendNumber(info != nullptr ? info->Version : 1u);
		CDataTreeEdit document;
		const uint32 root = document.ResetToMap();
		(void)document.SetScalar(root, "$type", GetTypeName(type));
		(void)document.SetScalar(root, "$version", version);

		const SArchiveRef base = MakeReferenceTo(Material.Record);
		FString text;
		FString why;
		CDataTree tree;
		SDiagnostic error;
		std::vector<SAssetOpStep> steps;
		const bool bPlanned = ExtractMaterial(
			base, Material.Name, SArchiveRef::MakeAsset(meta.Guid, Path), &document, &Model.SubAssets, why)
			&& AddMeta(Meta_D { GetMetaPath(Path), meta, {}, false }, steps, why) && document.Finish(tree, &error)
			&& reflect::EmitDocument(tree, type, text, &error) && AddWrite(Path, text, {}, steps, why);
		if (!bPlanned)
		{
			Refuse(Material.MountPath, why.IsEmpty() ? error.Message : why);
			return;
		}
		Model.bChanged = true;
		std::ranges::move(steps, std::back_inserter(Out.Op.Steps));
		Out.Op.PlannedGuids.push_back(meta.Guid);
	}

	std::map<uint32, Model_D> Models;   // by record
	std::vector<SAssetOpStep> MetaSteps;
	std::unordered_set<FString> Taken;   // the paths of this command's files, folded
};


// ---------------- Confirm rename ----------------


/**
 * A sub-asset or row that has another name in its source than it had is a new one to the engine, and whatever refers to the old
 * one leads to nothing. This says which new label is the old one: `SubAssets.Renamed`, by which it keeps its id.
 */
class ConfirmPlanner_T : public ReferencePlanner_T
{
public:
	using ReferencePlanner_T::ReferencePlanner_T;

	[[nodiscard]] bool Plan ()
	{
		Out.Op = MakeOp("confirm-rename");
		if (!IsReady())
		{
			return false;
		}
		for (const AssetCommandItem_D& item : Command.Items)
		{
			if (File_D* const file = OpenFile(item.Asset))
			{
				(item.From.IsEmpty() ? file->bListed : file->bAnswered) = true;
				if (!item.From.IsEmpty())
				{
					file->Answers.emplace_back(ReadLabel(*file, item.From), ReadLabel(*file, item.To));
				}
			}
		}
		if (Context.CodeUses == nullptr && Out.Refusals.empty())
		{
			Note(FString(kCodeNotListed));
		}
		bool bWaits = false;
		for (auto& [record, file] : Files)
		{
			if (file.Asset.MountPath.IsEmpty())
			{
				continue;   // refused
			}
			FindLostLabels(file);
			bWaits = AddChoices(file) || bWaits;
			Answer(file);
		}
		SortUses();
		return End() && !bWaits;
	}

private:
	// A label that is gone, with those who refer to it.
	struct Lost_D
	{
		FString Label;
		std::vector<Use_D> Uses;
		uint32 CodeUses = 0u;
	};


	struct File_D
	{
		SAssetData Asset;
		Meta_D Meta;
		bool bTable = false;
		std::vector<FString> Labels;                        // that the source has, rows with "row:"
		std::vector<std::pair<FString, FString>> Renamed;   // `SubAssets.Renamed`: new, old
		std::vector<std::pair<FString, FString>> Answers;   // the command's: old, new
		std::map<FString, Lost_D> Lost;                     // by the label that was last the sub-asset's
		std::vector<FString> Candidates;                    // labels that nothing refers to yet
		std::vector<FString> Waiting;                       // the lost labels that an answer can still be given for
		bool bListed = false;                               // everything that is gone is asked for
		bool bAnswered = false;
	};


	[[nodiscard]] File_D* OpenFile (const SAssetId& Id)
	{
		const std::optional<SAssetData> asset = FindWholeAsset(Id);
		if (!asset.has_value())
		{
			return nullptr;
		}
		const auto [found, bNew] = Files.try_emplace(asset->Record.Value);
		File_D& file = found->second;
		if (!bNew)
		{
			return file.Asset.MountPath.IsEmpty() ? nullptr : &file;
		}
		file.bTable = View().GetRowType(asset->Record) != reflect::InvalidTypeId;
		FString why;
		if (!CanWrite(asset->MountPath))
		{
			why = "it is not written here";
		}
		else if (file.bTable && IsDocumentPath(asset->MountPath))
		{
			why = "a row of this table keeps its id by `$id`: use the fix of the row";
		}
		else if (!KnowsLabels(*asset))
		{
			why = "what is in it is not known yet: wait until it is imported";
		}
		std::optional<Meta_D> meta = why.IsEmpty() ? ReadMeta(asset->MountPath, why) : std::nullopt;
		if (meta.has_value())
		{
			why = ExplainNoMap(meta->Meta, kRenamedKey);
		}
		if (!why.IsEmpty())
		{
			Refuse(
				asset->MountPath,
				FString::Format("no rename in '{}' can be confirmed: {}", ToDisplayText(asset->MountPath), why));
			return nullptr;
		}
		file.Asset = *asset;
		file.Meta = std::move(*meta);
		for (const reflect::SDataChild& entry : file.Meta.Meta.SubAssets.GetRoot().FindChild(kRenamedKey).GetChildren())
		{
			if (const std::optional<FStringView> old = entry.Value.AsText())
			{
				file.Renamed.emplace_back(ReadLabel(file, entry.Key), FString(*old));
			}
		}
		View().ForEachSubEntry(asset->Record, [&] (SRecordId Record)
		{
			if (const std::optional<SAssetData> part = GetData(Record))
			{
				const FString label = ReadLabel(file, part->Name);
				file.Labels.push_back(label);
				if (!HasAnyFlags(part->Flags, ERecordFlags::NoBuild) && CanBeNewLabel(file, label)
					&& !IsUsed(file, *part))
				{
					file.Candidates.push_back(label);
				}
			}
		});
		return &file;
	}

	// A row's label as SubAssets.Renamed has it, "row:<key>".
	[[nodiscard]] static FString ReadLabel (const File_D& File, FStringView Text)
	{
		return File.bTable && !Text.IsEmpty() && !Text.StartsWith(kRowKind.View())
			? FString::Format("{}{}", kRowKind, Text)
			: FString(Text);
	}

	[[nodiscard]] static FStringView GetKind (FStringView Label)
	{
		const uint32 colon = Label.Find(':');
		return colon == FStringView::NotFound ? FStringView() : Label.Left(colon);
	}

	// A label that no source gives has no source to rename it in: a texture's variant, the flat mesh of a model. "material:#0"
	// is none of them: a material of the source without a name.
	[[nodiscard]] static bool IsMadeByEngine (FStringView Label)
	{
		return Label.StartsWith(kVariantKind.View()) || Label == FlatMeshLabel.View()
			|| Label == DefaultMaterialLabel.View();
	}

	[[nodiscard]] static bool CanBeNewLabel (const File_D& File, const FString& Label)
	{
		return !IsMadeByEngine(Label)
			&& std::ranges::none_of(File.Renamed, [&Label] (const auto& Entry) { return Entry.first == Label; });
	}

	[[nodiscard]] static bool IsLive (const File_D& File, const FString& Label)
	{
		return std::ranges::find(File.Labels, Label) != File.Labels.end();
	}

	// Whether somebody refers to the sub-asset. A model uses its own by itself; a row that another row of its table names is used.
	[[nodiscard]] bool IsUsed (const File_D& File, const SAssetData& Part) const
	{
		bool bUsed = false;
		View().ForEachReferencer(Part.Record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			bUsed = bUsed || File.bTable || View().GetOwner(Edge.From) != File.Asset.Record;
		});
		return bUsed
			|| (Context.CodeUses != nullptr
				&& std::ranges::any_of(
					*Context.CodeUses, [&Part] (const CodeUse_D& Use) { return Use.Resolved == Part.Id; }));
	}

	void FindLostLabels (File_D& File)
	{
		std::vector<Use_D> uses;
		View().ForEachReferencer(File.Asset.Record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			const bool bPart = Edge.bGuidTarget ? Edge.TargetId.SubId != 0u : !GetLabelOfPath(Edge).IsEmpty();
			if (bPart && !Edge.To.IsSubEntry())
			{
				AddEdge(uses, Edge, SRecordId {});
			}
		});
		if (File.bTable)
		{
			// The name of a row that is gone leads nowhere, not even to its table.
			std::ranges::move(FindEdges([&] (const SDependencyView& Edge)
			{
				return Edge.bNameTarget && !Edge.To.IsValid() && !GetRowOfName(File, Edge).IsEmpty();
			}), std::back_inserter(uses));
		}
		std::vector<FString> unknown;
		for (const Use_D& use : uses)
		{
			const FString label = use.Edge.bGuidTarget
				? FindLabelText(File, use)
				: ReadLabel(File, use.Edge.bNameTarget ? GetRowOfName(File, use.Edge) : GetLabelOfPath(use.Edge));
			if (label.IsEmpty())
			{
				unknown.push_back(use.File);
				continue;
			}
			Lost_D& lost = File.Lost[GetLastLabel(File, label)];
			lost.Uses.push_back(use);
		}
		if (Context.CodeUses != nullptr)
		{
			for (const CodeUse_D& use : *Context.CodeUses)
			{
				const FStringView label = !use.Resolved.IsValid() ? GetLabelOfPath(use.Path) : FStringView();
				const std::optional<SRecordId> owner = label.IsEmpty()
					? std::nullopt
					: View().FindByPath(use.Path.View().Left(use.Path.Len() - label.Len() - 1u));
				if (owner.has_value() && *owner == File.Asset.Record)
				{
					++File.Lost[GetLastLabel(File, ReadLabel(File, label))].CodeUses;
					AddUse(use);
				}
			}
		}
		for (auto& [label, lost] : File.Lost)
		{
			lost.Label = label;
			for (const Use_D& use : lost.Uses)
			{
				AddUse(use);
			}
		}
		if (!unknown.empty())
		{
			Note(FString::Format(
				"By an id whose label nobody knows, so that it cannot be found again here: {}.", ListNames(unknown)));
		}
	}

	// The row that an edge by name means, if it means this table.
	[[nodiscard]] FStringView GetRowOfName (const File_D& File, const SDependencyView& Edge) const
	{
		FStringView alias;
		FStringView name;
		FStringView row;
		const std::optional<SRecordId> table = SplitPrimaryText(Edge.TargetPath, alias, name, row) && !row.IsEmpty()
			? View().FindPrimary(alias, name)
			: std::nullopt;
		return table.has_value() && *table == File.Asset.Record ? row : FStringView();
	}

	// The label that is gone, as its last name: one that was renamed before is the entry whose own label is gone now.
	[[nodiscard]] static FString GetLastLabel (const File_D& File, const FString& Label)
	{
		const auto entry = std::ranges::find_if(
			File.Renamed, [&] (const auto& Entry) { return Entry.second == Label && !IsLive(File, Entry.first); });
		return entry != File.Renamed.end() ? entry->first : Label;
	}

	// The label whose id the part has: a label that got its id from an older one hands that id on.
	[[nodiscard]] static FString GetFirstLabel (const File_D& File, const FString& Last)
	{
		const auto entry =
			std::ranges::find_if(File.Renamed, [&Last] (const auto& Entry) { return Entry.first == Last; });
		return entry != File.Renamed.end() ? entry->second : Last;
	}

	// Whether the source has a part again that has the first label of Last, and so its id: Last can only be that one.
	[[nodiscard]] static bool IsTakenBack (const File_D& File, const FString& Last)
	{
		const FString first = GetFirstLabel(File, Last);
		return first != Last && IsLive(File, first) && CanBeNewLabel(File, first);
	}

	// An edge by id has no label: the meta may know it, else the file that refers says it beside the id.
	[[nodiscard]] FString FindLabelText (const File_D& File, const Use_D& Use)
	{
		const uint64 wanted = Use.Edge.TargetId.SubId;
		for (const auto& [label, old] : File.Renamed)
		{
			for (const FString& known : { label, old })
			{
				if (MakeSubId(known) == wanted)
				{
					return known;
				}
			}
		}
		std::map<SAssetId, FString>& labels = ReadLabelsOf(Use);
		const auto found = labels.find(Use.Edge.TargetId);
		return found != labels.end() ? found->second : FString();
	}

	[[nodiscard]] std::map<SAssetId, FString>& ReadLabelsOf (const Use_D& Use)
	{
		const auto [found, bNew] = LabelsByFile.try_emplace(Use.File);
		std::map<SAssetId, FString>& labels = found->second;
		if (!bNew)
		{
			return labels;
		}
		const auto add = [&labels] (const SArchiveRef& Reference)
		{
			const FString label = Reference.IsRow() ? FString::Format("{}{}", kRowKind, Reference.Row) : Reference.Sub;
			// A row with an id says a key that never had that id, or no longer.
			if (!label.IsEmpty() && MakeSubId(label) == Reference.Id.SubId)
			{
				labels.emplace(Reference.Id, label);
			}
		};
		SDocumentRead document;
		if (IsDocumentPath(Use.File) && ReadDocumentForWrite(*Context.Mounts, Use.File, document))
		{
			ForEachReference(document.Tree.GetRoot(), add);
		}
		FString why;
		if (const std::optional<Meta_D> meta = ReadMeta(Use.File, why))
		{
			ForEachReference(meta->Meta.SubAssets.GetRoot(), add);
		}
		return labels;
	}

	// The lines of the file's labels that are gone; true: one of them waits for an answer.
	[[nodiscard]] bool AddChoices (File_D& File)
	{
		const size_t first = Out.Choices.size();
		bool bWaits = false;
		const auto addLine = [&] (const FString& Label, const Lost_D* Lost, const FString& Answer)
		{
			PlanChoice_D& choice = Out.Choices.emplace_back();
			choice.Subject = Label;
			choice.Uses = Lost != nullptr ? static_cast<uint32>(Lost->Uses.size()) + Lost->CodeUses : 0u;
			const bool bMade = IsMadeByEngine(Label);
			const bool bTakenBack = IsTakenBack(File, Label);
			if (bTakenBack)
			{
				choice.Candidates.push_back(GetFirstLabel(File, Label));
			}
			for (const FString& candidate : File.Candidates)
			{
				if (!bMade && !bTakenBack && GetKind(candidate) == GetKind(Label))
				{
					choice.Candidates.push_back(candidate);
				}
			}
			choice.Proposed = !Answer.IsEmpty() ? Answer
				: choice.Candidates.size() == 1u ? choice.Candidates.front()
				: FString();
			if (Answer.IsEmpty() && bMade)
			{
				choice.Refusal = "the file's settings make it, not its source";
			}
			else if (Answer.IsEmpty() && choice.Candidates.empty())
			{
				choice.Refusal = "nothing of its kind is new in the file";
			}
			bWaits = bWaits || Answer.IsEmpty();
			if (Answer.IsEmpty() && choice.Refusal.IsEmpty())
			{
				File.Waiting.push_back(Label);
			}
		};
		for (const auto& [old, label] : File.Answers)
		{
			const FString last = GetLastLabel(File, old);
			const auto lost = File.Lost.find(last);
			addLine(last, lost != File.Lost.end() ? &lost->second : nullptr, label);
		}
		if (File.bListed)
		{
			for (const auto& [label, lost] : File.Lost)
			{
				if (std::none_of(
					Out.Choices.begin() + first, Out.Choices.end(),
					[&label] (const PlanChoice_D& Choice) { return Choice.Subject == label; }))
				{
					addLine(label, &lost, {});
				}
			}
			if (File.Lost.empty() && !File.bAnswered)
			{
				Refuse(
					File.Asset.MountPath,
					FString::Format(
						"nothing refers to a part of '{}' that is gone", ToDisplayText(File.Asset.MountPath)));
			}
		}
		// Two cannot have become one: then a person has to say which of them did.
		for (size_t index = first; index < Out.Choices.size(); ++index)
		{
			const FString proposed = Out.Choices[index].Proposed;
			const auto isSame = [&proposed] (const PlanChoice_D& Choice) { return Choice.Proposed == proposed; };
			if (index >= first + File.Answers.size() && !proposed.IsEmpty()
				&& std::count_if(Out.Choices.begin() + first, Out.Choices.end(), isSame) > 1)
			{
				for (size_t other = index; other < Out.Choices.size(); ++other)
				{
					Out.Choices[other].Proposed = isSame(Out.Choices[other]) ? FString() : Out.Choices[other].Proposed;
				}
			}
		}
		return bWaits;
	}

	void Answer (File_D& File)
	{
		CDataTreeEdit edit = EditSubAssets(File.Meta.Meta);
		std::vector<ReferenceChange_D> changes;
		std::map<FString, std::vector<const Use_D*>> rewritten;   // by file
		std::vector<FString> stillLost;
		std::unordered_set<FString> given;
		bool bChanged = false;
		for (const auto& [asked, label] : File.Answers)
		{
			if (label.IsEmpty())
			{
				continue;   // the line waits
			}
			const FString last = GetLastLabel(File, asked);
			if (!CheckAnswer(File, last, label, given))
			{
				continue;
			}
			const FString older = GetFirstLabel(File, last);
			uint32 map = edit.FindChild(edit.GetRoot(), kRenamedKey);
			if (!edit.IsValid(map) || edit.GetKind(map) != reflect::EDataNodeKind::Map)
			{
				map = edit.SetMap(edit.GetRoot(), kRenamedKey);
			}
			(void)edit.Remove(map, last);
			if (File.bTable)
			{
				(void)edit.Remove(map, last.View().RightChop(kRowKind.Len()));
			}
			if (label != older)
			{
				(void)edit.SetScalar(map, label, older);
			}
			else if (edit.GetCount(map) == 0u)
			{
				(void)edit.Remove(edit.GetRoot(), kRenamedKey);   // the part has its first name again, and by that its id
			}
			MoveLines(File, edit, last, label);
			if (older != last && !IsLive(File, older))
			{
				MoveLines(File, edit, older, label);
			}
			bChanged = true;
			if (older != last)
			{
				FollowSecondRename(File, last, older, label, changes, rewritten, stillLost);
			}
		}
		// A line that waits changes nothing yet, but whoever answers it is told now what goes with the answer. The label that it
		// will be makes no difference to that.
		for (const FString& last : File.Waiting)
		{
			if (const FString first = GetFirstLabel(File, last); first != last)
			{
				FollowSecondRename(File, last, first, first, changes, rewritten, stillLost);
			}
		}
		if ((!bChanged && File.Waiting.empty()) || !Out.Refusals.empty())
		{
			return;
		}
		FString why;
		if (bChanged && (!edit.Finish(File.Meta.Meta.SubAssets) || !AddMeta(File.Meta, Out.Op.Steps, why)))
		{
			Refuse(File.Asset.MountPath, why.IsEmpty() ? FString("its meta cannot be written") : std::move(why));
			return;
		}
		if (File.Meta.bCommented)
		{
			Commented.push_back(File.Meta.Path);
		}
		for (const auto& [path, uses] : rewritten)
		{
			const bool bInMeta = std::ranges::any_of(uses, [] (const Use_D* Use) { return StandsInMeta(Use->Edge); });
			const bool bInFile = !std::ranges::all_of(uses, [] (const Use_D* Use) { return StandsInMeta(Use->Edge); });
			// A model whose own meta names a part of the model: that meta is written above already.
			if (path == File.Asset.MountPath || !Rewrite(path, changes, bInMeta, bInFile, Out.Op.Steps, why))
			{
				stillLost.push_back(path);
			}
		}
		if (!stillLost.empty())
		{
			Note(FString::Format(
				"These say a name that the part had in between, and have to be changed by hand: {}.",
				ListNames(stillLost)));
		}
		Out.Op.PlannedGuids.push_back(File.Asset.Id.Guid);
	}

	// What else the meta says of a part, the file that is used for it and its settings, it says by the part's label of today.
	void MoveLines (const File_D& File, CDataTreeEdit& Edit, const FString& Old, const FString& New)
	{
		// A row's line has its key, with "row:" or without.
		const std::vector<uint32> prefixes = File.bTable ? std::vector { 0u, kRowKind.Len() } : std::vector { 0u };
		for (const FStringView section : { kRemapKey.View(), kOverridesKey.View() })
		{
			const uint32 map = Edit.FindChild(Edit.GetRoot(), section);
			const auto hasLine = [&] (const FString& Label, uint32 Prefix)
			{
				return Edit.IsValid(Edit.FindChild(map, Label.View().RightChop(Prefix)));
			};
			for (const uint32 prefix : prefixes)
			{
				if (!hasLine(Old, prefix))
				{
					continue;
				}
				if (std::ranges::any_of(prefixes, [&] (uint32 Prefix) { return hasLine(New, Prefix); }))
				{
					Note(FString::Format(
						"'SubAssets.{}' in the meta has a line for '{}' already: the one for '{}' stays as it is, and does nothing.",
						section, ToDisplayText(New), ToDisplayText(Old)));
				}
				else
				{
					(void)Edit.Rename(map, Old.View().RightChop(prefix), New.View().RightChop(prefix));
				}
			}
		}
	}

	[[nodiscard]] bool CheckAnswer (
		const File_D& File,
		const FString& Old,
		const FString& New,
		std::unordered_set<FString>& Given)
	{
		const FString file = ToDisplayText(File.Asset.MountPath);
		FString why;
		if (IsLive(File, Old))
		{
			why = FString::Format("'{}' still has '{}': nothing was renamed", file, ToDisplayText(Old));
		}
		else if (!IsLive(File, New))
		{
			why = FString::Format("'{}' has no '{}'", file, ToDisplayText(New));
		}
		else if (GetKind(Old) != GetKind(New) || IsMadeByEngine(Old) || IsMadeByEngine(New))
		{
			why = FString::Format("'{}' cannot have become '{}'", ToDisplayText(Old), ToDisplayText(New));
		}
		else if (IsTakenBack(File, Old) && New != GetFirstLabel(File, Old))
		{
			why = FString::Format(
				"'{}' is what '{}' was first, and is in the file again: it can only be that",
				ToDisplayText(GetFirstLabel(File, Old)), ToDisplayText(Old));
		}
		else if (!CanBeNewLabel(File, New))
		{
			why = FString::Format("'{}' is the new name of another part already", ToDisplayText(New));
		}
		else if (!Given.insert(New).second)
		{
			why = FString::Format("'{}' cannot be the new name of two parts", ToDisplayText(New));
		}
		if (!why.IsEmpty())
		{
			Refuse(File.Asset.MountPath, std::move(why));
			return false;
		}
		return true;
	}

	/**
	 * Renamed for the second time: the entry that made Last lead to the part goes, so whoever says Last has to say Label now.
	 * Whoever says Older needs nothing, that is the part's id.
	 */
	void FollowSecondRename (
		const File_D& File,
		const FString& Last,
		const FString& Older,
		const FString& Label,
		std::vector<ReferenceChange_D>& Changes,
		std::map<FString, std::vector<const Use_D*>>& OutFiles,
		std::vector<FString>& OutStillLost) const
	{
		const auto lost = File.Lost.find(Last);
		if (lost == File.Lost.end())
		{
			return;
		}
		const uint64 lastId = MakeSubId(Last);
		// The id of a label that another part had is that part's still: then the older one says which is meant.
		const bool bOfAnother = Label != Older
			&& std::ranges::any_of(File.Renamed, [&Label] (const auto& Entry) { return Entry.second == Label; });
		for (const Use_D& use : lost->second.Uses)
		{
			const FString said = use.Edge.bGuidTarget
				? FString()
				: ReadLabel(File, use.Edge.bNameTarget ? GetRowOfName(File, use.Edge) : GetLabelOfPath(use.Edge));
			if (use.Edge.bGuidTarget ? use.Edge.TargetId.SubId != lastId : said != Last)
			{
				continue;
			}
			if (!ExplainUnwritable(use.File, use.Edge).IsEmpty() || !CanWrite(use.File))
			{
				AddOnce(OutStillLost, use.File);
				continue;
			}
			const FStringView key = Label.View().RightChop(File.bTable ? kRowKind.Len() : 0u);
			Changes.push_back(ReferenceChange_D::OfReference(
				use.Edge.TargetId,
				File.bTable
					? SArchiveRef::MakeRow(File.Asset.Id.Guid, key, File.Asset.MountPath, MakeSubId(Older))
					: SArchiveRef::MakeSub(File.Asset.Id.Guid, bOfAnother ? Older.View() : key, File.Asset.MountPath)));
			OutFiles[use.File].push_back(&use);
		}
	}

	std::map<uint32, File_D> Files;   // by record
	std::map<FString, std::map<SAssetId, FString>> LabelsByFile;
};
}


bool MaySayWhatGoes (const CRegistryView& View, const SAssetCommand& Command, const CDataTree& Document)
{
	if (Command.Kind != AssetCommandKind_E::Consolidate)
	{
		return Command.Kind == AssetCommandKind_E::PruneAliases;
	}
	return std::ranges::any_of(Command.Items, [&View, &Document] (const AssetCommandItem_D& Item)
	{
		const std::optional<SRecordId> gone = View.Find(Item.Asset);
		bool bHasParts = false;
		if (gone.has_value())
		{
			View.ForEachSubEntry(*gone, [&bHasParts] (SRecordId) { bHasParts = true; });
		}
		return gone.has_value() && (bHasParts || RefersTo(View, Document.GetRoot(), *gone));
	});
}

bool PlanConsolidate (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	return ConsolidatePlanner_T(Context, Command, Out).Plan();
}

bool PlanReplaceReferences (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	return ReplacePlanner_T(Context, Command, Out).Plan();
}

bool PlanRefreshReferences (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	return RefreshPlanner_T(Context, Command, Out).Plan();
}

bool PlanPruneAliases (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	return PrunePlanner_T(Context, Command, Out).Plan();
}

bool PlanExtractMaterials (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	return ExtractPlanner_T(Context, Command, Out).Plan();
}

bool PlanConfirmRename (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	return ConfirmPlanner_T(Context, Command, Out).Plan();
}

std::vector<FString> FindLostComments (const CMountTable& Mounts, const SAssetOp& Op)
{
	std::vector<FString> files;
	for (const SAssetOpStep& step : Op.Steps)
	{
		if (step.Kind != EAssetOpStep::WriteFile || step.Prior != EAssetOpPrior::Holds)
		{
			continue;
		}
		const std::optional<std::filesystem::path> file = Mounts.FromMountPath(step.Path);
		const std::optional<FString> text = file.has_value() ? platform::ReadFileText(*file) : std::nullopt;
		if (text.has_value() && HasTextComments(*text))
		{
			files.push_back(step.Path);
		}
	}
	return files;
}

FString DescribeLostComments (std::span<const FString> Files)
{
	std::vector<FString> files;
	for (const FString& path : Files)
	{
		AddOnce(files, path);
	}
	return FString::Format(
		"The # comments go in {}: a file that the engine writes keeps none, only what stands under $note.",
		ListNames(files));
}

bool KeepRetiredIds (const PlanContext_H& Context, const SAssetCommand& Command, std::vector<SDiagnostic>& OutProblems)
{
	std::vector<const SMount*> done;
	bool bKept = true;
	for (const AssetCommandItem_D& item : Command.Items)
	{
		const std::optional<SRecordId> record = Context.View->Find(item.Asset);
		SAssetData data;
		const SMount* const mount = record.has_value() && Context.View->GetRecord(*record, data)
			? Context.Mounts->Find(GetMountNameOf(data.MountPath))
			: nullptr;
		if (mount == nullptr
			|| std::ranges::any_of(
				done, [mount] (const SMount* Other) { return Other->OwnerRoot == mount->OwnerRoot; }))
		{
			continue;
		}
		done.push_back(mount);
		std::vector<MountId> mounts;
		for (const SMount& other : Context.Mounts->GetMounts())
		{
			if (other.OwnerRoot == mount->OwnerRoot && Context.Rules != nullptr
				&& Context.Rules->GetSafety(other.Name).bIdLedger)
			{
				mounts.push_back(other.Id);
			}
		}
		if (mounts.empty())
		{
			continue;
		}
		const SIdLedgerUpdate update =
			UpdateIdLedger(mount->OwnerRoot, *Context.View, mounts, Context.Writer->FindProvider(data.MountPath));
		if (!update.Error.IsEmpty())
		{
			OutProblems.push_back(MakeProblem(
				*Context.Writer, ESeverity::Error, 0u, data.MountPath,
				FString::Format("the id ledger was not written, and an old id would be lost: {}", update.Error)));
			bKept = false;
		}
	}
	return bKept;
}


IdLedgerLines_T::IdLedgerLines_T (const PlanContext_H& InContext)
	: View(InContext.View)
{
	std::set<std::filesystem::path> done;
	const std::span<const SMount> mounts = InContext.Mounts != nullptr && InContext.Rules != nullptr
		? InContext.Mounts->GetMounts()
		: std::span<const SMount>();
	for (const SMount& mount : mounts)
	{
		SIdLedger ledger;
		if (!InContext.Rules->GetSafety(mount.Name).bIdLedger || !done.insert(mount.OwnerRoot).second
			|| !ReadIdLedger(mount.OwnerRoot, ledger))
		{
			continue;
		}
		for (const SIdLedgerEntry& entry : ledger.Entries)
		{
			if (entry.Kind == EIdLedgerKind::FormerName)
			{
				Names[entry.RetiredName.FoldCase()].insert(entry.Canonical);
			}
			else
			{
				Lines[entry.Retired].insert(entry.Canonical);
			}
		}
	}
	View->ForEachRecord([this] (SRecordId Record)
	{
		View->ForEachFormerName(Record, [&] (FStringView Name, EFormerNameSource Source, bool)
		{
			SAssetData data;
			if (Source == EFormerNameSource::Meta && View->GetRecord(Record, data))
			{
				const FStringView alias = GetPrimaryAlias(data.AssetType, data.Type);
				FormerNames[FString::Format("{}:{}", alias, Name).FoldCase()].push_back(Record);
			}
		});
		View->ForEachFormerPath(
			Record, [&] (FStringView Path) { FormerPaths[FString(Path).FoldCase()].push_back(Record); });
	});
}

std::optional<SRecordId> IdLedgerLines_T::Find (
	const SAssetId& Id,
	const std::set<SGuid>& Gone,
	const SAssetId& Added) const
{
	Known_T known;
	return Follow(Id, Gone, Added, known);
}

std::vector<SRecordId> IdLedgerLines_T::FindFormer (
	const FormerTexts_T& Texts,
	FStringView Text,
	const std::set<SGuid>& Gone) const
{
	std::vector<SRecordId> staying;
	if (const auto found = Texts.find(FString(Text).FoldCase()); found != Texts.end())
	{
		std::ranges::copy_if(found->second, std::back_inserter(staying), [&] (SRecordId Record)
		{
			SAssetData data;
			return View->GetRecord(Record, data) && !Gone.contains(data.Id.Guid);
		});
	}
	return staying;
}

std::optional<SRecordId> IdLedgerLines_T::FindPath (FStringView Text, const std::set<SGuid>& Gone) const
{
	// The whole text first, then without its last "#label" and so on: a file's name may hold a '#'.
	for (uint32 split = Text.Len(); split != FStringView::NotFound; split = Text.Left(split).FindLast('#'))
	{
		FString first;   // of several the registry takes the first in the order of the files
		for (const SRecordId record : FindFormer(FormerPaths, Text.Left(split), Gone))
		{
			SAssetData data;
			if (View->GetRecord(record, data) && (first.IsEmpty() || data.MountPath.FoldCase() < first.FoldCase()))
			{
				first = data.MountPath;
			}
		}
		if (!first.IsEmpty())
		{
			return View->FindByPath(FString::Format("{}{}", first, Text.RightChop(split)));
		}
	}
	return std::nullopt;
}

std::optional<SRecordId> IdLedgerLines_T::FindName (
	FStringView Text,
	const std::set<SGuid>& Gone,
	bool& bOutFormer) const
{
	bOutFormer = false;
	FStringView alias;
	FStringView name;
	FStringView row;
	if (!SplitPrimaryText(Text, alias, name, row))
	{
		return std::nullopt;
	}
	const FString key = FString::Format("{}:{}", alias, name).FoldCase();
	std::optional<SRecordId> only;
	if (const std::vector<SRecordId> assets = FindFormer(FormerNames, key, Gone); !assets.empty())
	{
		bOutFormer = true;
		only = assets.size() == 1u ? std::optional(assets.front()) : std::nullopt;
		return only.has_value() && !row.IsEmpty() ? View->FindRowRedirected(*only, row) : only;
	}
	const auto lines = Names.find(key);
	for (const SAssetId& asset : lines != Names.end() ? lines->second : std::set<SAssetId>())
	{
		const std::optional<SRecordId> found = Find(asset, Gone);
		if (found.has_value() && only.has_value() && *found != *only)
		{
			return std::nullopt;
		}
		only = found.has_value() ? found : only;
	}
	return only.has_value() && !row.IsEmpty() ? View->FindRowRedirected(*only, row) : only;
}

// What Id finds today, if that stays.
std::optional<SRecordId> IdLedgerLines_T::FindStaying (const SAssetId& Id, const std::set<SGuid>& Gone) const
{
	const std::optional<SRecordId> record = Gone.contains(Id.Guid) ? std::nullopt : View->Find(Id);
	SAssetData owner;
	const bool bStays =
		record.has_value() && View->GetRecord(View->GetOwner(*record), owner) && !Gone.contains(owner.Id.Guid);
	return bStays ? record : std::nullopt;
}

std::optional<SRecordId> IdLedgerLines_T::Follow (
	const SAssetId& Id,
	const std::set<SGuid>& Gone,
	const SAssetId& Added,
	Known_T& Known) const
{
	const auto [known, bNew] = Known.try_emplace(Id);
	if (!bNew)
	{
		return known->second;
	}
	const SAssetId whole { Id.Guid, 0u };
	if (FindStaying(whole, Gone).has_value())
	{
		known->second = FindStaying(Id, Gone);
		return known->second;
	}
	// The line that answers for an id, by where it leads.
	const auto choose = [&] (const SAssetId& Retired)
	{
		const auto found = Lines.find(Retired);
		std::set<SAssetId> lines = found != Lines.end() ? found->second : std::set<SAssetId>();
		if (Added.IsValid() && Retired == Id)
		{
			lines.insert(Added);
		}
		std::pair<SAssetId, std::optional<SRecordId>> last;
		for (const SAssetId& line : lines)
		{
			if (const std::optional<SRecordId> lead = Follow(line, Gone, SAssetId {}, Known); lead.has_value())
			{
				last = { line, lead };
			}
		}
		return last;
	};
	std::optional<SRecordId> lead = choose(Id).second;
	if (!lead.has_value() && Id.SubId != 0u)
	{
		if (const auto [asset, there] = choose(whole); there.has_value())
		{
			lead = Follow(SAssetId { asset.Guid, Id.SubId }, Gone, SAssetId {}, Known);
		}
	}
	known->second = lead;
	return lead;
}
}
#endif
