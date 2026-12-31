#include "Assets/Meta/ProblemList.h"

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <utility>

#include "Assets/Archive.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Browsing/PickerQuery.h"
#include "Assets/Cook/CookReport.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/Discovery/MountScanner.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSet.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/DocumentWriters.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Tools/BlenderTool.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Assets/Vcs/VcsStatusTable.h"
#include "Config/Config.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/ReflectedAccess.h"
#include "Reflect/TypeRegistry.h"
#include "Text/Uri.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
// The mount of a mount path, by its name.
[[nodiscard]] const SMount* FindMountOf (const CMountTable& Mounts, FStringView MountPath) noexcept
{
	FStringView mountName;
	FStringView relative;
	return SplitMountPath(MountPath, mountName, relative) ? Mounts.Find(mountName) : nullptr;
}

// The asset of Subject in View: a meta's source; a sub-entry's file ("<file>#<label>", when the whole is no file of View and
// the part before its last '#' is); else Subject.
[[nodiscard]] FStringView FindAsset (const CRegistryView& View, FStringView Subject)
{
	const FStringView asset = GetProblemAsset(Subject);
	if (View.FindFile(asset).has_value())
	{
		return asset;
	}
	const uint32 hash = asset.FindLast('#');
	if (hash != FStringView::NotFound && hash > 0u && View.FindFile(asset.Left(hash)).has_value())
	{
		return asset.Left(hash);
	}
	return asset;
}


struct SPortableThenBytes
{
	bool operator() (const FString& A, const FString& B) const noexcept { return LessPortableThenBytes(A, B); }
};


[[nodiscard]] bool FoldEqual (FStringView A, FStringView B) noexcept
{
	return SStringEqualIgnoreCase {}(A, B);
}

[[nodiscard]] FString DescribeGuids (std::span<const SGuid> Guids)
{
	FString text;
	for (const SGuid& guid : Guids)
	{
		text += text.IsEmpty() ? "{" : ", {";
		text += guid.ToString();
		text += '}';
	}
	return text;
}

[[nodiscard]] FString DisplayLeaf (FStringView MountPath)
{
	return unicode::ToDisplayText(GetMountPathLeaf(MountPath));
}

// What a CreateMeta gives its file, from the identity the registry stored for it (not from the problem's code: a refused
// create's VCS002 asks the same).
enum class ECreateKind : uint8
{
	First,     // the file never had a meta-given GUID (none, PendingMeta, provisional): META001, or its refusal retried
	Again,     // the identity it had: a lost meta (META008)
	NewGuid,   // another identity: a meta swap's old source, whose GUID now lives in another meta (META008)
};

[[nodiscard]] ECreateKind ClassifyCreate (const SLifecycleAction& Action, const CRegistryView* View)
{
	const std::optional<SStoredFile> stored = View != nullptr ? FindStoredFile(*View, Action.Path) : std::nullopt;
	if (!stored.has_value() || !HasMetaGivenGuid(*stored, Action.Path))
	{
		return ECreateKind::First;
	}
	return Action.Guid.IsValid() && stored->Guid == Action.Guid ? ECreateKind::Again : ECreateKind::NewGuid;
}

// The button of a lifecycle action, and what it does.
void DescribeAction (
	const SLifecycleAction& Action,
	const SDiagnostic& Problem,
	const CRegistryView* View,
	SProblemFixIt& Out)
{
	switch (Action.Kind)
	{
		case ELifecycleAction::CreateMeta:
		{
			const ECreateKind kind = Problem.Code == Meta001 ? ECreateKind::First : ClassifyCreate(Action, View);
			const FString guid = Action.Guid.IsValid()
				? FString::Format("GUID {{{}}}", Action.Guid.ToString())
				: FString("a random GUID");
			if (kind == ECreateKind::First)
			{
				Out.Label = "Create its meta";
				Out.Text = FString::Format("writes {}.meta with {}", DisplayLeaf(Action.Path), guid);
			}
			else if (kind == ECreateKind::Again)
			{
				Out.Label = "Create its meta again";
				Out.Text = FString::Format(
					"writes a new {}.meta with its own {}: the settings the lost meta held are gone",
					DisplayLeaf(Action.Path), guid);
			}
			else
			{
				Out.Label = "Give it a new GUID";
				Out.Text = FString::Format(
					"writes a new {}.meta with {}: a new identity, since its old meta now belongs to another file",
					DisplayLeaf(Action.Path), guid);
			}
			break;
		}
		case ELifecycleAction::RestoreMeta:
			Out.Label = "Restore the verified copy";
			Out.Text = FString::Format(
				"writes the registry's verified copy of {}.meta back, byte for byte", DisplayLeaf(Action.Path));
			break;
		case ELifecycleAction::MoveMeta:
			Out.Label = FString::Format("Relink {}", DisplayLeaf(Action.Path));
			Out.Text = FString::Format(
				"moves {} to {}: the file takes that meta's identity", unicode::ToDisplayText(Action.Path),
				unicode::ToDisplayText(Action.ToPath));
			break;
		case ELifecycleAction::FixMetaCase:
			Out.Label = "Rename the meta to its source's case";
			Out.Text = FString::Format(
				"renames {} to {}", unicode::ToDisplayText(Action.Path), unicode::ToDisplayText(Action.ToPath));
			break;
		case ELifecycleAction::ReGuid:
		{
			const SGuid old = Action.Remap.empty() ? SGuid {} : Action.Remap.front().first;
			Out.Label = "Give the copy a new GUID";
			Out.Text = FString::Format(
				"re-GUIDs every copy of {{{}}} as one set, their references to each other remapped; {} gets {{{}}}",
				old.ToString(), unicode::ToDisplayText(Action.Path),
				Action.Guid.IsValid() ? Action.Guid.ToString() : FString("a random GUID"));
			break;
		}
		case ELifecycleAction::KeepAliasB:
			Out.Label = FString::Format("Keep {{{}}}", Action.Guid.ToString());
			Out.Text = FString::Format(
				"rewrites {} with GUID {{{}}}, and {} as its aliases", unicode::ToDisplayText(Action.Path),
				Action.Guid.ToString(), DescribeGuids(Action.Aliases));
			break;
		case ELifecycleAction::PinRow:
			Out.Label = FString::Format("Pin row {}", Action.Row);
			Out.Text = FString::Format(
				"writes $id: ${:016x} into row {} of {}, so the references to the id it lost name it again", Action.Pin,
				Action.Row, unicode::ToDisplayText(Action.Path));
			break;
	}
	if (Problem.Code == Vcs002)
	{
		Out.Label = "Retry: " + Out.Label;
	}
}

// The command that fixes /Engine from its own checkout, for a process that does not write it (edit [14]).
[[nodiscard]] FString MakeEngineFixCommand (const SMount& Engine)
{
	return FString::Format(
		"\"{}\" assets fix --engine", FString::FromPath((Engine.OwnerRoot / "FRT.bat").make_preferred()));
}

// A META008 whose meta was lost, as the lifecycle's own fix-its say: it brings the identity back (the verified copy, or a
// meta created with the stored GUID). A meta swap (its GUID lives in another meta now) and a new file an orphan matches get
// neither, and a VCS restore would duplicate a GUID or name a file the VCS never had.
[[nodiscard]] bool IsLostMeta (std::span<const SProblemFixIt> FixIts, const CRegistryView* View)
{
	return std::any_of(FixIts.begin(), FixIts.end(), [&] (const SProblemFixIt& Fix)
	{
		if (Fix.Command.Repairs.empty())
		{
			return false;
		}
		const SLifecycleAction& action = Fix.Command.Repairs.front();
		return action.Kind == ELifecycleAction::RestoreMeta
			|| (action.Kind == ELifecycleAction::CreateMeta && ClassifyCreate(action, View) == ECreateKind::Again);
	});
}

// Whether Problem is of a file that a repair could not be made for, since an operation is unfinished that has to be over first
// (CAssetWriter::Run says so).
[[nodiscard]] bool HasToWaitForOperation (const SDiagnostic& Problem)
{
	return Problem.Code == 0u && Problem.Message.View().Contains(" has to be finished or abandoned first");
}

// Why this process does not write Mount; empty: it does.
[[nodiscard]] FString ExplainNotWritten (const SProblemFixContext& Context, const SMount* Mount)
{
	if (Mount == nullptr)
	{
		return "it is in no folder that this project takes its content from";
	}
	if (Context.Repairs->GetWriterOf(Mount->Id) != nullptr)
	{
		return {};
	}
	if (!Context.WhyReader.IsEmpty())
	{
		return Context.WhyReader;
	}
	return Mount->Kind == EMountKind::Engine
		? FString(
			"the engine's own content is read-only for a project: \"File > Edit engine content\" lets it change that, "
			"unless another editor or tool does")
		: FString::Format("nothing is written to /{} from here", Mount->Name);
}

[[nodiscard]] SProblemEntry MakeEntry (const CRegistryView& View, SDiagnostic Problem)
{
	SProblemEntry entry;
	entry.Asset = FString(FindAsset(View, Problem.Subject));
	entry.bFolder = View.FindFolder(entry.Asset).has_value();
	const std::optional<SRecordId> record = entry.bFolder ? std::nullopt : View.FindByPath(entry.Asset);
	if (SAssetData data; record.has_value() && View.GetRecord(*record, data))
	{
		entry.Id = data.Id;
		entry.Type = FormatColumnValues(View, *record, "$Type");
		if (Problem.Code == Imp010)
		{
			const FStringView name = View.GetImporterName(*record);
			const SImporterDesc* const importer = FindImporter(name);
			entry.Cause = FString::Format("{} is not available", name);
			entry.Tool = importer != nullptr ? FString(GetExternalTool(*importer)) : FString();
		}
	}
	entry.Problem = std::move(Problem);
	return entry;
}

/**
 * Finds the value of a document that Entry's field is in (SProblemEntry::Source, Field). A row's key may hold dots: a path that
 * may be of two rows, "Rows.A.Stats.Icon" of "A" and of "A.Stats", is of none.
 */
void FindSource (const CRegistryView& View, SProblemEntry& Entry)
{
	const FStringView path = Entry.Problem.FieldPath;
	if (!Entry.Id.IsValid() || path.IsEmpty() || !IsDocumentPath(Entry.Asset))
	{
		return;
	}
	const std::optional<SRecordId> record = View.Find(Entry.Id);
	const FStringView rest = path.StartsWith("Rows.") ? path.RightChop(5u) : FStringView();
	const reflect::TypeId rowType = record.has_value() ? View.GetRowType(*record) : reflect::InvalidTypeId;
	if (rest.IsEmpty() || rowType == reflect::InvalidTypeId)
	{
		Entry.Source = Entry.Id;
		Entry.Field = FString(path);
		return;
	}
	for (uint32 dot = rest.FindLast('.'); dot != FStringView::NotFound && dot > 0u; dot = rest.Left(dot).FindLast('.'))
	{
		const FStringView field = rest.RightChop(dot + 1u);
		const uint32 last = field.FindLast('.');
		// "50.Icon" of a row "Cal" beside the row "Cal.50" is no field of its type.
		if (last != FStringView::NotFound
			&& !reflect::ResolveReflectedPath(reflect::CTypeRegistry::Get(), rowType, field.Left(last)).bValid)
		{
			continue;
		}
		SAssetData row;
		if (const std::optional<SRecordId> found = View.FindRow(*record, rest.Left(dot));
			!found.has_value() || !View.GetRecord(*found, row))
		{
			continue;
		}
		if (Entry.Source.IsValid())
		{
			Entry.Source = {};
			Entry.Field.Clear();
			return;
		}
		Entry.Source = row.Id;
		Entry.Field = FString(field);
	}
}

#if FRT_WITH_DEV_TOOLS
// The types that meta::AllowedTypes gives a field that Type's references list; empty: it has none.
[[nodiscard]] std::vector<reflect::TypeId> FindAllowedTypes (
	const reflect::STypeInfo& Type,
	const reflect::SReferenceInfo& Reference)
{
	std::vector<reflect::TypeId> allowed;
#if FRT_WITH_EDITOR_DATA
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const reflect::STypeInfo* owner = &Type;
	const reflect::SFieldMeta* meta = nullptr;   // of the last step, the field itself
	for (const uint16 step : Reference.FieldPath)
	{
		if (owner == nullptr)
		{
			return allowed;
		}
		if (step == reflect::FieldPathBaseStep)
		{
			owner = types.Get(owner->Base);
			continue;
		}
		if (step >= owner->Fields.size())
		{
			return allowed;
		}
		const bool bDescribed = owner->bBound && owner->Desc != nullptr && step < owner->Desc->Fields.size();
		meta = bDescribed ? owner->Desc->Fields[step].Meta : nullptr;
		owner = types.Get(owner->Fields[step].Type);
		while (owner != nullptr && reflect::detail::IsContainerKind(owner->Kind))
		{
			owner = types.Get(owner->Element);
		}
	}
	for (const FStringLiteral& name : meta != nullptr ? meta->AllowedTypes : std::span<const FStringLiteral>())
	{
		if (const reflect::STypeLookup found = types.Find(name); found.Type != reflect::InvalidTypeId)
		{
			allowed.push_back(found.Type);
		}
	}
#else
	(void)Type;
	(void)Reference;
#endif
	return allowed;
}


// Finds what the broken references of a list are about (SProblemEntry::Reference). For the problems of one asset after another:
// it keeps what it read of the last one. On a worker, for it may read documents.
class BrokenReferences_T
{
public:
	BrokenReferences_T (const CRegistryView& InView, const CMountTable* InMounts)
		: View(InView)
		, Mounts(InMounts)
		, Candidates(InView, Lists)
	{}

	void Describe (SProblemEntry& Entry)
	{
		const uint32 code = Entry.Problem.Code;
		if ((code != kRef001 && code != Ref002 && code != kRef005 && code != Ref006) || !Entry.Id.IsValid())
		{
			return;
		}
		BrokenReference_D& reference = Entry.Reference;
		if (const FStringView file = GetMissingCompanion(Entry.Problem); !file.IsEmpty())
		{
			reference.Text = FString(file);   // it is brought back, not named anew: nothing else would do
			return;
		}
		Read(Entry);
		bool bSeveral = false;
		const SDependencyView* const edge = FindEdge(code, Entry.Problem.FieldPath, bSeveral);
		if (bSeveral)
		{
			return;
		}
		if (edge == nullptr)
		{
			// The id ledger's: the row is the asset's own.
			reference.File = code == Ref002 ? Entry.Asset : FString();
			return;
		}
		if (SAssetData row; edge->From.IsSubEntry() && IsDocumentPath(Entry.Asset) && View.GetRecord(edge->From, row))
		{
			Entry.Source = row.Id;
			Entry.Field = FString(StripRowFieldHead(edge->FieldPath, true, row.Name));
		}
		const auto wanted = edge->TargetPath.SplitFirst('#');
		reference.Missing = edge->bGuidTarget ? edge->TargetId : SAssetId {};
		reference.Text = edge->bGuidTarget ? FString() : FString(edge->TargetPath);
		reference.Label = FString(wanted.Right);
		ReadField(Entry, *edge);
		if (code == kRef001)
		{
			FindCandidates(Entry, *edge);
			return;
		}
		if (code == Ref006)
		{
			if (SAssetData meant; !edge->bGuidTarget && !edge->bNameTarget && View.GetRecord(edge->To, meant))
			{
				reference.Candidates = { { meant.Id, meant.MountPath, ReferenceCandidateReason_E::AtPath } };
				reference.Label = FindPartName(*edge);
			}
			return;
		}
		SAssetData file;
		const std::optional<SRecordId> target =
			edge->To.IsValid() ? std::optional(View.GetOwner(edge->To)) : View.FindPrimaryText(wanted.Left);
		if (target.has_value() && View.GetRecord(*target, file))
		{
			reference.File = file.MountPath;
		}
		if (edge->bGuidTarget)
		{
			ReadLabel(Entry);
		}
		if (code == kRef005 && edge->To.IsSubEntry())
		{
			reference.bFileGone = true;
			FindCandidates(Entry, *edge);
		}
	}

private:
	void Read (const SProblemEntry& Entry)
	{
		if (Entry.Id == Asset)
		{
			return;
		}
		Asset = Entry.Id;
		Edges.clear();
		Document.reset();
		if (const std::optional<SRecordId> record = View.Find(Asset); record.has_value())
		{
			View.ForEachDependency(
				*record, EDepFlags {}, EDepFlags {},
				[&] (const SDependencyView& Edge) { Edges.emplace(FString(Edge.FieldPath), Edge); });
		}
	}

	// bOutSeveral: two rows have such a reference under the same path (FindSource), and nothing says which one is meant.
	[[nodiscard]] const SDependencyView* FindEdge (uint32 Code, const FString& FieldPath, bool& bOutSeveral) const
	{
		const SDependencyView* found = nullptr;
		const auto [begin, end] = Edges.equal_range(FieldPath);
		for (auto named = begin; named != end; ++named)
		{
			const SDependencyView& edge = named->second;
			const bool bBroken = Code == kRef001 ? HasAnyFlags(edge.Flags, EDepFlags::Unresolved)
				: Code == Ref006 ? edge.To.IsValid()
				: Code == kRef005 ? edge.To.IsValid() && edge.TargetSub != 0u
				: !edge.To.IsSubEntry() && (edge.TargetSub != 0u || edge.bNameTarget);
			if (bBroken && found != nullptr && !(found->From == edge.From))
			{
				bOutSeveral = true;
				return nullptr;
			}
			found = bBroken && found == nullptr ? &edge : found;
		}
		return found;
	}

	// The label that Edge's path names a part of its file by; empty: it names the file, whose own name may have a '#' as well. (No
	// path names a row.)
	[[nodiscard]] static FString FindPartName (const SDependencyView& Edge)
	{
		const FStringView path = Edge.TargetPath;
		for (uint32 i = path.Find('#'); Edge.TargetSub != 0u && i < path.Len(); ++i)
		{
			if (path[i] == '#' && MakeLabelSubId(path.RightChop(i + 1u)) == Edge.TargetSub)
			{
				return FString(path.RightChop(i + 1u));
			}
		}
		return {};
	}

	// What the field of the code says of the reference.
	void ReadField (SProblemEntry& Entry, const SDependencyView& Edge)
	{
		Allowed.clear();
		SAssetData source;
		if (!View.GetRecord(Edge.From, source))
		{
			return;
		}
		const reflect::TypeId rowType = View.GetRowType(View.GetOwner(Edge.From));
		const bool bRow = rowType != reflect::InvalidTypeId;
		const reflect::STypeInfo* const type = reflect::CTypeRegistry::Get().Get(bRow ? rowType : source.Type);
		const reflect::SReferenceInfo* const field = type != nullptr
			? FindReferenceField(*type, bRow ? StripRowFieldHead(Edge.FieldPath, true, source.Name) : Edge.FieldPath)
			: nullptr;
		if (field != nullptr)
		{
			Entry.Reference.bRequired =
				Entry.Source.IsValid() && HasAnyFlags(field->Flags, reflect::EFieldFlags::Required);
			Allowed = FindAllowedTypes(*type, *field);
		}
	}

	void FindCandidates (SProblemEntry& Entry, const SDependencyView& Edge)
	{
		if (Edge.bNameTarget)
		{
			return;
		}
		SArchiveRef reference;
		reference.Id = Edge.bGuidTarget ? Edge.TargetId : SAssetId {};
		reference.Path = FString(Edge.TargetPath);
		Entry.Reference.Candidates = Candidates.Find(reference, Edge.ExpectedType);
		std::erase_if(Entry.Reference.Candidates, [&] (const ReferenceCandidate_D& Candidate)
		{
			const std::optional<SRecordId> record = View.Find(Candidate.Asset);
			const auto isOf = [&] (reflect::TypeId Type) { return View.IsOfType(*record, GetTypeName(Type)); };
			// Not the asset that refers: it may well have the file name of what it derives from.
			return !record.has_value() || Candidate.Asset.Guid == Entry.Id.Guid
				|| (Entry.Problem.Code == kRef005 && Candidate.Reason != ReferenceCandidateReason_E::OwnFile)
				|| (!Allowed.empty() && std::none_of(Allowed.begin(), Allowed.end(), isOf));
		});
	}

	// The label or the key that the document has beside the id: the registry keeps the id alone.
	void ReadLabel (SProblemEntry& Entry)
	{
		if (!Document.has_value())
		{
			Document.emplace();
			const bool bInMeta = !IsDocumentPath(Entry.Asset);
			const std::optional<std::filesystem::path> path = Mounts != nullptr
				? Mounts->FromMountPath(bInMeta ? GetMetaPath(Entry.Asset) : Entry.Asset)
				: std::nullopt;
			const std::optional<FString> text = path.has_value() ? platform::ReadFileText(*path) : std::nullopt;
			if (!text.has_value() || !reflect::ParseYaml(*text, *Document))
			{
				Document.emplace();
			}
		}
		SArchiveRef reference;
		if (const reflect::HDataNode node = Document->GetRoot().Find(Entry.Problem.FieldPath);
			node.IsValid() && reflect::ReadAssetRefNode(node, reference))
		{
			const FString& label = reference.IsRow() ? reference.Row : reference.Sub;
			Entry.Reference.Label = label.IsEmpty() ? std::move(Entry.Reference.Label) : label;
		}
	}

	const CRegistryView& View;
	const CMountTable* Mounts;
	ReferenceCandidateLists_T Lists;
	ReferenceCandidateFinder_T Candidates;
	std::vector<reflect::TypeId> Allowed;   // the types that the field takes; empty: all of the reference's own
	SAssetId Asset;                         // what Edges and Document are of
	std::multimap<FString, SDependencyView> Edges;
	std::optional<reflect::CDataTree> Document;
};
#endif


// ---------------- Fix-its ----------------


// The fix-its of one entry while they are made.
class FixItBuilder_T
{
public:
	FixItBuilder_T (const SProblemEntry& InEntry, const SProblemFixContext& InContext)
		: Entry(InEntry)
		, Problem(InEntry.Problem)
		, Context(InContext)
		, Mounts(*InContext.Mounts)
		, Mount(FindMountOf(*InContext.Mounts, InEntry.Problem.Subject))
	{}

	[[nodiscard]] std::vector<SProblemFixIt> Finish ()
	{
		if (Entry.Origin == ProblemOrigin_E::Validation)
		{
			AddRepairs();
			AddVersionControl();
		}
#if FRT_WITH_DEV_TOOLS
		if (Context.Repairs != nullptr)
		{
			AddCommands();
		}
		if (Entry.Origin == ProblemOrigin_E::Build && Entry.Id.IsValid())
		{
			// The very part of a model that failed, where it is there still.
			AssetCommandItem_D item { Entry.Id };
			const std::optional<SRecordId> record =
				Context.View != nullptr ? Context.View->FindByPath(Problem.Subject) : std::nullopt;
			if (SAssetData data; record.has_value() && Context.View->GetRecord(*record, data))
			{
				item.Asset = data.Id;
			}
			// It writes nothing of the project's, so it runs in a read-only editor too.
			Add(EProblemFixKind::Apply, "Retry build", "builds it again, also where the build ended the process before",
				MakeCommand(AssetCommandKind_E::RetryBuild, std::move(item)));
		}
#endif
		if (!Entry.Tool.IsEmpty())
		{
			SProblemFixIt& fix = FixIts.emplace_back();
			fix.Kind = EProblemFixKind::Locate;
			fix.Label = FString::Format("Set {} location...", Entry.Tool);
			fix.Text = FString::Format("chooses the {} that this project's files are read with", Entry.Tool);
			fix.Tool = Entry.Tool;
		}
		AddNotes();
		return std::move(FixIts);
	}

private:
	// The lifecycle's own actions, each disabled where this process writes nothing.
	void AddRepairs ()
	{
		if (Context.Repairs == nullptr)
		{
			return;
		}
		for (SLifecycleAction& action : Context.Repairs->GetFixIts(Problem))
		{
			SProblemFixIt& fix = FixIts.emplace_back();
			fix.Kind = EProblemFixKind::Apply;
			DescribeAction(action, Problem, Context.View, fix);
			fix.Disabled = ExplainNotWritten(Context, FindMountOf(Mounts, action.Path));
			fix.Command.Kind = AssetCommandKind_E::Repair;
			fix.Command.Repairs.push_back(std::move(action));
		}
	}

	void AddCopy (FString Label, FString Command)
	{
		if (!Command.IsEmpty())
		{
			SProblemFixIt& fix = FixIts.emplace_back();
			fix.Kind = EProblemFixKind::Copy;
			fix.Label = std::move(Label);
			fix.Text = std::move(Command);
		}
	}

	void AddNote (FStringView Label, FStringView Text)
	{
		SProblemFixIt& fix = FixIts.emplace_back();
		fix.Kind = EProblemFixKind::Note;
		fix.Label = FString(Label);
		fix.Text = FString(Text);
	}

	// What a person runs elsewhere, and the half of a pair that a VCS takes from here.
	void AddVersionControl ()
	{
		IVcsProvider* const provider =
			Context.Repairs != nullptr && Mount != nullptr ? Context.Repairs->GetProvider(Mount->Id) : nullptr;
		if (Problem.Code == Meta001 && Mount != nullptr && Mount->Kind == EMountKind::Engine
			&& (Context.Repairs == nullptr || Context.Repairs->GetWriterOf(Mount->Id) == nullptr))
		{
			AddCopy("Fix it from the engine", MakeEngineFixCommand(*Mount));
		}
		else if (Problem.Code == Meta008 && provider != nullptr && IsLostMeta(FixIts, Context.View))
		{
			if (const std::optional<std::filesystem::path> meta =
				Mounts.FromMountPath(GetMetaPath(GetProblemAsset(Problem.Subject)));
				meta.has_value())
			{
				std::filesystem::path file = *meta;
				AddCopy(
					FString::Format("Restore from {}", provider->GetName()),
					provider->GetRestoreCommand(FString::FromPath(file.make_preferred())));
			}
		}
		else if (Problem.Code == Vcs003 && provider != nullptr && Mount != nullptr && !Problem.File.IsEmpty())
		{
			// File names the half the VCS does not track (Validation.h).
			std::filesystem::path file = (Mount->OwnerRoot / Problem.File.ToPath()).lexically_normal();
			FString command = provider->GetAddCommand(FString::FromPath(file.make_preferred()));
#if FRT_WITH_DEV_TOOLS
			if (Entry.Id.IsValid())
			{
				SProblemFixIt& fix = Add(
					EProblemFixKind::Apply, "Check out", FString::Format("has {} take both files", provider->GetName()),
					MakeCommand(AssetCommandKind_E::CheckOut, { Entry.Id }));
				if (fix.Disabled.IsEmpty() && !command.IsEmpty())
				{
					fix.Disabled =
						FString::Format("nothing is staged in {} from here: run its command", provider->GetName());
				}
			}
#endif
			AddCopy(FString::Format("Add it to {}", provider->GetName()), std::move(command));
		}
	}

	void AddNotes ()
	{
		if (Problem.Code == Vcs004)
		{
			AddNote(
				"A Git LFS pointer",
				"the file is a Git LFS pointer, not its content: `git lfs pull` fetches it, and it gets its meta then");
		}
		else if (Problem.Code == Imp011)
		{
			AddNote(
				"No flattened image",
				"save the file again with \"Maximize Compatibility\", or convert it to RGB: its flattened image is what is read");
		}
		else if (Problem.Code == Imp012)
		{
			AddNote(
				"A file outside the project",
				"pack the resources in Blender (File, External Data), or move the file that it uses into the content folder");
		}
	}

#if FRT_WITH_DEV_TOOLS
	[[nodiscard]] static SAssetCommand MakeCommand (AssetCommandKind_E Kind, AssetCommandItem_D Item)
	{
		SAssetCommand command;
		command.Kind = Kind;
		command.Items.push_back(std::move(Item));
		return command;
	}

	// Disabled where the mount of Written is not written here (empty: Entry's asset); a build writes to no mount.
	SProblemFixIt& Add (
		EProblemFixKind Kind,
		FString Label,
		FString Text,
		SAssetCommand Command,
		FStringView Written = {})
	{
		SProblemFixIt& fix = FixIts.emplace_back();
		fix.Kind = Kind;
		fix.Label = std::move(Label);
		fix.Text = std::move(Text);
		if (Command.Kind != AssetCommandKind_E::RetryBuild)
		{
			fix.Disabled = ExplainNotWritten(Context, Written.IsEmpty() ? Mount : FindMountOf(Mounts, Written));
		}
		fix.Command = std::move(Command);
		return fix;
	}

	void AddCommands ()
	{
		if (Entry.Origin == ProblemOrigin_E::Operation)
		{
			AddOperation();
			return;
		}
		if (Entry.Origin != ProblemOrigin_E::Validation || Context.View == nullptr)
		{
			return;
		}
		switch (Problem.Code)
		{
			case kRef001:
				AddCandidates();
				AddClear();
				break;
			case kRef005:
				if (Entry.Reference.bFileGone)
				{
					AddCandidates();
				}
				else
				{
					AddConfirmRename();
				}
				break;
			case Ref002:
				// A row of a `.frt` table keeps its id by a pin, which the lifecycle writes where a row took the place of the lost one.
				if (!IsDocumentPath(Entry.Reference.File))
				{
					AddConfirmRename();
				}
				else if (FixIts.empty() && Entry.Reference.Missing.IsValid())
				{
					AddClear();
				}
				break;
			case Ref006:
			case kRef010:
				if (!Problem.File.IsEmpty() && Problem.Line != 0u)
				{
					AddCodePin();
				}
				else if (!Entry.Reference.Text.IsEmpty())
				{
					AddIdOfPath();   // a refresh leaves what is no reference by an id to whoever wrote it
				}
				else if (Entry.Id.IsValid() && (IsDocumentPath(Entry.Asset) || IsInMeta()))
				{
					Add(EProblemFixKind::Apply, "Refresh its references",
						FString::Format(
							"writes the references of {} anew, with the ids and the paths of today",
							DisplayLeaf(Entry.Asset)),
						MakeCommand(AssetCommandKind_E::RefreshReferences, { Entry.Id }));
				}
				break;
			case Type003: AddUnknownField(); break;
			case Name003: AddPrune(); break;
			case Meta002: AddMovedOrphan(); break;
			case Path001:
			case Path002: AddLegalName(); break;
			default: break;
		}
	}

	// The asset has this meta's Guid somewhere else: what only this one says goes there, and it is not needed any more.
	void AddMovedOrphan ()
	{
		if (!Entry.Moved.has_value() || !Entry.Moved->bSameSettings.has_value())
		{
			return;
		}
		AssetCommandItem_D item;
		item.From = Problem.Subject;
		if (*Entry.Moved->bSameSettings)
		{
			item.With = Entry.Moved->Asset;
			Add(EProblemFixKind::Apply, "Delete it", "the asset has a meta that says the same",
				MakeCommand(AssetCommandKind_E::Delete, item));
			return;
		}
		item.Asset = Entry.Moved->Asset;
		Add(EProblemFixKind::Apply, "Use its settings",
			FString::Format(
				"writes them into the meta of {}, which keeps its former paths and names, and deletes this one",
				unicode::ToDisplayText(Entry.Moved->Path)),
			MakeCommand(AssetCommandKind_E::SetMeta, item));
	}

	void AddOperation ()
	{
		for (const UnfinishedOp_D& op : Context.Repairs->GetUnfinishedOps())
		{
			if (op.Root != Entry.Asset)
			{
				continue;
			}
			AssetCommandItem_D root;
			root.From = op.Root;
			if (op.Id.IsValid())
			{
				Add(EProblemFixKind::Apply, "Retry", "runs what is left of the operation",
					MakeCommand(AssetCommandKind_E::RetryOperation, root), op.Root);
			}
			Add(EProblemFixKind::Apply, "Abandon",
				"ends the operation where it stands: files that got lost on the way are put back, and the steps that were not "
				"done are listed",
				MakeCommand(AssetCommandKind_E::AbandonOperation, root), op.Root);
		}
	}

	// The field is of the asset's meta, SubAssets.Remap: such a reference is replaced, not edited.
	[[nodiscard]] bool IsInMeta () const { return Problem.FieldPath.StartsWith("SubAssets."); }

	// Whether an edit can name the field: one of a table names a row, never its `Defaults`.
	[[nodiscard]] bool IsEditable () const
	{
		const std::optional<SRecordId> record = Context.View->Find(Entry.Source);
		return record.has_value()
			&& (record->IsSubEntry() || Context.View->GetRowType(*record) == reflect::InvalidTypeId);
	}

	// Reference: null for none.
	[[nodiscard]] std::optional<SAssetCommand> MakeFieldEdit (const SArchiveRef& Reference) const
	{
		if (!IsEditable())
		{
			return std::nullopt;
		}
		SAssetCommand command;
		command.Kind = AssetCommandKind_E::Edit;
		command.Target = Entry.Source;
		command.Edit.Op = reflect::EReflectedEditOp::Set;
		command.Edit.FieldPath = Entry.Field;
		reflect::CDataTreeBuilder builder;
		return reflect::WriteAssetRefNode(builder, Reference) && builder.Finish(command.Edit.Value)
			? std::optional(std::move(command))
			: std::nullopt;
	}

	// Fix is for the reference that the list has in the field, not for what may be there by the time it is pressed.
	void SetHeld (SProblemFixIt& Fix) const
	{
		Fix.HeldId = Entry.Reference.Missing;
		Fix.HeldText = Entry.Reference.Text;
	}

	void AddCandidates ()
	{
		constexpr size_t kMaxOffered = 3u;
		size_t offered = 0u;
		for (const ReferenceCandidate_D& candidate : Entry.Reference.Candidates)
		{
			const std::optional<SRecordId> record = Context.View->Find(candidate.Asset);
			if (!record.has_value() || offered == kMaxOffered)
			{
				continue;
			}
			const FString name = DisplayLeaf(candidate.Path);
			FString label = FString::Format("Use {}", name);
			FStringView why;
			switch (candidate.Reason)
			{
				case ReferenceCandidateReason_E::OwnFile:
					label = "Use the file";
					why = "the file that the model's entry stands for";
					break;
				case ReferenceCandidateReason_E::AtPath:
					label = "Use the asset at that path";
					why = "it is where the reference says, with another id";
					break;
				case ReferenceCandidateReason_E::FormerPath: why = "it was at that path once"; break;
				case ReferenceCandidateReason_E::Content: why = "it has the bytes of the file that is gone"; break;
				case ReferenceCandidateReason_E::FileName: why = "it has that name in another folder"; break;
			}
			const FString text = FString::Format(
				"{} becomes {} ({})", unicode::ToDisplayText(Problem.FieldPath), unicode::ToDisplayText(candidate.Path),
				why);
			if (Entry.Source.IsValid())
			{
				if (std::optional<SAssetCommand> edit = MakeFieldEdit(MakeReference(*Context.View, *record));
					edit.has_value())
				{
					SetHeld(Add(EProblemFixKind::Apply, std::move(label), text, std::move(*edit)));
					++offered;
				}
			}
			else if (IsInMeta() && Entry.Reference.Missing.IsValid())
			{
				AssetCommandItem_D item;
				item.Asset = Entry.Reference.Missing;
				item.With = candidate.Asset;
				item.From = Entry.Asset;
				Add(EProblemFixKind::Ask, std::move(label), text,
					MakeCommand(AssetCommandKind_E::ReplaceReferences, std::move(item)));
				++offered;
			}
		}
	}

	void AddIdOfPath ()
	{
		for (const ReferenceCandidate_D& target : Entry.Reference.Candidates)
		{
			const std::optional<SRecordId> record = Context.View->Find(target.Asset);
			if (!record.has_value())
			{
				continue;
			}
			SArchiveRef reference = MakeReference(*Context.View, *record);
			if (const FString& part = Entry.Reference.Label; !part.IsEmpty() && !record->IsSubEntry())
			{
				// The file has no such part, or its parts are not known yet. Its name stays, and is a problem of its own then, in which
				// somebody can say what the part is called now.
				reference = SArchiveRef::MakeSub(target.Asset.Guid, part, target.Path);
			}
			if (std::optional<SAssetCommand> edit = MakeFieldEdit(reference); edit.has_value())
			{
				SetHeld(
					Add(EProblemFixKind::Apply, "Write its id and path",
						FString::Format(
							"{} names {} by its id then, which outlives a move",
							unicode::ToDisplayText(Problem.FieldPath), unicode::ToDisplayText(target.Path)),
						std::move(*edit)));
			}
		}
	}

	void AddClear ()
	{
		std::optional<SAssetCommand> edit = MakeFieldEdit({});
		if (!edit.has_value())
		{
			return;
		}
		SProblemFixIt& fix = Add(EProblemFixKind::Apply, "Clear",
			FString::Format("{} names nothing then", unicode::ToDisplayText(Problem.FieldPath)), std::move(*edit));
		SetHeld(fix);
		if (fix.Disabled.IsEmpty() && Entry.Reference.bRequired)
		{
			fix.Disabled = "the field has to name something";
		}
	}

	void AddConfirmRename ()
	{
		const std::optional<SRecordId> record = Context.View->FindByPath(Entry.Reference.File);
		SAssetData file;
		if (!Entry.Reference.File.IsEmpty() && record.has_value() && Context.View->GetRecord(*record, file))
		{
			SProblemFixIt& fix = Add(EProblemFixKind::Ask, "Confirm rename...",
				FString::Format("says which name of {} the one that is gone has now", DisplayLeaf(file.MountPath)),
				MakeCommand(AssetCommandKind_E::ConfirmRename, { file.Id }), file.MountPath);
			if (fix.Disabled.IsEmpty() && Entry.Reference.Label.StartsWith("variant:"))
			{
				fix.Disabled = "the file's settings make it, not its source";
			}
		}
	}

	void AddCodePin ()
	{
		const std::optional<std::filesystem::path> file = GetProblemFilePath(Problem, Mounts);
		const std::shared_ptr<const std::vector<CodeUse_D>> uses =
			Context.CodeUses != nullptr ? Context.CodeUses->GetSnapshot() : nullptr;
		if (!file.has_value() || uses == nullptr)
		{
			return;
		}
		const auto use = std::find_if(uses->begin(), uses->end(), [&] (const CodeUse_D& Use)
		{
			return Use.Line == Problem.Line && Use.Column == Problem.Column && Use.File.ToPath() == *file;
		});
		if (use == uses->end() || !use->Resolved.IsValid())
		{
			return;
		}
		AssetCommandItem_D item;
		item.Asset = use->Resolved;
		item.From = FString::Format("{}:{}:{}", use->File, use->Line, use->Column);
		item.To = use->Path;
		const bool bPathOnly = use->Guid.IsValid() && use->Guid == use->Resolved.Guid;
		SProblemFixIt& fix = Add(EProblemFixKind::Apply, bPathOnly ? "Write its path" : "Write its GUID",
			FString::Format(
				"writes the asset's {} into {}: undo it in your code editor",
				bPathOnly ? "path of today" : "GUID and path", Problem.File),
			MakeCommand(AssetCommandKind_E::PinCodeUse, std::move(item)));
		if (const FString refusal = ExplainNoPin(*Context.View, use->Resolved);
			fix.Disabled.IsEmpty() && !refusal.IsEmpty())
		{
			fix.Disabled = refusal;
		}
	}

	void AddUnknownField ()
	{
		const uint32 dot = Entry.Field.View().FindLast('.');
		const FStringView key =
			dot != FStringView::NotFound ? Entry.Field.View().RightChop(dot + 1u) : Entry.Field.View();
		const bool bFormer = Problem.Message.StartsWith(FString::Format("'{}' is a former name of ", key));
		// An edit would drop another field's value for a key with a dot in it, whose path is that other field's.
		if (!IsEditable() || key.IsEmpty()
			|| (!bFormer && !Problem.Message.StartsWith(FString::Format("'{}' is no ", key))))
		{
			return;
		}
		SAssetCommand command;
		command.Kind = AssetCommandKind_E::Edit;
		command.Target = Entry.Source;
		command.Edit.Op = reflect::EReflectedEditOp::Reset;
		command.Edit.FieldPath = Entry.Field;
		Add(EProblemFixKind::Apply, "Drop the field",
			FString::Format("takes {} and its value out of the file", unicode::ToDisplayText(Problem.FieldPath)),
			std::move(command));
		// The field that has the new name in code reads the old one with this among its attributes. One that stands beside its new
		// name has that already.
		if (bFormer)
		{
			return;
		}
		AddCopy("Copy the line for the code", FString::Format("meta::FormerNames(\"{}\")", key));
	}

	void AddPrune ()
	{
		// NAME003 of the data: `FormerNames[<name>]`.
		constexpr FStringView kHead = "FormerNames[";
		const FStringView field = Problem.FieldPath;
		if (Entry.Id.IsValid() && field.StartsWith(kHead) && field.EndsWith(']'))
		{
			AssetCommandItem_D item;
			item.Asset = Entry.Id;
			item.From = FString(field.RightChop(kHead.Len()).LeftChop(1u));
			Add(EProblemFixKind::Apply, FString::Format("Drop {}", unicode::ToDisplayText(item.From)),
				"takes the former name out of the asset's meta", MakeCommand(AssetCommandKind_E::PruneAliases, item));
		}
	}

	// The name of the file or the folder that Entry is about, as every platform takes it, and that nothing beside it has.
	[[nodiscard]] FString MakeLegalName (FStringView Folder, FStringView Name) const
	{
		FString legal;
		uint32 start = 0u;
		for (uint32 i = 0u; i < Name.Len(); ++i)
		{
			const unsigned char ch = static_cast<unsigned char>(Name[i]);
			if (ch < 0x20u || (ch < 0x80u && FStringView("<>:\"/\\|?*").Contains(Name[i])))
			{
				legal += Name.Mid(start, i - start);
				legal += '_';
				start = i + 1u;
			}
		}
		legal += Name.RightChop(start);
		while (legal.EndsWith('.') || legal.EndsWith(' '))
		{
			legal = FString(legal.View().LeftChop(1u));
		}
		const uint32 dot = Entry.bFolder ? FStringView::NotFound : legal.View().FindLast('.');
		FString stem(dot != FStringView::NotFound ? legal.View().Left(dot) : legal.View());
		const FString extension(dot != FStringView::NotFound ? legal.View().RightChop(dot) : FStringView());
		if (stem.IsEmpty() || !GetNonPortableNameReason(stem + extension).IsEmpty())
		{
			// Nothing is left, or it is a device's name: that ends at the first dot, whatever comes behind it.
			const uint32 first = stem.View().Find('.');
			const FStringView device = first != FStringView::NotFound ? stem.View().Left(first) : stem.View();
			stem = FString::Format("{}_{}", device, stem.View().RightChop(device.Len()));
		}
		const auto isTaken = [&] (const FString& Path)
		{
			return Context.View->FindFile(Path).has_value() || Context.View->FindFolder(Path).has_value();
		};
		FString path = MakeChildMountPath(Folder, stem + extension);
		for (uint32 number = 2u; isTaken(path); ++number)
		{
			path = MakeChildMountPath(Folder, FString::Format("{}_{}{}", stem, number, extension));
		}
		return path;
	}

	void AddLegalName ()
	{
		const FStringView folder = GetMountPathParent(Entry.Asset);
		// A reference that several files answer to names one in its field; the mount root of a plugin has no folder; and what has no
		// valid text for a name is not found by it.
		if (!Problem.FieldPath.IsEmpty() || folder.IsEmpty() || GetMetaSource(Problem.Subject).has_value()
			|| (!Entry.bFolder && !Context.View->FindFile(Entry.Asset).has_value()))
		{
			return;
		}
		AssetCommandItem_D item;
		item.Asset = Entry.Id;
		item.From = Entry.Id.IsValid() ? FString() : Entry.Asset;
		item.To = MakeLegalName(folder, GetMountPathLeaf(Entry.Asset));
		const FString name = DisplayLeaf(item.To);
		Add(EProblemFixKind::Ask, FString::Format("Rename to {}", name),
			FString::Format("renames {}, and its meta with it", unicode::ToDisplayText(Entry.Asset)),
			MakeCommand(AssetCommandKind_E::Move, std::move(item)));
	}
#endif

	const SProblemEntry& Entry;
	const SDiagnostic& Problem;
	const SProblemFixContext& Context;
	const CMountTable& Mounts;
	const SMount* Mount;
	std::vector<SProblemFixIt> FixIts;
};


// Whether `validate --fix` applies Action for Problem (Validation.h, SafeFixKinds, and the pins of rows).
[[nodiscard]] bool IsSafeFix (const SLifecycleAction& Action, const SProblemFixContext& Context)
{
	if (Action.Kind == ELifecycleAction::PinRow)
	{
		return true;
	}
	if (std::find(std::begin(SafeFixKinds), std::end(SafeFixKinds), Action.Kind) == std::end(SafeFixKinds))
	{
		return false;
	}
	switch (Action.Kind)
	{
		// The identity of a lost meta is a person's to give up.
		case ELifecycleAction::CreateMeta: return ClassifyCreate(Action, Context.View) == ECreateKind::First;
		case ELifecycleAction::ReGuid:
		{
			const SMount* const mount = FindMountOf(*Context.Mounts, Action.Path);
			return mount != nullptr && Context.Rules != nullptr
				&& Context.Rules->GetSafety(mount->Name).bAutoResolveDuplicates;
		}
		default: return true;
	}
}

#if FRT_WITH_DEV_TOOLS
// What tells one problem from another, from one list to the next.
using ProblemKey_T = std::tuple<uint32, FStringView, FStringView, FStringView>;

template <typename TProblem>   // SDiagnostic, ProblemFix_D
[[nodiscard]] ProblemKey_T MakeProblemKey (const TProblem& Problem) noexcept
{
	return { Problem.Code, Problem.Subject, Problem.FieldPath, Problem.Message };
}

// Whether the field that Fix edits still holds what the list had there.
[[nodiscard]] bool HoldsStill (const CDataDocument& Document, const SProblemFixIt& Fix)
{
	const reflect::HDataNode own = Document.GetOwnNode(Fix.Command.Target);
	reflect::HDataNode value = own.IsValid() ? own.Find(Fix.Command.Edit.FieldPath) : reflect::HDataNode();
	if (own.IsValid() && !value.IsValid() && Fix.Command.Target.SubId != 0u)
	{
		// What a row does not say itself it has from its table.
		const reflect::HDataNode defaults = Document.GetTree().GetRoot().FindChild("Defaults");
		value = defaults.IsValid() ? defaults.Find(Fix.Command.Edit.FieldPath) : defaults;
	}
	if (!value.IsValid())
	{
		return false;
	}
	if (SArchiveRef reference; Fix.HeldId.IsValid())
	{
		return reflect::ReadAssetRefNode(value, reference) && reference.Id == Fix.HeldId;
	}
	return Fix.HeldText.IsEmpty() || (value.IsScalar() && value.GetText() == Fix.HeldText);
}

[[nodiscard]] FStringView GetLastKey (FStringView FieldPath) noexcept
{
	const uint32 dot = FieldPath.FindLast('.');
	return dot != FStringView::NotFound ? FieldPath.RightChop(dot + 1u) : FieldPath;
}

// Why the edit of FixIt is not to be made any more, in the project as View has it now; empty: nothing speaks against it.
[[nodiscard]] FString ExplainOutdated (const CRegistryView& View, const ProblemFix_D& Fix, const SProblemFixIt& FixIt)
{
	bool bThere = false;
	View.ForEachDiagnosticAt(Fix.Subject, [&] (EProblemSource, const SDiagnostic& Problem)
	{
		bThere = bThere || (Problem.Code == Fix.Code && Problem.FieldPath == Fix.FieldPath);
	});
	if (!bThere)
	{
		return "nothing was changed: the project no longer has this problem";
	}
	SArchiveRef reference;
	if (FixIt.Command.Edit.Op == reflect::EReflectedEditOp::Set
		&& reflect::ReadAssetRefNode(FixIt.Command.Edit.Value.GetRoot(), reference) && !reference.IsNull()
		&& !View.Find(SAssetId { reference.Id.Guid, 0u }).has_value())
	{
		return FString::Format("nothing was changed: {} is gone", unicode::ToDisplayText(reference.Path));
	}
	// Another build of the game may be loaded since, whose types have the field.
	const std::optional<SRecordId> target = View.Find(FixIt.Command.Target);
	SAssetData object;
	FString path;
	if (FixIt.Command.Edit.Op == reflect::EReflectedEditOp::Reset && target.has_value()
		&& View.GetRecord(*target, object)
		&& reflect::CanonicalReflectedPath(
			reflect::CTypeRegistry::Get(), object.Type, FixIt.Command.Edit.FieldPath, path)
		&& GetLastKey(path) == GetLastKey(FixIt.Command.Edit.FieldPath))
	{
		return FString::Format("nothing was changed: the code has a field '{}' by now", GetLastKey(path));
	}
	return {};
}

// Whether the document says already what Fix wants it to: a save of it may have been refused before.
[[nodiscard]] bool HasAlready (const CDataDocument& Document, const SProblemFixIt& Fix)
{
	const reflect::SReflectedEdit& edit = Fix.Command.Edit;
	const reflect::HDataNode own = Document.GetOwnNode(Fix.Command.Target);
	const reflect::HDataNode value = own.IsValid() ? own.Find(edit.FieldPath) : reflect::HDataNode();
	if (!own.IsValid() || edit.Op == reflect::EReflectedEditOp::Reset)
	{
		return own.IsValid() && !value.IsValid();
	}
	SArchiveRef wanted;
	SArchiveRef there;
	return value.IsValid() && reflect::ReadAssetRefNode(edit.Value.GetRoot(), wanted)
		&& reflect::ReadAssetRefNode(value, there) && there.Id == wanted.Id;
}

// Why the command did not do what Fix asked for: what it says of that very file, else the first thing that went wrong.
[[nodiscard]] FString FindFixRefusal (const AssetCommandOutcome_D& Outcome, const ProblemFix_D& Fix)
{
	const SDiagnostic* first = nullptr;
	for (const SDiagnostic& problem : Outcome.Problems)
	{
		if (problem.Severity != ESeverity::Error)
		{
			continue;
		}
		if (problem.Subject == Fix.Subject || GetMetaSource(problem.Subject) == Fix.Subject)
		{
			return problem.Message;
		}
		first = first != nullptr ? first : &problem;
	}
	return first != nullptr ? first->Message : Outcome.Text;
}
#endif
}


FStringView GetProblemAsset (FStringView Subject) noexcept
{
	return GetMetaSource(Subject).value_or(Subject);
}

SValidateOptions MakeProblemListOptions (
	CAssetRegistry& Registry,
	const CodeUses_T* CodeUses,
	const VcsStatusTable_T* StatusTable)
{
	SValidateOptions options;
	options.Mounts = &Registry.GetMounts();
	options.Rules = &Registry.GetRules();
	options.bScanComplete = Registry.IsInitialScanComplete();
	if (const CAssetRepairs* repairs = Registry.GetRepairs(); repairs != nullptr)
	{
		for (const SMount& mount : options.Mounts->GetMounts())
		{
			if (IVcsProvider* provider = repairs->GetProvider(mount.Id); provider != nullptr)
			{
				options.Providers.emplace_back(mount.Id, provider);
			}
		}
		for (const UnfinishedOp_D& op : repairs->GetUnfinishedOps())
		{
			if (const SMount* const mount = options.Mounts->Find(op.Mount); mount != nullptr)
			{
				options.WaitingRoots.push_back(mount->OwnerRoot);
			}
		}
	}
#if FRT_WITH_DEV_TOOLS
	if (CodeUses != nullptr)
	{
		options.CodeUses = CodeUses->GetSnapshot();
		const std::span<const FString> unread = CodeUses->GetStillUnread();
		options.UnreadCode.assign(unread.begin(), unread.end());
	}
	if (StatusTable != nullptr)
	{
		options.PairProblems = StatusTable->GetPairProblems();
	}
#else
	(void)CodeUses;
	(void)StatusTable;
#endif
	return options;
}

ProblemListInputs_D GetProblemListInputs (
	CAssetRegistry& Registry,
	const CodeUses_T* CodeUses,
	const VcsStatusTable_T* StatusTable)
{
	const CAssetRepairs* const repairs = Registry.GetRepairs();
	ProblemListInputs_D inputs;
	inputs.Registry = Registry.GetRevision();
	inputs.Repairs = repairs != nullptr ? repairs->GetStats().Changes : 0u;
	inputs.Tools = CExternalTools::Get().GetGeneration();
#if FRT_WITH_DEV_TOOLS
	inputs.Code = CodeUses != nullptr ? CodeUses->GetRevision() : 0u;
	inputs.VersionControl = StatusTable != nullptr ? StatusTable->GetRevision() : 0u;
#else
	(void)CodeUses;
	(void)StatusTable;
#endif
	return inputs;
}

uint64 FindMigrationsState (const CMountTable& Mounts)
{
	std::set<std::filesystem::path> roots;
	for (const SMount& mount : Mounts.GetMounts())
	{
		roots.insert(mount.OwnerRoot);
	}
	FString text;
	for (const std::filesystem::path& root : roots)
	{
		if (const std::optional<platform::SFileStat> stat = platform::Stat(GetMigrationsPath(root)); stat.has_value())
		{
			text.AppendFormat(
				"{}|{}|{}|{}\n", FString::FromPath(root), stat->Size, stat->LastWriteTime,
				hash::Xxh3_64(std::span<const uint8>(stat->Identity.Bytes)));
		}
	}
	return hash::Xxh3_64(text);
}

#if FRT_WITH_DEV_TOOLS
namespace
{
// Both ends of what the operations that wait in the journals of Roots move, and the paths of what else they do.
[[nodiscard]] std::set<FString> FindPathsOfWaiting (std::span<const std::filesystem::path> Roots)
{
	std::set<FString> paths;
	for (const std::filesystem::path& root : Roots)
	{
		SOpJournalContents journal;
		if (!ReadOpJournal(GetOpJournalPath(root), journal) || !journal.Unfinished.has_value())
		{
			continue;   // its own line says why it cannot be read, or it is over by now
		}
		for (const SAssetOpStep& step : journal.Unfinished->Op.Steps)
		{
			paths.insert(step.Path);
			paths.insert(step.ToPath);
		}
	}
	return paths;
}
}
#endif

std::vector<SProblemEntry> ListAssetProblems (const CRegistryView& View, const SValidateOptions& Options)
{
	std::vector<SDiagnostic> problems;
	RunValidation(View, Options, problems);
	std::erase_if(problems, HasToWaitForOperation);
	std::vector<SProblemEntry> entries;
	entries.reserve(problems.size());
#if FRT_WITH_DEV_TOOLS
	BrokenReferences_T references(View, Options.Mounts);
	const std::set<FString> waiting = FindPathsOfWaiting(Options.WaitingRoots);
#endif
	for (SDiagnostic& problem : problems)
	{
		SProblemEntry& entry = entries.emplace_back(MakeEntry(View, std::move(problem)));
		FindSource(View, entry);
#if FRT_WITH_DEV_TOOLS
		references.Describe(entry);
		if (entry.Problem.Code == Meta002 && Options.Mounts != nullptr)
		{
			entry.Moved = FindMovedOrphan(View, *Options.Mounts, entry.Problem.Subject);
		}
		if (entry.Problem.Code == Meta002 && waiting.contains(entry.Problem.Subject))
		{
			entry.Cause = "Metas of the unfinished operation: Retry clears them";
		}
#endif
	}
	return entries;
}

FString GetProblemText (const SProblemEntry& Entry)
{
#if FRT_WITH_DEV_TOOLS
	const BrokenReference_D& reference = Entry.Reference;
	if (Entry.Problem.Code == kRef005 && !reference.Label.IsEmpty()
		&& !Entry.Problem.Message.View().Contains(reference.Label))
	{
		return FString::Format("{} (`sub: {}`)", Entry.Problem.Message, reference.Label);
	}
#endif
	return Entry.Problem.Message;
}

bool SProblemFilter::Matches (const SProblemEntry& Entry) const
{
	const ESeverity severity = Entry.Problem.Severity;
	if ((severity == ESeverity::Error && !bErrors) || (severity == ESeverity::Warning && !bWarnings)
		|| (severity == ESeverity::Info && !bInfos))
	{
		return false;
	}
	if (!Code.IsEmpty()
		&& !FormatDiagnosticCode(Entry.Problem.Code)
			.View()
			.StartsWith<ESearchCase::IgnoreCase>(Code.View().TrimStartAndEnd()))
	{
		return false;
	}
	if (!Type.IsEmpty() && !FoldEqual(Entry.Type, Type))
	{
		return false;
	}
	const FStringView text = Text.View().TrimStartAndEnd();
	const auto has = [text] (FStringView Said) { return Said.Contains<ESearchCase::IgnoreCase>(text); };
	if (!text.IsEmpty() && !has(Entry.Asset) && !has(FormatDiagnosticCode(Entry.Problem.Code))
		&& !has(GetProblemText(Entry)) && !has(Entry.Problem.FieldPath) && !has(Entry.Problem.File))
	{
		return false;
	}
	if (!Folder.IsEmpty())
	{
		FStringView folder = Folder.View().TrimStartAndEnd();
		while (folder.Len() > 1u && folder.EndsWith('/'))
		{
			folder = folder.LeftChop(1u);
		}
		if (!IsMountPathAtOrBelow(Entry.Asset.FoldCase(), FString(folder).FoldCase()))
		{
			return false;
		}
	}
	return true;
}

std::vector<SProblemGroup> GroupProblems (
	std::span<const SProblemEntry> Entries,
	const SProblemFilter& Filter,
	std::span<const SProblemEntry> More)
{
	// Keyed by the asset as spelled: two spellings of one path under the fold are two files on a case-sensitive mount.
	std::map<FString, SProblemGroup, SPortableThenBytes> byAsset;
	std::map<FString, SProblemGroup, SPortableThenBytes> byCause;
	for (uint32 i = 0u; i < Entries.size() + More.size(); ++i)
	{
		const SProblemEntry& entry = i < Entries.size() ? Entries[i] : More[i - Entries.size()];
		if (!Filter.Matches(entry))
		{
			continue;
		}
		SProblemGroup& group = entry.Cause.IsEmpty() ? byAsset[entry.Asset] : byCause[entry.Cause];
		if (group.Entries.empty())
		{
			group.Asset = entry.Cause.IsEmpty() ? entry.Asset : FString();
			group.Type = entry.Cause.IsEmpty() ? entry.Type : FString();
			group.Cause = entry.Cause;
			group.Worst = entry.Problem.Severity;
		}
		group.Worst = std::max(group.Worst, entry.Problem.Severity);
		group.bOperation = group.bOperation || entry.Origin == ProblemOrigin_E::Operation;
		group.Entries.push_back(i);
	}
	std::vector<SProblemGroup> out;
	out.reserve(byAsset.size() + byCause.size());
	std::set<FStringView> files;
	for (auto* const groups : { &byAsset, &byCause })
	{
		for (auto& [key, group] : *groups)
		{
			// The check of the files and the build of one may both say that its tool is missing.
			files.clear();
			for (const uint32 i : group.Entries)
			{
				files.insert(i < Entries.size() ? Entries[i].Asset : More[i - Entries.size()].Asset);
			}
			group.Files = static_cast<uint32>(files.size());
			out.push_back(std::move(group));
		}
	}
	std::stable_sort(out.begin(), out.end(), [] (const SProblemGroup& A, const SProblemGroup& B)
	{
		return A.bOperation != B.bOperation ? A.bOperation : A.Worst > B.Worst;
	});
	return out;
}

SValidationCounts CountProblems (
	std::span<const SProblemEntry> Entries,
	const SProblemFilter& Filter,
	std::span<const SProblemEntry> More)
{
	SProblemFilter filter = Filter;
	filter.bErrors = true;
	filter.bWarnings = true;
	filter.bInfos = true;
	SValidationCounts counts;
	for (const std::span<const SProblemEntry> lines : { Entries, More })
	{
		for (const SProblemEntry& entry : lines)
		{
			if (filter.Matches(entry))
			{
				const ESeverity severity = entry.Problem.Severity;
				++(severity == ESeverity::Error ? counts.Errors
					: severity == ESeverity::Warning ? counts.Warnings
					: counts.Infos);
			}
		}
	}
	return counts;
}

std::vector<FString> GetProblemTypes (std::span<const SProblemEntry> Entries, std::span<const SProblemEntry> More)
{
	std::vector<FString> types;
	for (const std::span<const SProblemEntry> lines : { Entries, More })
	{
		for (const SProblemEntry& entry : lines)
		{
			if (!entry.Type.IsEmpty()
				&& std::none_of(
					types.begin(), types.end(), [&] (const FString& Type) { return FoldEqual(Type, entry.Type); }))
			{
				types.push_back(entry.Type);
			}
		}
	}
	std::sort(
		types.begin(), types.end(), [] (const FString& A, const FString& B) { return LessPortableThenBytes(A, B); });
	return types;
}

std::optional<std::filesystem::path> GetProblemFilePath (const SDiagnostic& Problem, const CMountTable& Mounts)
{
	const SMount* mount = FindMountOf(Mounts, Problem.Subject);
	if (mount != nullptr && !Problem.File.IsEmpty())
	{
		return (mount->OwnerRoot / Problem.File.ToPath()).lexically_normal();
	}
	return Mounts.FromMountPath(GetProblemAsset(Problem.Subject));
}

std::vector<SProblemFixIt> GetProblemFixIts (const SProblemEntry& Entry, const SProblemFixContext& Context)
{
	return Context.Mounts != nullptr ? FixItBuilder_T(Entry, Context).Finish() : std::vector<SProblemFixIt>();
}

std::vector<SProblemFixIt> GetProblemFixIts (const SDiagnostic& Problem, const SProblemFixContext& Context)
{
	SProblemEntry entry;
	if (Context.View != nullptr)
	{
		entry = MakeEntry(*Context.View, Problem);
		FindSource(*Context.View, entry);
	}
	else
	{
		entry.Asset = FString(GetProblemAsset(Problem.Subject));
		entry.Problem = Problem;
	}
	return GetProblemFixIts(entry, Context);
}


namespace
{
/**
 * The lifecycle's fix-its of Problem. Those of a lost row are of all the rows that the same field lost: validate tells them as
 * one problem (RunValidation), and `validate --fix` pins every one of them (CollectRowPinFixIts).
 */
[[nodiscard]] std::vector<SLifecycleAction> ListLifecycleFixes (
	const SDiagnostic& Problem,
	const SProblemFixContext& Context)
{
	std::vector<SLifecycleAction> actions = Context.Repairs->GetFixIts(Problem);
	if (Problem.Code != Ref002 || Context.View == nullptr)
	{
		return actions;
	}
	Context.View->ForEachDiagnosticAt(Problem.Subject, [&] (EProblemSource Source, const SDiagnostic& Other)
	{
		if (Source == EProblemSource::Registry && Other.Code == Ref002 && Other.FieldPath == Problem.FieldPath
			&& Other.Message != Problem.Message)
		{
			std::ranges::move(Context.Repairs->GetFixIts(Other), std::back_inserter(actions));
		}
	});
	return actions;
}
}


std::vector<SLifecycleAction> GetSafeFixes (
	std::span<const SProblemEntry> Entries,
	const SProblemFixContext& Context,
	std::vector<const SProblemEntry*>* OutRepaired)
{
	std::vector<SLifecycleAction> actions;
	std::multimap<FString, size_t> byPath;   // there may be thousands
	if (Context.Mounts == nullptr || Context.Repairs == nullptr)
	{
		return actions;
	}
	for (const SProblemEntry& entry : Entries)
	{
		if (entry.Origin != ProblemOrigin_E::Validation)
		{
			continue;
		}
		bool bRepaired = false;
		for (SLifecycleAction& action : ListLifecycleFixes(entry.Problem, Context))
		{
			if (!IsSafeFix(action, Context)
				|| !ExplainNotWritten(Context, FindMountOf(*Context.Mounts, action.Path)).IsEmpty())
			{
				continue;
			}
			bRepaired = true;
			// One lost row that several assets name is one pin.
			const auto [first, last] = byPath.equal_range(action.Path);
			if (std::none_of(first, last, [&] (const auto& Known) { return actions[Known.second] == action; }))
			{
				byPath.emplace(action.Path, actions.size());
				actions.push_back(std::move(action));
			}
		}
		if (bRepaired && OutRepaired != nullptr)
		{
			OutRepaired->push_back(&entry);
		}
	}
	return actions;
}

#if FRT_WITH_DEV_TOOLS
// ---------------- The lines that validate does not know ----------------

std::vector<SProblemEntry> ListBuildProblems (
	const CRegistryView& View,
	std::span<const SDiagnostic> Problems,
	std::span<const SProblemEntry> Listed)
{
	std::vector<SProblemEntry> entries;
	if (Problems.empty())
	{
		return entries;
	}
	std::multimap<FStringView, const SDiagnostic*> listed;   // by subject
	std::multimap<FStringView, FStringView> missing;         // by asset: the names of the files that it needs and that are gone
	std::set<FStringView> conflicted;                        // the documents with the lines of both sides of a merge
	for (const SProblemEntry& entry : Listed)
	{
		listed.emplace(entry.Problem.Subject, &entry.Problem);
		if (entry.Problem.Line != 0u && entry.Problem.Message == DescribeConflict(entry.Problem.Line))
		{
			conflicted.insert(entry.Asset);   // nothing can be made of it, whatever a build says of what it read
		}
		if (const FStringView file = GetMissingCompanion(entry.Problem); !file.IsEmpty())
		{
			missing.emplace(entry.Asset, GetMountPathLeaf(file));
		}
	}
	// A build that stopped at such a file says once more, and with less, what the line about the file says.
	const auto isAboutMissing = [&] (const SDiagnostic& Problem)
	{
		const auto [begin, end] = missing.equal_range(FindAsset(View, Problem.Subject));
		const std::optional<FString> plain = begin != end ? text::DecodeUriEscapes(Problem.Message) : std::nullopt;   // it has the name as the file writes it
		return std::any_of(begin, end, [&] (const auto& File)
		{
			return Problem.Message.View().Contains(File.second)
				|| (plain.has_value() && plain->View().Contains(File.second));
		});
	};
	for (const SDiagnostic& problem : Problems)
	{
		const auto [begin, end] = listed.equal_range(problem.Subject);
		const bool bListed = std::any_of(begin, end, [&] (const auto& Known)
		{
			return Known.second->Code == problem.Code && Known.second->Message == problem.Message;
		});
		if (!bListed && !isAboutMissing(problem) && !conflicted.contains(FindAsset(View, problem.Subject)))
		{
			entries.push_back(MakeEntry(View, problem));
			entries.back().Origin = ProblemOrigin_E::Build;
			listed.emplace(problem.Subject, &problem);   // two builds of one thing may say the same
		}
	}
	return entries;
}

bool BuildProblems_T::Update (bool bNeeded, uint64 NowMs, TFunctionRef<List_T()> Ask)
{
	// The clock is the system's, which may be set back.
	if (!bNeeded || (AskedMs != 0u && NowMs >= AskedMs && NowMs < AskedMs + kBuildProblemsIntervalMs))
	{
		return false;
	}
	AskedMs = std::max<uint64>(NowMs, 1u);
	List_T list = Ask();
	if (list == List)
	{
		return false;
	}
	List = std::move(list);
	return true;
}

void BuildProblems_T::Reset () noexcept
{
	List.reset();
	AskedMs = 0u;
}


namespace
{
struct CookReportFile_D
{
	std::filesystem::path Path;   // empty: there is none
	int64 Time = 0;               // in seconds since 1970 (UTC)
};


[[nodiscard]] CookReportFile_D FindNewestCookReport (const std::filesystem::path& LocalFolder)
{
	const std::filesystem::path folder = LocalFolder / "Cooked";
	CookReportFile_D newest;
	int64 newestTime = 0;
	(void)platform::EnumerateDirectory(folder, [&] (const platform::SDirectoryEntry& Target)
	{
		if (Target.Stat.bDirectory)
		{
			const std::filesystem::path file =
				folder / Target.Name.ToPath() / "Metadata" / CookReportFileName.View().ToPath();
			if (const std::optional<platform::SFileStat> stat = platform::Stat(file);
				stat.has_value() && stat->LastWriteTime > newestTime)
			{
				newestTime = stat->LastWriteTime;
				newest.Path = file;
			}
		}
		return true;
	});
	constexpr int64 kTicksPerSecond = 10'000'000;         // a file time's, of 100 ns
	constexpr int64 kSecondsUntil1970 = 11'644'473'600;   // from 1601, where file times begin
	newest.Time = newest.Path.empty() ? 0 : newestTime / kTicksPerSecond - kSecondsUntil1970;
	return newest;
}
}


int64 FindLastCookTime (const std::filesystem::path& LocalFolder)
{
	return FindNewestCookReport(LocalFolder).Time;
}

LastCook_D ReadLastCook (const CRegistryView& View, const std::filesystem::path& LocalFolder)
{
	const CookReportFile_D newest = FindNewestCookReport(LocalFolder);
	LastCook_D cook;
	SCookReport report;
	const std::optional<FString> text = newest.Path.empty() ? std::nullopt : platform::ReadFileText(newest.Path);
	if (!text.has_value() || !ReadCookReport(*text, report))
	{
		return cook;
	}
	cook.Time = newest.Time;
	cook.Target = report.Target;
	for (const SCookReportExcluded& excluded : report.Excluded)
	{
		// What went since then is no problem of the project's any more.
		if (!View.FindByPath(excluded.Path).has_value())
		{
			continue;
		}
		SDiagnostic problem;
		problem.Severity = ESeverity::Info;
		problem.Subject = excluded.Path;
		problem.Message = FString::Format("the last cook ({}) left it out: {}", report.Target, excluded.Reason);
		SProblemEntry& entry = cook.Entries.emplace_back(MakeEntry(View, std::move(problem)));
		entry.Origin = ProblemOrigin_E::Cook;
		entry.Cause = FString::Format("Left out of the last cook: {}", excluded.Reason);
	}
	return cook;
}


namespace
{
// ". 5 files get their .meta or its repair when it is over: a.png, b.png, c.png and 2 more"; empty: nothing waits.
[[nodiscard]] FString DescribeWaitingFiles (const CRegistryView& View, bool bOfEngine)
{
	constexpr size_t kMaxNamed = 3u;
	std::vector<FStringView> files;
	View.ForEachProblem([&] (FStringView Subject, EProblemSource, const SDiagnostic& Problem)
	{
		if (HasToWaitForOperation(Problem) && Subject.StartsWith("/Engine/") == bOfEngine)
		{
			files.push_back(Subject);
		}
	});
	if (files.empty())
	{
		return {};
	}
	std::ranges::sort(files, LessPortableThenBytes);
	FString text = files.size() == 1u
		? FString(". 1 file gets its .meta or its repair when it is over: ")
		: FString::Format(". {} files get their .meta or their repair when it is over: ", files.size());
	for (size_t i = 0u; i < std::min(files.size(), kMaxNamed); ++i)
	{
		text.Append(i == 0u ? "" : ", ").Append(unicode::ToDisplayText(GetMountPathLeaf(files[i])));
	}
	if (files.size() > kMaxNamed)
	{
		text.AppendFormat(" and {} more", files.size() - kMaxNamed);
	}
	return text;
}
}


std::vector<SProblemEntry> ListUnfinishedOperations (const CAssetRepairs& Repairs, const CRegistryView* View)
{
	std::vector<SProblemEntry> entries;
	for (const UnfinishedOp_D& op : Repairs.GetUnfinishedOps())
	{
		SProblemEntry& entry = entries.emplace_back();
		entry.Problem.Severity = ESeverity::Error;
		entry.Problem.Subject = op.Root;
		entry.Problem.Message = op.Verb.IsEmpty()
			? op.Why
			: FString::Format(
				"'{}' could not be finished, and nothing else is written until it is: {}", op.Verb, op.Why);
		if (View != nullptr)
		{
			entry.Problem.Message += DescribeWaitingFiles(*View, op.Root == "/Engine");
		}
		entry.Asset = op.Root;
		entry.bFolder = true;
		entry.Origin = ProblemOrigin_E::Operation;
	}
	return entries;
}

// ---------------- External tools ----------------

std::vector<ToolLine_D> ListUsedTools (const CRegistryView& View)
{
	std::map<FStringView, FStringView> toolOf;   // by importer
	View.ForEachRecord([&] (SRecordId Record)
	{
		const FStringView name = View.GetImporterName(Record);
		if (!name.IsEmpty() && !toolOf.contains(name))
		{
			const SImporterDesc* const importer = FindImporter(name);
			toolOf.emplace(name, importer != nullptr ? GetExternalTool(*importer) : FStringView());
		}
	});
	std::vector<ToolLine_D> lines;
	for (const auto& [importer, tool] : toolOf)
	{
		if (tool.IsEmpty()
			|| std::any_of(lines.begin(), lines.end(), [&] (const ToolLine_D& Line) { return Line.Tool == tool; }))
		{
			continue;
		}
		const SToolStatus status = CExternalTools::Get().GetStatus(tool);
		ToolLine_D& line = lines.emplace_back();
		line.Tool = FString(tool);
		line.bAvailable = status.bAvailable;
		if (!status.bAvailable)
		{
			line.Text = DescribeToolUnavailable(status);
			continue;
		}
		// The version that a process of it said, without its build and its exporter, else the one that the file has.
		FString version =
			status.Identity.has_value() ? FString(status.Identity->Version.View().SplitFirst(' ').Left) : FString();
		if (version.IsEmpty())
		{
			const std::optional<platform::SFileVersion> fileVersion =
				platform::GetExecutableVersion(status.Exe.ToPath());
			version = fileVersion.has_value() ? FormatFileVersion(*fileVersion) : FString();
		}
		line.Text = FString::Format(
			"{}{}{}, {}", tool, version.IsEmpty() ? "" : " ", version,
			FString::FromPath(status.Exe.ToPath(), EPathStyle::Generic));
	}
	return lines;
}

FString SetBlenderLocation (
	const std::filesystem::path& Exe,
	const SToolSettings& Settings,
	config::CConfig& Config,
	TFunctionRef<void(const SToolSettings& NewSettings)> Reconfigure,
	FToolVersionQuery GetVersion)
{
	const std::span<const SExternalToolInfo> tools = CExternalTools::GetToolInfos();
	const auto blender = std::find_if(
		tools.begin(), tools.end(), [] (const SExternalToolInfo& Tool) { return Tool.Name.View() == "Blender"; });
	const SToolInstallLayout& layout = GetBlenderInstallLayout();
	const FString path = FString::FromPath(Exe, EPathStyle::Generic);
	const SToolLocation found = LocateToolExecutable(*blender, path, layout, {}, GetVersion);
	if (!found.bFound)
	{
		return found.Reason;
	}
	// Another program may have a version as high, and the one that starts Blender in a window stands beside it.
	if (!FoldEqual(FString::FromPath(Exe.filename()), layout.ExeName) || !found.Version.has_value()
		|| !platform::Stat(GetBlenderExporterFile(Exe, *found.Version)).has_value())
	{
		return FString::Format("{} is no Blender: {} with its glTF exporter beside it is", path, layout.ExeName);
	}
	const config::CConfig before = Config;
	Config.Set("Tools", blender->ExeSetting, path.View());
	if (!Config.Save())
	{
		// Not the value alone, which another layer may have said: the next save of any setting would make it the user's own.
		Config = before;
		return FString::Format("{} could not be written", FString::FromPath(Config.GetUserLayerPath()));
	}
	SToolSettings settings = Settings;
	settings.BlenderExe = path;
	Reconfigure(settings);
	return {};
}

// ---------------- Fix-its at work ----------------

void ProblemFixes_T::Start (
	const SProblemFixIt& Fix,
	std::span<const SProblemEntry* const> Entries,
	AssetCommands_T& Commands,
	CDocumentSet* Documents,
	const CRegistryView& View)
{
	ProblemFix_D started;
	started.Label = Fix.Label;
	const bool bEdit = Fix.Command.Kind == AssetCommandKind_E::Edit && Documents != nullptr && !Entries.empty();
	if (bEdit)
	{
		started.Document = SAssetId { Fix.Command.Target.Guid, 0u };
		started.DocumentPath = Entries.front()->Asset;
		started.Waiting = std::make_shared<const SProblemFixIt>(Fix);
	}
	else
	{
		started.Ticket = Commands.Submit(Fix.Command);
	}
	std::set<ProblemKey_T> keys;   // "Fix all safe" may be thousands
	for (const SProblemEntry* const entry : Entries)
	{
		keys.insert(MakeProblemKey(entry->Problem));
	}
	std::erase_if(Fixes, [&] (const ProblemFix_D& Old) { return keys.contains(MakeProblemKey(Old)); });
	for (const SProblemEntry* const entry : Entries)
	{
		if (keys.erase(MakeProblemKey(entry->Problem)) == 0u)
		{
			continue;
		}
		ProblemFix_D& fix = Fixes.emplace_back(started);
		fix.Code = entry->Problem.Code;
		fix.Subject = entry->Problem.Subject;
		fix.FieldPath = entry->Problem.FieldPath;
		fix.Message = entry->Problem.Message;
		fix.Origin = entry->Origin;
	}
	std::sort(
		Fixes.begin(), Fixes.end(),
		[] (const ProblemFix_D& A, const ProblemFix_D& B) { return MakeProblemKey(A) < MakeProblemKey(B); });
	if (bEdit)
	{
		SubmitEdits(Commands, *Documents, View);
	}
}

void ProblemFixes_T::SubmitEdits (AssetCommands_T& Commands, CDocumentSet& Documents, const CRegistryView& View)
{
	for (ProblemFix_D& fix : Fixes)
	{
		if (fix.Waiting == nullptr || Documents.HasPending(fix.Document)
			|| std::any_of(Fixes.begin(), Fixes.end(), [&fix] (const ProblemFix_D& Other)
			{
				return Other.State == ProblemFixState_E::Fixing && Other.DoneMs == 0u && Other.Waiting == nullptr
					&& Other.Document == fix.Document;
			}))
		{
			continue;
		}
		const std::shared_ptr<const SProblemFixIt> edit = std::move(fix.Waiting);
		fix.Waiting = nullptr;
		SDiagnostic problem;
		const CDataDocument* open = Documents.Find(fix.Document);
		if (open == nullptr)
		{
			open = Documents.Open(fix.Document, fix.DocumentPath, &problem);
		}
		if (open == nullptr)
		{
			fix.State = ProblemFixState_E::Refused;
			fix.Text = problem.Message;
			continue;
		}
		// The set knows a document by its id alone.
		if (!FoldEqual(open->GetMountPath(), fix.DocumentPath) && View.FindFile(fix.DocumentPath).has_value())
		{
			fix.State = ProblemFixState_E::Refused;
			fix.Text = FString::Format(
				"nothing was changed: {}, which has the same id, is open. Give one of the two a new id first",
				unicode::ToDisplayText(open->GetMountPath()));
			continue;
		}
		if (open->IsDirty() && HasAlready(*open, *edit))
		{
			fix.State = ProblemFixState_E::Unsaved;
			fix.Text = FString::Format(
				"the open {} has it already, and it goes when that is saved", DisplayLeaf(fix.DocumentPath));
			continue;
		}
		if (const FString why = ExplainOutdated(View, fix, *edit); !why.IsEmpty())
		{
			fix.State = ProblemFixState_E::Refused;
			fix.Text = why;
			continue;
		}
		if (!HoldsStill(*open, *edit))
		{
			fix.State = ProblemFixState_E::Refused;
			fix.Text = "nothing was changed: the field has another value by now";
			continue;
		}
		fix.bLeftUnsaved = open->IsDirty();
		fix.Ticket = Commands.Submit(edit->Command);
		fix.EditNumber = Documents.GetLastEdit(fix.Document);
	}
}

void ProblemFixes_T::Update (
	AssetCommands_T& Commands,
	CDocumentSet* Documents,
	const CRegistryView& View,
	std::span<const SProblemEntry> More,
	uint64 MoreMs,
	uint64 NowMs)
{
	std::map<uint64, AssetCommandOutcome_D> outcomes;   // one command may be of thousands
	for (ProblemFix_D& fix : Fixes)
	{
		if (fix.State != ProblemFixState_E::Fixing || fix.DoneMs != 0u || fix.Waiting != nullptr)
		{
			continue;
		}
		const uint64 ticket = fix.UndoTicket != 0u ? fix.UndoTicket
			: fix.SaveTicket != 0u ? fix.SaveTicket
			: fix.Ticket;
		const auto [asked, bNew] = outcomes.try_emplace(ticket);
		if (bNew)
		{
			asked->second = Commands.GetOutcome(ticket);
		}
		const AssetCommandOutcome_D& outcome = asked->second;
		switch (outcome.State)
		{
			case AssetCommandState_E::Queued:
			case AssetCommandState_E::Running: continue;   // however long
			case AssetCommandState_E::Refused:
			case AssetCommandState_E::NotApplied:
				if (fix.SaveTicket != 0u)
				{
					EndUnsaved(fix, outcome, Commands, Documents);
					continue;
				}
				fix.State = outcome.State == AssetCommandState_E::Refused
					? ProblemFixState_E::Refused
					: ProblemFixState_E::NotApplied;
				fix.Text = FindFixRefusal(outcome, fix);
				continue;
			case AssetCommandState_E::Forgotten:
				fix.State = ProblemFixState_E::NoChange;
				fix.Text = "what became of it is no longer known";
				continue;
			case AssetCommandState_E::Applied: break;
		}
		if (fix.UndoTicket != 0u)
		{
			fix.State = ProblemFixState_E::Refused;   // Text says why it was not saved
			continue;
		}
		if (fix.Document.IsValid() && fix.SaveTicket == 0u && Documents != nullptr)
		{
			// Somebody edited it meanwhile, or asked to.
			fix.bLeftUnsaved = fix.bLeftUnsaved || Documents->GetLastEdit(fix.Document) != fix.EditNumber;
		}
		if (fix.Document.IsValid() && fix.SaveTicket == 0u && !fix.bLeftUnsaved)
		{
			SAssetCommand save;
			save.Kind = AssetCommandKind_E::Save;
			save.Items.push_back({ fix.Document });
			fix.SaveTicket = Commands.Submit(std::move(save));
			continue;
		}
		if (fix.bLeftUnsaved)
		{
			fix.State = ProblemFixState_E::Unsaved;
			fix.Text = FString::Format(
				"done, and it goes when {} is saved: that has other unsaved changes", DisplayLeaf(fix.DocumentPath));
		}
		fix.DoneMs = std::max<uint64>(NowMs, 1u);
	}
	if (Documents != nullptr)
	{
		SubmitEdits(Commands, *Documents, View);
	}
	CheckLines(More, MoreMs, false);
}

void ProblemFixes_T::EndUnsaved (
	ProblemFix_D& Fix,
	const AssetCommandOutcome_D& Outcome,
	AssetCommands_T& Commands,
	const CDocumentSet* Documents)
{
	if (Fix.UndoTicket == 0u)
	{
		Fix.Text = FindFixRefusal(Outcome, Fix);
		if (Documents != nullptr && !Documents->HasPending(Fix.Document)
			&& Documents->GetLastEdit(Fix.Document) == Fix.EditNumber)
		{
			Fix.UndoTicket = Commands.UndoIfLast(Fix.Ticket);
		}
		if (Fix.UndoTicket != 0u)
		{
			return;
		}
	}
	// Somebody edits the document as well, and an undo would take that back.
	Fix.State = ProblemFixState_E::Unsaved;
	Fix.Text = FString::Format("the open {} has it, but was not saved: {}", DisplayLeaf(Fix.DocumentPath), Fix.Text);
}

void ProblemFixes_T::TakeList (std::span<const SProblemEntry> Entries, uint64 ListMs)
{
	CheckLines(Entries, ListMs, true);
}

void ProblemFixes_T::CheckLines (std::span<const SProblemEntry> Lines, uint64 LinesMs, bool bList)
{
	const auto isOfLines = [bList] (const ProblemFix_D& Fix)
	{
		return (Fix.Origin == ProblemOrigin_E::Validation) == bList;
	};
	if (std::none_of(Fixes.begin(), Fixes.end(), isOfLines))
	{
		return;
	}
	std::set<ProblemKey_T> there;
	for (const SProblemEntry& line : Lines)
	{
		there.insert(MakeProblemKey(line.Problem));
	}
	std::erase_if(Fixes, [&] (ProblemFix_D& Fix)
	{
		// Lines made before the command ended say nothing about it. A fix that was refused, or did nothing, is over as soon as the
		// problem went some other way.
		const bool bAtWork = Fix.State == ProblemFixState_E::Fixing && Fix.DoneMs == 0u;
		if (!isOfLines(Fix) || bAtWork || LinesMs < Fix.DoneMs)
		{
			return false;
		}
		if (!there.contains(MakeProblemKey(Fix)))
		{
			return true;
		}
		if (Fix.State == ProblemFixState_E::Fixing && LinesMs >= Fix.DoneMs + kFixOutcomeTimeoutMs)
		{
			Fix.State = ProblemFixState_E::NoChange;
			Fix.Text = "done, but the problem is still there";
		}
		return false;
	});
}

const ProblemFix_D* ProblemFixes_T::Find (const SDiagnostic& Problem) const noexcept
{
	const ProblemKey_T key = MakeProblemKey(Problem);
	const auto found = std::lower_bound(
		Fixes.begin(), Fixes.end(), key,
		[] (const ProblemFix_D& Fix, const ProblemKey_T& Key) { return MakeProblemKey(Fix) < Key; });
	return found != Fixes.end() && MakeProblemKey(*found) == key ? &*found : nullptr;
}

bool ProblemFixes_T::IsAwaitingList () const noexcept
{
	return std::any_of(Fixes.begin(), Fixes.end(), [] (const ProblemFix_D& Fix)
	{
		return Fix.State == ProblemFixState_E::Fixing && Fix.DoneMs != 0u && Fix.Origin == ProblemOrigin_E::Validation;
	});
}

bool ProblemFixes_T::IsAwaitingLines () const noexcept
{
	return std::any_of(Fixes.begin(), Fixes.end(), [] (const ProblemFix_D& Fix)
	{
		return Fix.State == ProblemFixState_E::Fixing && Fix.DoneMs != 0u && Fix.Origin != ProblemOrigin_E::Validation;
	});
}
#endif
}
