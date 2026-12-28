#include "Assets/Editing/DataDocument.h"

#include <algorithm>
#include <atomic>
#include <utility>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Editing/DocumentSnapshot.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/DocumentWriters.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Pipeline/Importers/ImporterUtils.h"
#include "Assets/Pipeline/Importers/LegacyMaterialTree.h"
#include "Assets/Pipeline/Importers/LegacyTextReader.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/TextAssetIO.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/DocumentIO.h"
#include "Reflect/ReflectedAccess.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"
#include "Reflect/Upgrade.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
using reflect::CDataTree;
using reflect::CDataTreeBuilder;
using reflect::CDataTreeEdit;
using reflect::EDataNodeKind;
using reflect::EKind;
using reflect::EMergeUnit;
using reflect::EReflectedEditOp;
using reflect::HDataNode;
using reflect::SReflectedEdit;
using reflect::STypeInfo;
using reflect::TypeId;

constexpr uint32 InvalidNode = CDataTreeEdit::InvalidNode;
// Undo records kept per document: past this, the oldest go.
constexpr size_t MaxUndo = 1000u;
constexpr FStringLiteral NoteKey = "$note";

// Every document's revisions come from this one counter, so a revision never repeats in the process: a document closed and
// opened again (CDocumentSet::Close, CloseClean) starts above every revision the closed one had, so its transient build is
// newer (decision 25), and a cache keyed on a revision (CDocumentAccess) never takes the new document for the old one,
// even at the old one's address.
std::atomic<uint64> GLastRevision { 0u };

[[nodiscard]] uint64 NextRevision () noexcept
{
	return GLastRevision.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

[[nodiscard]] const reflect::CTypeRegistry& Types () noexcept
{
	return reflect::CTypeRegistry::Get();
}

// A legacy material (AssetManager-Design §12.3's note; M7 decision 26): Material.Legacy's records are frt.Material, so the
// inspector lists and opens them, but read-only - a `.frt`-shaped text must never land in a `.frtmat.yml` - until the
// project's documents are migrated. The reason names both material steps by name: `documents` refuses a file below the
// legacy header's version 4 until `material-refs` converts it (every legacy material of a project behind is one), and
// `--all` runs neither in a root that records both (a stray MIG002 names); material-refs skips a file at version 4.
constexpr FStringLiteral LegacyMaterialSuffix = ".frtmat.yml";
constexpr FStringLiteral LegacyMaterialReadOnlyReason =
	"legacy material: run `FRT.bat assets migrate material-refs`, then `FRT.bat assets migrate documents`, to edit it";

[[nodiscard]] bool IsLegacyMaterialPath (FStringView MountPath) noexcept
{
	return MountPath.EndsWith<ESearchCase::IgnoreCaseAscii>(LegacyMaterialSuffix);
}

/**
 * The legacy material at MountPath as Material.Legacy analyzes it (M7 decisions 15, 26): its bytes read stably, decoded as
 * the importer decodes them (platform::DecodeTextFile: a UTF-8 byte order mark dropped, UTF-16 transcoded; text that is
 * then no UTF-8 refused), the format its first key names (versions 2 to 4 YAML, version 1 `key = value` lines), then
 * ConvertLegacyMaterialTree with no resolver - the v4 frt.Material tree, each legacy texture path left out (the
 * record's REF007 names it under its field). Out.Bytes and Out.Hash are the stored bytes', which the registry's file
 * hash and CDocumentSet::ReconcileWithDisk compare with. False, with OutProblem, when the file cannot be read or is no
 * text, no reader takes it, or the conversion refuses it.
 */
bool ReadLegacyMaterial (const CMountTable& Mounts, FStringView MountPath, SDocumentRead& Out, SDiagnostic* OutProblem)
{
	const auto fail = [&] (uint32 Code, FString Message)
	{
		if (OutProblem != nullptr)
		{
			*OutProblem =
				SDiagnostic { ESeverity::Error, Code, FString(MountPath), {}, 0u, 0u, {}, std::move(Message) };
		}
		return false;
	};
	const std::optional<std::filesystem::path> path = Mounts.FromMountPath(MountPath);
	FString bytes;
	const auto append = [&bytes] (std::span<const uint8> Chunk)
	{
		bytes += FStringView(reinterpret_cast<const char*>(Chunk.data()), static_cast<uint32>(Chunk.size()));
	};
	const platform::EStableRead stable =
		path.has_value() ? platform::ReadFileChunksStable(*path, append) : platform::EStableRead::Failed;
	if (stable != platform::EStableRead::Stable)
	{
		return fail(
			0u, FString::Format("cannot read {} (gone, or changing while read)", unicode::ToDisplayText(MountPath)));
	}
	const std::optional<FString> decoded = platform::DecodeTextFile(bytes);
	if (!decoded.has_value() || !decoded->IsValidUtf8())
	{
		return fail(
			0u, FString::Format("{}: the legacy material is not UTF-8 text", unicode::ToDisplayText(MountPath)));
	}
	const int32 version = text::GetTextAssetVersionFromText(*decoded);
	CDataTree legacy;
	if (version >= 2 && version <= 4)
	{
		SDiagnostic error;
		if (!reflect::ParseYaml(*decoded, legacy, &error))
		{
			return fail(
				0u,
				FString::Format(
					"{}: the legacy material does not parse: {}", unicode::ToDisplayText(MountPath), error.Message));
		}
	}
	else if (version == 1)
	{
		legacy = importers::ReadKeyValueTree(decoded->View());
	}
	else
	{
		return fail(
			0u,
			FString::Format(
				"{}: the legacy material's version {} has no reader (versions 1 to 4 have one)",
				unicode::ToDisplayText(MountPath), version));
	}
	SLegacyMaterialRead read = ConvertLegacyMaterialTree(legacy, MountPath);
	if (read.Error.has_value())
	{
		return fail(
			read.Error->Code, FString::Format("{}: {}", unicode::ToDisplayText(MountPath), read.Error->Message));
	}
	Out.Hash = hash::HashContent(bytes.View().AsBytes());
	// Routed as a `.frt` frt.Material document would be (Out is a fresh read: no problem set).
	Out.Route.Type = reflect::core_types::Get().Material;
	Out.Route.AssetType = EAssetTypeIndex::Material;
	Out.Type = Out.Route.Type;
	Out.Bytes = std::move(bytes);
	Out.Tree = std::move(read.Tree);
	return true;
}

[[nodiscard]] std::vector<FStringView> SplitPath (FStringView Path)
{
	std::vector<FStringView> segments;
	FStringView rest = Path;
	while (!rest.IsEmpty())
	{
		const SStringSplit split = rest.SplitFirst('.');
		segments.push_back(split.Left);
		rest = split.bFound ? split.Right : FStringView();
	}
	return segments;
}

[[nodiscard]] FString JoinPath (std::span<const FStringView> Segments)
{
	FString path;
	for (const FStringView segment : Segments)
	{
		if (!path.IsEmpty())
		{
			path += '.';
		}
		path += segment;
	}
	return path;
}

[[nodiscard]] std::optional<uint32> ParseIndex (FStringView Segment) noexcept
{
	if (Segment.IsEmpty() || Segment.Len() > 9u)
	{
		return std::nullopt;
	}
	uint32 value = 0u;
	for (const char ch : Segment)
	{
		if (ch < '0' || ch > '9')
		{
			return std::nullopt;
		}
		value = value * 10u + static_cast<uint32>(ch - '0');
	}
	return value;
}

[[nodiscard]] TypeId SkipOptionals (TypeId Type) noexcept
{
	for (uint32 depth = 0u; depth < reflect::MaxWalkDepth; ++depth)
	{
		const STypeInfo* info = Types().Get(Type);
		if (info == nullptr || info->Kind != EKind::Optional)
		{
			break;
		}
		Type = info->Element;
	}
	return Type;
}

[[nodiscard]] EKind KindOf (TypeId Type) noexcept
{
	const STypeInfo* info = Types().Get(SkipOptionals(Type));
	return info != nullptr ? info->Kind : EKind::Bool;
}


// What one prefix of a field path names: its value's type and the unit it merges by.
struct SStep
{
	TypeId Type = reflect::InvalidTypeId;
	EMergeUnit Unit = EMergeUnit::Whole;
};


// Each prefix of Segments (canonical) in ObjectType; false when one names nothing.
[[nodiscard]] bool DescribePath (TypeId ObjectType, std::span<const FStringView> Segments, std::vector<SStep>& Out)
{
	Out.clear();
	FString prefix;
	for (const FStringView segment : Segments)
	{
		if (!prefix.IsEmpty())
		{
			prefix += '.';
		}
		prefix += segment;
		const reflect::SReflectedPath resolved = reflect::ResolveReflectedPath(Types(), ObjectType, prefix);
		if (!resolved.bValid)
		{
			return false;
		}
		const reflect::EFieldFlags flags =
			resolved.Field != nullptr ? resolved.Field->Flags : reflect::EFieldFlags::None;
		const bool bKeyed = resolved.Field != nullptr && !resolved.Field->KeyField.IsEmpty();
		Out.push_back({ resolved.Type, reflect::GetMergeUnit(resolved.Type, flags, bKeyed) });
	}
	return true;
}

// The number of segments of the unit root: the first prefix that merges whole, else the whole path.
[[nodiscard]] size_t FindUnitRoot (std::span<const SStep> Steps) noexcept
{
	for (size_t i = 0u; i < Steps.size(); ++i)
	{
		if (Steps[i].Unit == EMergeUnit::Whole)
		{
			return i + 1u;
		}
	}
	return Steps.size();
}

// One step below Node of Tree: a map's key, a sequence's index.
[[nodiscard]] uint32 FindStep (const CDataTreeEdit& Tree, uint32 Node, FStringView Segment) noexcept
{
	switch (Tree.GetKind(Node))
	{
		case EDataNodeKind::Map: return Tree.FindChild(Node, Segment);
		case EDataNodeKind::Sequence:
		{
			const std::optional<uint32> index = ParseIndex(Segment);
			return index.has_value() && *index < Tree.GetCount(Node) ? Tree.GetValue(Node, *index) : InvalidNode;
		}
		default: return InvalidNode;
	}
}

[[nodiscard]] uint32 FindPath (const CDataTreeEdit& Tree, uint32 Node, std::span<const FStringView> Segments) noexcept
{
	for (const FStringView segment : Segments)
	{
		if (Node == InvalidNode)
		{
			return InvalidNode;
		}
		Node = FindStep(Tree, Node, segment);
	}
	return Node;
}

[[nodiscard]] HDataNode FindStep (HDataNode Node, FStringView Segment) noexcept
{
	if (Node.IsMap())
	{
		return Node.FindChild(Segment);
	}
	if (Node.IsSequence())
	{
		const std::optional<uint32> index = ParseIndex(Segment);
		return index.has_value() && *index < Node.GetCount() ? Node.GetValue(*index) : HDataNode();
	}
	return {};
}

[[nodiscard]] HDataNode FindPath (HDataNode Node, std::span<const FStringView> Segments) noexcept
{
	for (const FStringView segment : Segments)
	{
		Node = FindStep(Node, segment);
	}
	return Node;
}

// Whether Path names a key that Node's value has of its own and that no field reads: one that the type does not know (Canonical
// empty), or a former name beside the name that the field has now.
[[nodiscard]] bool IsUnknownKey (
	const CDataTreeEdit& Tree,
	uint32 Node,
	std::span<const FStringView> Path,
	FStringView Canonical) noexcept
{
	if (Path.empty() || Path.back().StartsWith('$'))
	{
		return false;
	}
	const uint32 owner = FindPath(Tree, Node, Path.first(Path.size() - 1u));
	if (owner == InvalidNode || Tree.GetKind(owner) != EDataNodeKind::Map
		|| Tree.FindChild(owner, Path.back()) == InvalidNode)
	{
		return false;
	}
	const uint32 dot = Canonical.FindLast('.');
	const FStringView name = dot != FStringView::NotFound ? Canonical.RightChop(dot + 1u) : Canonical;
	return Canonical.IsEmpty() || (name != Path.back() && Tree.FindChild(owner, name) != InvalidNode);
}

// Whether Value can stand for a whole document in place of Document: it says the same type.
[[nodiscard]] bool HasTypeOf (HDataNode Value, HDataNode Document) noexcept
{
	const HDataNode type = Value.IsMap() ? Value.FindChild("$type") : HDataNode();
	const HDataNode wanted = Document.IsMap() ? Document.FindChild("$type") : HDataNode();
	return type.IsScalar() && wanted.IsScalar() && type.GetText() == wanted.GetText();
}

// The maps at Segments below Node, made where absent or not a map; the last one's id.
uint32 EnsureMaps (CDataTreeEdit& Tree, uint32 Node, std::span<const FStringView> Segments)
{
	for (const FStringView segment : Segments)
	{
		uint32 child = Tree.FindChild(Node, segment);
		if (child == InvalidNode || Tree.GetKind(child) != EDataNodeKind::Map)
		{
			child = Tree.SetMap(Node, segment);
		}
		Node = child;
	}
	return Node;
}

[[nodiscard]] CDataTree CopySubtree (HDataNode Node)
{
	CDataTree out;
	CDataTreeBuilder builder;
	if (Node.IsValid() && builder.Subtree(Node))
	{
		(void)builder.Finish(out);
	}
	return out;
}

[[nodiscard]] CDataTree MakeEmpty (bool bSequence)
{
	CDataTree out;
	CDataTreeBuilder builder;
	(void)(bSequence ? builder.BeginSequence(0u, 0u) : builder.BeginMap(0u, 0u));
	(void)builder.End();
	(void)builder.Finish(out);
	return out;
}


// FindLeftOutDefault's walk: the C++ default the value at Path reads as when a whole value holding it leaves it out, and
// the type there (an optional's own when the path ends on one).
struct SLeftOutDefault
{
	HDataNode Node;
	TypeId Type = reflect::InvalidTypeId;
};


[[nodiscard]] SLeftOutDefault WalkLeftOutDefault (TypeId ObjectType, FStringView Path)
{
	const reflect::CTypeRegistry& registry = Types();
	SLeftOutDefault at { registry.GetDefaultsTree(ObjectType), ObjectType };
	FString prefix;
	FStringView rest = Path;
	while (!rest.IsEmpty())
	{
		const SStringSplit split = rest.SplitFirst('.');
		const FStringView segment = split.Left;
		rest = split.bFound ? split.Right : FStringView();
		// Inside an optional's value, which ReadTyped constructs afresh when it fills it.
		const TypeId outer = SkipOptionals(at.Type);
		if (outer != at.Type)
		{
			at.Node = registry.GetDefaultsTree(outer);
		}
		const STypeInfo* info = registry.Get(outer);
		prefix = prefix.IsEmpty() ? FString(segment) : FString::Format("{}.{}", prefix, segment);
		const reflect::SReflectedPath resolved = reflect::ResolveReflectedPath(registry, ObjectType, prefix);
		if (!resolved.bValid || info == nullptr)
		{
			return {};
		}
		if (info->Kind == EKind::Array || info->Kind == EKind::StringMap)
		{
			// A list item, a keyed or string-map entry: ReadTyped clears the container and constructs each element afresh.
			at.Node = registry.GetDefaultsTree(SkipOptionals(resolved.Type));
		}
		else
		{
			HDataNode child = at.Node.IsMap() ? at.Node.FindChild(segment) : HDataNode();
			if (!child.IsValid())
			{
				// No enclosing default holds the struct here: its own defaults tree from here on.
				const HDataNode own = registry.GetDefaultsTree(outer);
				child = own.IsMap() ? own.FindChild(segment) : HDataNode();
			}
			at.Node = child;
		}
		at.Type = resolved.Type;
	}
	return at;
}

// The order that moves the item at From to To (SetEntryOrder's: entry i becomes the one at Order[i]).
[[nodiscard]] std::vector<uint32> MakeMoveOrder (uint32 Count, uint32 From, uint32 To)
{
	std::vector<uint32> order;
	order.reserve(Count);
	for (uint32 i = 0u; i < Count; ++i)
	{
		if (i != From)
		{
			order.push_back(i);
		}
	}
	order.insert(order.begin() + To, From);
	return order;
}

[[nodiscard]] bool Fail (FString* OutError, FString Message)
{
	if (OutError != nullptr)
	{
		*OutError = std::move(Message);
	}
	return false;
}

/**
 * Edit applied at Rel (at least one segment, RelSteps their types) inside Unit, a whole value's working copy (its root the
 * value at the unit root): the change inside a whole value. Containers on the way that are absent are made (Set, AddKey).
 */
bool ApplyInsideUnit (
	CDataTreeEdit& Unit,
	std::span<const FStringView> Rel,
	std::span<const SStep> RelSteps,
	const SReflectedEdit& Edit,
	HDataNode Value,
	FString* OutError)
{
	const bool bCreates = Edit.Op == EReflectedEditOp::Set || Edit.Op == EReflectedEditOp::AddKey;
	uint32 parent = Unit.GetRoot();
	for (size_t i = 0u; i + 1u < Rel.size(); ++i)
	{
		uint32 child = FindStep(Unit, parent, Rel[i]);
		if (child == InvalidNode || (Unit.IsNull(child) && bCreates))
		{
			if (!bCreates || Unit.GetKind(parent) != EDataNodeKind::Map)
			{
				return Fail(OutError, FString::Format("'{}' names nothing here", JoinPath(Rel.first(i + 1u))));
			}
			child = KindOf(RelSteps[i].Type) == EKind::Array
				? Unit.SetSequence(parent, Rel[i])
				: Unit.SetMap(parent, Rel[i]);
		}
		parent = child;
	}
	const FStringView last = Rel.back();
	const EDataNodeKind kind = Unit.GetKind(parent);
	if (kind != EDataNodeKind::Map && kind != EDataNodeKind::Sequence)
	{
		return Fail(OutError, FString::Format("'{}' holds no entries", JoinPath(Rel.first(Rel.size() - 1u))));
	}
	const bool bSequence = kind == EDataNodeKind::Sequence;
	const std::optional<uint32> index = bSequence ? ParseIndex(last) : std::nullopt;
	const uint32 count = Unit.GetCount(parent);
	if (bSequence && !index.has_value())
	{
		return Fail(OutError, FString::Format("'{}' is no index of a list", last));
	}
	switch (Edit.Op)
	{
		case EReflectedEditOp::Set:
			if (bSequence)
			{
				if (*index >= count)
				{
					return Fail(
						OutError, FString::Format("index {} is past the {} item(s) of the list", *index, count));
				}
				return Unit.SetSubtreeAt(parent, *index, Value) != InvalidNode;
			}
			return Unit.SetSubtree(parent, last, Value) != InvalidNode;
		case EReflectedEditOp::AddKey:
			if (bSequence)
			{
				if (*index > count)
				{
					return Fail(
						OutError, FString::Format("index {} is past the end of the list ({} item(s))", *index, count));
				}
				if (Unit.AppendSubtree(parent, Value) == InvalidNode)
				{
					return Fail(OutError, "the item could not be added");
				}
				return *index == count || Unit.SetEntryOrder(parent, MakeMoveOrder(count + 1u, count, *index));
			}
			if (const uint32 existing = Unit.FindChild(parent, last); existing != InvalidNode && !Unit.IsNull(existing))
			{
				return Fail(OutError, FString::Format("'{}' is there already", last));
			}
			return Unit.SetSubtree(parent, last, Value) != InvalidNode;
		case EReflectedEditOp::RemoveKey:
			if (bSequence)
			{
				if (*index >= count)
				{
					return Fail(
						OutError, FString::Format("index {} is past the {} item(s) of the list", *index, count));
				}
				return Unit.RemoveAt(parent, *index);
			}
			if (Unit.FindChild(parent, last) == InvalidNode)
			{
				return Fail(
					OutError, FString::Format("'{}' has no entry '{}'", JoinPath(Rel.first(Rel.size() - 1u)), last));
			}
			return Unit.Remove(parent, last);
		case EReflectedEditOp::MoveItem:
			if (!bSequence || *index >= count || Edit.ToIndex >= count)
			{
				return Fail(
					OutError, FString::Format("cannot move item {} to {} in a list of {}", last, Edit.ToIndex, count));
			}
			return *index == Edit.ToIndex || Unit.SetEntryOrder(parent, MakeMoveOrder(count, *index, Edit.ToIndex));
		case EReflectedEditOp::Reset: break;
	}
	return Fail(OutError, "that edit does not apply inside a whole value");
}
}


HDataNode FindLeftOutDefault (TypeId ObjectType, FStringView CanonicalPath)
{
	return WalkLeftOutDefault(ObjectType, CanonicalPath).Node;
}

HDataNode FindWholeValueDefaults (TypeId ObjectType, FStringView CanonicalPath)
{
	const SLeftOutDefault at = WalkLeftOutDefault(ObjectType, CanonicalPath);
	const TypeId value = SkipOptionals(at.Type);
	if (value != at.Type || !at.Node.IsMap())
	{
		return Types().GetDefaultsTree(value);
	}
	return at.Node;
}


void CDataDocument::SetRecordProblems (std::vector<SDiagnostic> InProblems)
{
	Problems = OpenProblems;
	Problems.insert(
		Problems.end(), std::make_move_iterator(InProblems.begin()), std::make_move_iterator(InProblems.end()));
}

void CDataDocument::SetStatus (FString Text, bool bError)
{
	Status = std::move(Text);
	bStatusIsError = bError;
}

SAssetOp MakeSaveOp (FStringView MountPath, const DocumentSave_D& Save, const hash::SContentHash& Prior)
{
	SAssetOp op;
	op.Id = SGuid::NewRandom();
	op.Verb = "save-document";
	SAssetOpStep& step = op.Steps.emplace_back();
	step.Kind = EAssetOpStep::WriteFile;
	step.Path = FString(MountPath);
	step.Bytes.assign(Save.Text.View().AsBytes().begin(), Save.Text.View().AsBytes().end());
	step.Prior = EAssetOpPrior::Holds;
	step.PriorHash = Prior;
	return op;
}


CDataDocument::~CDataDocument () = default;

std::unique_ptr<CDataDocument> CDataDocument::Open (
	IDataDocumentHost* Host,
	const SAssetId& Id,
	FStringView MountPath,
	SDiagnostic* OutProblem)
{
	std::unique_ptr<CDataDocument> document(new CDataDocument());
	document->Host = Host;
	document->Id = SAssetId { Id.Guid, 0u };
	document->MountPath = FString(MountPath);
	if (!document->Load(OutProblem))
	{
		return nullptr;
	}
	return document;
}

bool CDataDocument::Load (SDiagnostic* OutProblem)
{
	const auto fail = [&] (uint32 Code, FString Message)
	{
		if (OutProblem != nullptr)
		{
			*OutProblem = SDiagnostic { ESeverity::Error, Code, MountPath, {}, 0u, 0u, {}, std::move(Message) };
		}
		return false;
	};
	const CMountTable* mounts = Host != nullptr ? Host->GetMounts() : nullptr;
	if (mounts == nullptr)
	{
		return fail(0u, FString::Format("{}: no mounts to read it from", unicode::ToDisplayText(MountPath)));
	}
	SDocumentRead read;
	SDiagnostic problem;
	const bool bLegacyMaterial = IsLegacyMaterialPath(MountPath);
	if (bLegacyMaterial
		? !ReadLegacyMaterial(*mounts, MountPath, read, &problem)
		: !ReadDocumentForWrite(*mounts, MountPath, read, &problem))
	{
		if (OutProblem != nullptr)
		{
			*OutProblem = std::move(problem);
		}
		return false;
	}
	if (!read.Route.IsRouted())
	{
		return fail(Type001, FString::Format("{}: {}", unicode::ToDisplayText(MountPath), read.Route.Problem));
	}
	const TypeId type = read.Route.Type;
	const TypeId rowType = type == reflect::core_types::Get().DataTable ? read.Route.RowType : reflect::InvalidTypeId;

	CDataTreeEdit edit(read.Tree);
	reflect::SUpgradeOptions upgradeOptions;
	upgradeOptions.Subject = MountPath;
	reflect::SUpgradeResult upgraded = reflect::RunUpgraders(type, edit, upgradeOptions);
	FString readOnly;
	if (bLegacyMaterial)
	{
		readOnly = LegacyMaterialReadOnlyReason;
	}
	else if (upgraded.bNewerVersion)
	{
		readOnly = "a newer build wrote it (TYPE005): this build reads it but never writes it";
	}
	else if (!upgraded.bOk)
	{
		const auto error = std::find_if(
			upgraded.Diagnostics.begin(), upgraded.Diagnostics.end(),
			[] (const SDiagnostic& Diagnostic) { return Diagnostic.Severity == ESeverity::Error; });
		readOnly = FString::Format(
			"its upgrade failed ({}): it opens as read",
			error != upgraded.Diagnostics.end() ? error->Message.View() : FStringView("an upgrader returned false"));
	}
	CDataTree finished;
	SDiagnostic error;
	if (!edit.Finish(finished, &error))
	{
		return fail(0u, FString::Format("{}: {}", unicode::ToDisplayText(MountPath), error.Message));
	}
	FString text;
	if (!reflect::EmitDocument(finished, type, text, &error))
	{
		if (readOnly.IsEmpty())
		{
			readOnly = FString::Format("it cannot be written canonically ({})", error.Message);
		}
		text = read.Bytes;
	}

	Type = type;
	RowType = rowType;
	Tree = std::move(edit);
	Finished = std::move(finished);
	SavedText = std::move(text);
	DiskHash = read.Hash;
	bDirty = false;
	OpenProblems = std::move(upgraded.Diagnostics);
	Problems = OpenProblems;
	bReadOnly = false;
	ReadOnlyReason.Clear();
	if (!readOnly.IsEmpty())
	{
		MakeReadOnly(std::move(readOnly));
	}
	else
	{
		const SDocumentWriteAccess access = Host->GetWriteAccess(MountPath);
		if (access.Writer == nullptr && !access.bBusy)
		{
			MakeReadOnly(access.Reason.IsEmpty() ? FString("this process writes nothing there") : access.Reason);
		}
	}
	Revision = NextRevision();
	ReadRevision = Revision;
	return true;
}

void CDataDocument::MakeReadOnly (FString Reason)
{
	bReadOnly = true;
	ReadOnlyReason = std::move(Reason);
}

void CDataDocument::Refinish ()
{
	Finished = Tree.Finish();
	FString text;
	bDirty = !Emit(text) || text != SavedText;
	Revision = NextRevision();
}

bool CDataDocument::Emit (FString& Out, SDiagnostic* OutError) const
{
	return reflect::EmitDocument(Finished, Type, Out, OutError);
}

std::shared_ptr<const DocumentSnapshot_D> CDataDocument::TakeSnapshot () const
{
	return DocumentSnapshot_D::FromTree(Finished);
}

FString CDataDocument::FindRowKey (uint64 RowId) const
{
	const HDataNode rows = Finished.GetRoot().FindChild("Rows");
	for (uint32 i = 0u; i < rows.GetCount(); ++i)
	{
		const FStringView key = rows.GetKey(i);
		if (GetRowId(key) == RowId)
		{
			return FString(key);
		}
	}
	return {};
}

uint64 CDataDocument::GetRowId (FStringView RowKey) const
{
	const HDataNode row = Finished.GetRoot().FindChild("Rows").FindChild(RowKey);
	if (const HDataNode pin = row.FindChild("$id"); pin.IsScalar() && !pin.IsNull())
	{
		if (const std::optional<uint64> pinned = importers::ParseRowIdPin(pin.GetText()))
		{
			return *pinned != 0u ? *pinned : 1u;
		}
	}
	return MakeRowId(RowKey);
}

std::vector<FString> CDataDocument::GetRowKeys () const
{
	std::vector<FString> keys;
	const HDataNode rows = Finished.GetRoot().FindChild("Rows");
	for (uint32 i = 0u; i < rows.GetCount(); ++i)
	{
		keys.emplace_back(rows.GetKey(i));
	}
	return keys;
}

HDataNode CDataDocument::GetOwnNode (const SAssetId& Target) const
{
	if (Target.Guid != Id.Guid)
	{
		return {};
	}
	if (!IsTable())
	{
		return Target.SubId == 0u ? Finished.GetRoot() : HDataNode();
	}
	if (Target.SubId == 0u)
	{
		return {};
	}
	const FString key = FindRowKey(Target.SubId);
	return key.IsEmpty() ? HDataNode() : Finished.GetRoot().FindChild("Rows").FindChild(key);
}

std::vector<HDataNode> CDataDocument::GetLayers (const SAssetId& Target) const
{
	std::vector<HDataNode> layers;
	const HDataNode own = GetOwnNode(Target);
	if (!own.IsValid())
	{
		return layers;
	}
	if (const HDataNode defaults = Types().GetDefaultsTree(GetObjectType()); defaults.IsValid())
	{
		layers.push_back(defaults);
	}
	if (IsTable())
	{
		if (const HDataNode tableDefaults = Finished.GetRoot().FindChild("Defaults"); tableDefaults.IsMap())
		{
			layers.push_back(tableDefaults);
		}
	}
	layers.push_back(own);
	return layers;
}

bool CDataDocument::CheckOutForEdit (FString* OutError)
{
	SCheckOutTask task;
	switch (PrepareCheckOut(task, OutError))
	{
		case ECheckOutStep::Done: return true;
		case ECheckOutStep::Busy:
		case ECheckOutStep::Refused: return false;
		case ECheckOutStep::Run: break;
	}
	return FinishCheckOut(RunCheckOut(task), OutError);
}

CDataDocument::ECheckOutStep CDataDocument::PrepareCheckOut (SCheckOutTask& OutTask, FString* OutError)
{
	if (bCheckedOut)
	{
		return ECheckOutStep::Done;
	}
	if (bReadOnly)
	{
		(void)Fail(OutError, FString::Format("read-only: {}", ReadOnlyReason));
		return ECheckOutStep::Refused;
	}
	const SDocumentWriteAccess access = Host != nullptr ? Host->GetWriteAccess(MountPath) : SDocumentWriteAccess {};
	const CMountTable* mounts = Host != nullptr ? Host->GetMounts() : nullptr;
	if (access.Writer == nullptr)
	{
		if (access.bBusy)
		{
			(void)Fail(OutError, "the asset writer is busy: try again");
			return ECheckOutStep::Busy;
		}
		MakeReadOnly(access.Reason.IsEmpty() ? FString("this process writes nothing there") : access.Reason);
		(void)Fail(OutError, ReadOnlyReason);
		return ECheckOutStep::Refused;
	}
	IVcsProvider* provider = access.Writer->FindProvider(MountPath);
	const std::optional<std::filesystem::path> path =
		mounts != nullptr ? mounts->FromMountPath(MountPath) : std::nullopt;
	if (provider == nullptr || !path.has_value())
	{
		MakeReadOnly(FString::Format("{} is in no mount this process writes", unicode::ToDisplayText(MountPath)));
		(void)Fail(OutError, ReadOnlyReason);
		return ECheckOutStep::Refused;
	}
	OutTask.Provider = provider;
	OutTask.File = FString::FromPath(*path);
	return ECheckOutStep::Run;
}

CDataDocument::SCheckOutOutcome CDataDocument::RunCheckOut (const SCheckOutTask& Task)
{
	SCheckOutOutcome outcome;
	if (Task.Provider == nullptr)
	{
		outcome.Result = { EVcsError::Failed, "no version control provider" };
		return outcome;
	}
	const std::span<const FString> file(&Task.File, 1u);
	outcome.Result = Task.Provider->CheckOut(file);
	if (outcome.Result.Error != EVcsError::None && outcome.Result.Error != EVcsError::Busy)
	{
		// Who holds it, as the provider says (Perforce: the user who has it open; a lock's owner).
		std::vector<SVcsStatus> status;
		if (Task.Provider->StatusOf(file, status).Error == EVcsError::None && !status.empty())
		{
			outcome.Owner = status.front().Owner;
		}
	}
	return outcome;
}

bool CDataDocument::FinishCheckOut (const SCheckOutOutcome& Outcome, FString* OutError)
{
	if (bReadOnly)
	{
		return Fail(OutError, FString::Format("read-only: {}", ReadOnlyReason));
	}
	if (Outcome.Result.Error == EVcsError::None)
	{
		bCheckedOut = true;
		return true;
	}
	if (Outcome.Result.Error == EVcsError::Busy)
	{
		return Fail(OutError, FString::Format("the version control is busy ({}): try again", Outcome.Result.Message));
	}
	MakeReadOnly(
		Outcome.Owner.IsEmpty()
			? FString::Format("the version control refused to check it out: {}", Outcome.Result.Message)
			: FString::Format("checked out by {}: {}", Outcome.Owner, Outcome.Result.Message));
	return Fail(OutError, ReadOnlyReason);
}

bool CDataDocument::CanApply (const SAssetCommand& Command, FString* OutError)
{
	const bool bApplies = ChangeWorkingCopy(Command, OutError).has_value();
	Tree.Reset(Finished);
	return bApplies;
}

std::optional<SAssetCommand> CDataDocument::Apply (const SAssetCommand& Command, FString* OutError)
{
	std::optional<SAssetCommand> inverse = ChangeWorkingCopy(Command, OutError);
	if (!inverse.has_value())
	{
		return std::nullopt;
	}
	// Only an edit that applies checks the file out: one that does not (a key that exists, nothing to reset) asks the VCS
	// nothing, so it never opens a file for edit that no edit changes.
	if (!CheckOutForEdit(OutError))
	{
		Tree.Reset(Finished);
		return std::nullopt;
	}
	Refinish();
	return inverse;
}

std::optional<SAssetCommand> CDataDocument::ChangeWorkingCopy (const SAssetCommand& Command, FString* OutError)
{
	const SReflectedEdit& edit = Command.Edit;
	if (bReadOnly)
	{
		(void)Fail(OutError, FString::Format("read-only: {}", ReadOnlyReason));
		return std::nullopt;
	}
	const TypeId objectType = GetObjectType();
	if (!Types().IsBound(objectType))
	{
		(void)Fail(OutError, "its type is not loaded (is the game module built?)");
		return std::nullopt;
	}
	if (Command.Target.Guid != Id.Guid || (IsTable() != (Command.Target.SubId != 0u)))
	{
		(void)Fail(
			OutError, IsTable() ? "an edit of a table names one of its rows" : "the edit is not of this document");
		return std::nullopt;
	}
	FString rowKey;
	uint32 rows = InvalidNode;
	uint32 object = Tree.GetRoot();
	if (IsTable())
	{
		rowKey = FindRowKey(Command.Target.SubId);
		rows = Tree.FindChild(Tree.GetRoot(), "Rows");
		object = rowKey.IsEmpty() || rows == InvalidNode ? InvalidNode : Tree.FindChild(rows, rowKey);
		if (object == InvalidNode)
		{
			(void)Fail(OutError, "the table has no such row");
			return std::nullopt;
		}
	}

	// The path: a trailing `$note` is the struct map's comment, never a field; the rest canonical (a former name names its
	// field, as in an undo record kept across a rename).
	std::vector<FStringView> raw = SplitPath(edit.FieldPath);
	const bool bNote = !raw.empty() && raw.back() == NoteKey.View();
	if (bNote)
	{
		raw.pop_back();
	}
	FString canonical;
	const bool bNamesField =
		raw.empty() || reflect::CanonicalReflectedPath(Types(), objectType, JoinPath(raw), canonical);
	if (edit.Op == EReflectedEditOp::Reset && !bNote && IsUnknownKey(Tree, object, raw, canonical))
	{
		// It can only go: no edit sets what no field is. The undo brings back the whole value that it was in.
		SAssetCommand inverse;
		inverse.Target = Command.Target;
		inverse.Edit.Op = EReflectedEditOp::Set;
		(void)Tree.FinishSubtree(object, inverse.Edit.Value);
		const uint32 owner = FindPath(Tree, object, std::span<const FStringView>(raw).first(raw.size() - 1u));
		if (!Tree.Remove(owner, raw.back()))
		{
			Tree.Reset(Finished);
			(void)Fail(OutError, FString::Format("'{}' cannot be taken out", edit.FieldPath));
			return std::nullopt;
		}
		return inverse;
	}
	if (!bNamesField)
	{
		(void)Fail(
			OutError, FString::Format("'{}' names no field of {}", edit.FieldPath, Types().Get(objectType)->Name));
		return std::nullopt;
	}
	const std::vector<FStringView> segments = SplitPath(canonical);
	std::vector<SStep> steps;
	if (!DescribePath(objectType, segments, steps))
	{
		(void)Fail(
			OutError, FString::Format("'{}' names no field of {}", edit.FieldPath, Types().Get(objectType)->Name));
		return std::nullopt;
	}
	const bool bWholeRow = segments.empty() && !bNote;
	if (bWholeRow && !IsTable() && edit.Op == EReflectedEditOp::Set
		&& HasTypeOf(edit.Value.GetRoot(), Finished.GetRoot()))
	{
		SAssetCommand inverse;
		inverse.Target = Command.Target;
		inverse.Edit.Op = EReflectedEditOp::Set;
		(void)Tree.FinishSubtree(object, inverse.Edit.Value);
		Tree.Reset(edit.Value);
		return inverse;
	}
	if (bWholeRow && (!IsTable() || edit.Op != EReflectedEditOp::Set))
	{
		(void)Fail(OutError, "an edit names a field");
		return std::nullopt;
	}
	const bool bNeedsValue = edit.Op == EReflectedEditOp::Set;
	if (bNeedsValue && edit.Value.IsEmpty())
	{
		(void)Fail(OutError, "Set needs a value");
		return std::nullopt;
	}
	if (bNote
		&& (edit.Op == EReflectedEditOp::Set ? !edit.Value.GetRoot().IsScalar() : edit.Op != EReflectedEditOp::Reset))
	{
		(void)Fail(OutError, "$note takes Set with text, or Reset");
		return std::nullopt;
	}

	// The inverse's scope, before anything changes: a row that is no map yet (null: every default) is the whole row; the
	// shallowest own prefix the edit creates; else the unit root.
	const size_t unitRoot = FindUnitRoot(steps);
	std::optional<SAssetCommand> inverse;
	const auto inverseOf = [&] (FString Path, uint32 Node)
	{
		SAssetCommand out;
		out.Target = Command.Target;
		out.Edit.FieldPath = std::move(Path);
		if (Node == InvalidNode)
		{
			out.Edit.Op = EReflectedEditOp::Reset;
		}
		else
		{
			out.Edit.Op = EReflectedEditOp::Set;
			(void)Tree.FinishSubtree(Node, out.Edit.Value);
		}
		return out;
	};
	if (bWholeRow || Tree.GetKind(object) != EDataNodeKind::Map)
	{
		inverse = inverseOf(FString(), object);
	}
	else if (bNote)
	{
		const uint32 owner = FindPath(Tree, object, segments);
		if (owner == InvalidNode || Tree.GetKind(owner) != EDataNodeKind::Map)
		{
			(void)Fail(OutError, "a $note goes on a value the document itself holds");
			return std::nullopt;
		}
		const uint32 note = Tree.FindChild(owner, NoteKey);
		if (edit.Op == EReflectedEditOp::Reset && note == InvalidNode)
		{
			(void)Fail(OutError, "there is no $note to reset");
			return std::nullopt;
		}
		FString path = canonical.IsEmpty() ? FString(NoteKey) : FString::Format("{}.{}", canonical, NoteKey);
		inverse = inverseOf(std::move(path), note);
	}
	else
	{
		size_t scope = unitRoot;
		for (size_t i = 1u; i <= unitRoot; ++i)
		{
			const uint32 node = FindPath(Tree, object, std::span<const FStringView>(segments).first(i));
			if (node == InvalidNode || (i < unitRoot && Tree.GetKind(node) != EDataNodeKind::Map))
			{
				scope = i;
				break;
			}
		}
		const std::span<const FStringView> scopeSegments = std::span<const FStringView>(segments).first(scope);
		inverse = inverseOf(JoinPath(scopeSegments), FindPath(Tree, object, scopeSegments));
	}

	// The change.
	const auto restore = [this] () { Tree.Reset(Finished); };
	bool bOk = false;
	if (bWholeRow)
	{
		bOk = Tree.SetSubtree(rows, rowKey, edit.Value.GetRoot()) != InvalidNode;
	}
	else
	{
		if (Tree.GetKind(object) != EDataNodeKind::Map)
		{
			object = Tree.SetMap(rows, rowKey);
		}
		if (bNote)
		{
			const uint32 owner = FindPath(Tree, object, segments);
			bOk = edit.Op == EReflectedEditOp::Set
				? Tree.SetSubtree(owner, NoteKey, edit.Value.GetRoot()) != InvalidNode
				: Tree.Remove(owner, NoteKey);
		}
		else if (edit.Op == EReflectedEditOp::Reset)
		{
			// The own key goes, at any depth the source holds it (inside a whole value too).
			const std::span<const FStringView> parentSegments =
				std::span<const FStringView>(segments).first(segments.size() - 1u);
			const uint32 parent = FindPath(Tree, object, parentSegments);
			if (parent == InvalidNode || Tree.GetKind(parent) != EDataNodeKind::Map
				|| Tree.FindChild(parent, segments.back()) == InvalidNode)
			{
				restore();
				(void)Fail(OutError, FString::Format("'{}' is not set here: nothing to reset", canonical));
				return std::nullopt;
			}
			bOk = Tree.Remove(parent, segments.back());
		}
		else if (segments.size() > unitRoot)
		{
			// Inside a whole value: the own value at the unit root becomes the effective one with the change, reduced to what
			// differs from the C++ default there when it is a struct.
			const std::span<const FStringView> unitSegments = std::span<const FStringView>(segments).first(unitRoot);
			const TypeId unitType = steps[unitRoot - 1u].Type;
			const CDataTree effective = reflect::MergeLayers(objectType, GetLayers(Command.Target));
			const uint32 ownUnit = FindPath(Tree, object, unitSegments);
			CDataTree base;
			if (ownUnit != InvalidNode && !Tree.IsNull(ownUnit) && Tree.GetKind(ownUnit) != EDataNodeKind::Scalar)
			{
				(void)Tree.FinishSubtree(ownUnit, base);
			}
			else if (const HDataNode inherited = FindPath(effective.GetRoot(), unitSegments);
				inherited.IsValid() && !inherited.IsNull())
			{
				base = CopySubtree(inherited);
			}
			const bool bStruct = KindOf(unitType) == EKind::Struct;
			// What the whole value takes the fields it leaves out from: a keyed entry's or an optional's from its element type.
			const HDataNode defaults =
				bStruct ? FindWholeValueDefaults(objectType, JoinPath(unitSegments)) : HDataNode();
			if (base.IsEmpty() || !(base.GetRoot().IsMap() || base.GetRoot().IsSequence()))
			{
				base = MakeEmpty(KindOf(unitType) == EKind::Array);
			}
			if (bStruct && defaults.IsValid())
			{
				const HDataNode layers[] = { defaults, base.GetRoot() };
				base = reflect::MergeLayers(SkipOptionals(unitType), layers);
			}
			CDataTreeEdit unit(base);
			const CDataTree defaultValue = edit.Op == EReflectedEditOp::AddKey && edit.Value.IsEmpty()
				? MakeDefaultEditValue(steps.back().Type)
				: CDataTree();
			const HDataNode value = edit.Value.IsEmpty() ? defaultValue.GetRoot() : edit.Value.GetRoot();
			if (!ApplyInsideUnit(
				unit, std::span<const FStringView>(segments).subspan(unitRoot),
				std::span<const SStep>(steps).subspan(unitRoot), edit, value, OutError))
			{
				restore();
				return std::nullopt;
			}
			CDataTree changed = unit.Finish();
			if (bStruct && defaults.IsValid())
			{
				changed = reflect::MakeOverrides(SkipOptionals(unitType), defaults, changed.GetRoot());
				if (changed.IsEmpty() || !changed.GetRoot().IsMap())
				{
					changed = MakeEmpty(false);   // every field its C++ default: still a value of its own, replacing the layers'
				}
				// What the source wrote there that is no field - a `$`-key ([G7]: a nested `$version`, a `$note`), an unknown
				// key - stays as it was, in its order: the merge and the overrides speak only of fields.
				if (ownUnit != InvalidNode && Tree.GetKind(ownUnit) == EDataNodeKind::Map)
				{
					CDataTreeEdit kept(changed);
					for (uint32 i = 0u; i < Tree.GetCount(ownUnit); ++i)
					{
						const FStringView key = Tree.GetKey(ownUnit, i);
						const bool bField = !key.StartsWith('$')
							&& reflect::FindSerializedField(Types(), SkipOptionals(unitType), key) != nullptr;
						if (!bField && kept.FindChild(kept.GetRoot(), key) == InvalidNode)
						{
							CDataTree keptValue;
							(void)Tree.FinishSubtree(Tree.GetValue(ownUnit, i), keptValue);
							(void)kept.SetSubtree(kept.GetRoot(), key, keptValue.GetRoot());
						}
					}
					changed = kept.Finish();
				}
			}
			const uint32 parent = EnsureMaps(Tree, object, unitSegments.first(unitRoot - 1u));
			bOk = Tree.SetSubtree(parent, unitSegments.back(), changed.GetRoot()) != InvalidNode;
		}
		else
		{
			// At the unit root, under own keys that merge per field or per key.
			const std::span<const FStringView> parentSegments =
				std::span<const FStringView>(segments).first(segments.size() - 1u);
			const FStringView last = segments.back();
			switch (edit.Op)
			{
				case EReflectedEditOp::Set:
					bOk = Tree.SetSubtree(EnsureMaps(Tree, object, parentSegments), last, edit.Value.GetRoot())
						!= InvalidNode;
					break;
				case EReflectedEditOp::AddKey:
				case EReflectedEditOp::RemoveKey:
				{
					const EKind container =
						parentSegments.empty() ? EKind::Struct : KindOf(steps[parentSegments.size() - 1u].Type);
					if (container != EKind::Array && container != EKind::StringMap)
					{
						restore();
						(void)Fail(OutError, FString::Format("'{}' is no entry of a keyed list or a map", canonical));
						return std::nullopt;
					}
					const CDataTree effective = reflect::MergeLayers(objectType, GetLayers(Command.Target));
					const HDataNode present = FindPath(effective.GetRoot(), segments);
					if (edit.Op == EReflectedEditOp::AddKey)
					{
						if (last.IsEmpty() || last.Contains('.')
							|| (last.StartsWith('$') && !reflect::IsDollarIdKey(last)))
						{
							restore();
							(void)Fail(OutError, FString::Format("'{}' cannot be a key", last));
							return std::nullopt;
						}
						if (present.IsValid() && !present.IsNull())
						{
							restore();
							(void)Fail(OutError, FString::Format("'{}' is there already", last));
							return std::nullopt;
						}
						const CDataTree defaultValue =
							edit.Value.IsEmpty() ? MakeDefaultEditValue(steps.back().Type) : CDataTree();
						const HDataNode value = edit.Value.IsEmpty() ? defaultValue.GetRoot() : edit.Value.GetRoot();
						bOk = Tree.SetSubtree(EnsureMaps(Tree, object, parentSegments), last, value) != InvalidNode;
						break;
					}
					if (!present.IsValid() || present.IsNull())
					{
						restore();
						(void)Fail(OutError, FString::Format("'{}' has no entry '{}'", JoinPath(parentSegments), last));
						return std::nullopt;
					}
					// Inherited from a layer below (a table's `Defaults:`, the C++ default): a tombstone; only own: deleted.
					std::vector<HDataNode> lower = GetLayers(Command.Target);
					lower.pop_back();
					const CDataTree below = reflect::MergeLayers(objectType, lower);
					const HDataNode inherited = FindPath(below.GetRoot(), segments);
					const uint32 parent = EnsureMaps(Tree, object, parentSegments);
					bOk = inherited.IsValid() && !inherited.IsNull()
						? Tree.SetNull(parent, last) != InvalidNode
						: Tree.Remove(parent, last);
					break;
				}
				case EReflectedEditOp::MoveItem:
				case EReflectedEditOp::Reset:
					restore();
					(void)Fail(OutError, FString::Format("'{}' is no item of a list", canonical));
					return std::nullopt;
			}
		}
	}
	if (!bOk)
	{
		restore();
		if (OutError != nullptr && OutError->IsEmpty())
		{
			*OutError = FString::Format("{} did not apply", DescribeAssetCommand(Command));
		}
		return std::nullopt;
	}
	return inverse;
}

bool CDataDocument::Execute (const SAssetCommand& Command, FString* OutError)
{
	std::optional<SAssetCommand> inverse = Apply(Command, OutError);
	if (!inverse.has_value())
	{
		return false;
	}
	UndoStack.push_back(std::move(*inverse));
	if (UndoStack.size() > MaxUndo)
	{
		UndoStack.erase(UndoStack.begin());
	}
	RedoStack.clear();
	return true;
}

bool CDataDocument::Undo (FString* OutError)
{
	if (UndoStack.empty())
	{
		return Fail(OutError, "nothing to undo");
	}
	std::optional<SAssetCommand> inverse = Apply(UndoStack.back(), OutError);
	if (!inverse.has_value())
	{
		return false;
	}
	UndoStack.pop_back();
	RedoStack.push_back(std::move(*inverse));
	return true;
}

bool CDataDocument::Redo (FString* OutError)
{
	if (RedoStack.empty())
	{
		return Fail(OutError, "nothing to redo");
	}
	std::optional<SAssetCommand> inverse = Apply(RedoStack.back(), OutError);
	if (!inverse.has_value())
	{
		return false;
	}
	RedoStack.pop_back();
	UndoStack.push_back(std::move(*inverse));
	return true;
}

bool CDataDocument::BeginSave (DocumentSave_D& Out, FString* OutError)
{
	if (bReadOnly)
	{
		return Fail(OutError, FString::Format("read-only: {}", ReadOnlyReason));
	}
	DocumentSave_D save;
	save.Revision = Revision;
	SDiagnostic error;
	if (!Emit(save.Text, &error))
	{
		return Fail(OutError, FString::Format("it cannot be written: {}", error.Message));
	}
	if (!FitsOpJournalFrame(MakeSaveOp(MountPath, save, DiskHash).Steps.front()))
	{
		return Fail(OutError, "it is too large to be written in one journalled step");
	}
	SavesUnderWay.push_back(save.Revision);
	Out = std::move(save);
	return true;
}

void CDataDocument::EndSave (const DocumentSave_D& Save, bool bWritten)
{
	if (const auto begun = std::ranges::find(SavesUnderWay, Save.Revision); begun != SavesUnderWay.end())
	{
		SavesUnderWay.erase(begun);
	}
	if (!bWritten || Save.Revision < ReadRevision)
	{
		return;
	}
	DiskHash = hash::HashContent(Save.Text.View().AsBytes());
	SavedText = Save.Text;
	FString text;
	bDirty = Revision != Save.Revision && (!Emit(text) || text != SavedText);
}

void CDataDocument::FollowFile (FStringView NewMountPath)
{
	MountPath = FString(NewMountPath);
}

bool CDataDocument::Revert (FString* OutError)
{
	SDiagnostic problem;
	const bool bWasCheckedOut = bCheckedOut;
	const bool bWasReadOnly = bReadOnly;
	const FString wasReason = ReadOnlyReason;
	if (!Load(&problem))
	{
		bReadOnly = bWasReadOnly;
		ReadOnlyReason = wasReason;
		return Fail(OutError, problem.Message);
	}
	bCheckedOut = bWasCheckedOut;
	UndoStack.clear();
	RedoStack.clear();
	return true;
}
}
