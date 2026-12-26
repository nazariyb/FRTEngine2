#include "Assets/Meta/DocumentWriters.h"

#include <algorithm>
#include <map>
#include <set>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/LifecycleTypes.h"
#include "Assets/Meta/MetaVerbs.h"
#include "Assets/RecordFrames.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Registry/TypeNames.h"
#include "Platform/FileSystem.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/DocumentHeader.h"
#include "Reflect/DocumentIO.h"
#include "Reflect/TypeRegistry.h"
#include "Reflect/Upgrade.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
using reflect::CDataTreeEdit;
using reflect::CTypeRegistry;
using reflect::EKind;
using reflect::STypeInfo;
using reflect::TypeId;
using unicode::ToDisplayText;

// At most this many bytes of rewrites in one resave op, beside MaxResaveSteps: the op's steps are held in memory and
// journalled before the first write.
constexpr uint64 MaxResaveOpBytes = 64ull * 1024u * 1024u;

constexpr FStringLiteral AssetKey = "$asset";
constexpr FStringLiteral PathKey = "path";

[[nodiscard]] SDiagnostic MakeProblem (
	const CMountTable* Mounts,
	ESeverity Severity,
	uint32 Code,
	FStringView Subject,
	FString Message)
{
	SDiagnostic problem;
	problem.Severity = Severity;
	problem.Code = Code;
	problem.Subject = FString(Subject);
	problem.Message = std::move(Message);
	FStringView mountName;
	FStringView relative;
	if (Mounts != nullptr && SplitMountPath(Subject, mountName, relative))
	{
		if (const SMount* mount = Mounts->Find(mountName); mount != nullptr)
		{
			problem.File = mount->GetSourceFile(relative);
		}
	}
	return problem;
}

[[nodiscard]] const STypeInfo* GetBound (TypeId Type) noexcept
{
	const STypeInfo* info = CTypeRegistry::Get().Get(Type);
	return info != nullptr && info->bBound && !info->bRefused && info->bFinalized ? info : nullptr;
}

[[nodiscard]] FStringView GetRootText (reflect::HDataNode Root, FStringView Key) noexcept
{
	const reflect::HDataNode node = Root.FindChild(Key);
	return node.IsScalar() && !node.IsNull() ? node.GetText() : FStringView();
}

// The field Key of Info or of a base (serialized fields only), null when it has none.
[[nodiscard]] const reflect::SFieldInfo* FindSerializedField (const STypeInfo* Info, FStringView Key) noexcept
{
	const CTypeRegistry& types = CTypeRegistry::Get();
	for (uint32 depth = 0u; Info != nullptr && depth < 64u; ++depth)
	{
		for (const reflect::SFieldInfo& field : Info->Fields)
		{
			if ((field.Flags & reflect::EFieldFlags::Transient) == reflect::EFieldFlags::None && field.Name == Key)
			{
				return &field;
			}
		}
		Info = Info->Base != reflect::InvalidTypeId ? types.Get(Info->Base) : nullptr;
	}
	return nullptr;
}

// Type is Base or derives from it.
[[nodiscard]] bool IsOrDerives (TypeId Type, TypeId Base) noexcept
{
	const CTypeRegistry& types = CTypeRegistry::Get();
	for (uint32 depth = 0u; Type != reflect::InvalidTypeId && depth < 64u; ++depth)
	{
		if (Type == Base)
		{
			return true;
		}
		const STypeInfo* info = types.Get(Type);
		Type = info != nullptr ? info->Base : reflect::InvalidTypeId;
	}
	return false;
}


/**
 * --drop-unknown over one document: every object of a struct type the document holds is visited through its descriptors
 * (fields of nested structs, array items and keyed-array values, string-map values, optionals), and an object of one of
 * the drop types (or a type derived from it) loses the asked-for keys its own type has no field for.
 */
class CUnknownDropper
{
public:
	CUnknownDropper (CDataTreeEdit& InTree, std::span<const SDropUnknownField> InDrops)
		: Tree(InTree)
		, Drops(InDrops)
	{}

	void Object (uint32 Node, TypeId Type, uint32 Depth = 0u)
	{
		const STypeInfo* info = GetBound(Type);
		if (info == nullptr || info->Kind != EKind::Struct || Tree.GetKind(Node) != reflect::EDataNodeKind::Map
			|| Depth > 64u)
		{
			return;
		}
		for (const SDropUnknownField& drop : Drops)
		{
			if (IsOrDerives(Type, drop.Type) && FindSerializedField(info, drop.Field) == nullptr
				&& Tree.Remove(Node, drop.Field))
			{
				++Dropped;
			}
		}
		for (uint32 i = 0u; i < Tree.GetCount(Node); ++i)
		{
			const FStringView key = Tree.GetKey(Node, i);
			if (const reflect::SFieldInfo* field = FindSerializedField(info, key); field != nullptr)
			{
				Value(Tree.GetValue(Node, i), field->Type, Depth + 1u);
			}
		}
	}

	uint32 Dropped = 0u;

private:
	void Value (uint32 Node, TypeId Type, uint32 Depth)
	{
		const STypeInfo* info = GetBound(Type);
		if (info == nullptr || Depth > 64u)
		{
			return;
		}
		switch (info->Kind)
		{
			case EKind::Struct: Object(Node, Type, Depth); return;
			case EKind::Optional: Value(Node, info->Element, Depth + 1u); return;
			case EKind::Array:
			case EKind::StringMap:
			{
				// An array's items, a keyed array's or a string map's values.
				const reflect::EDataNodeKind kind = Tree.GetKind(Node);
				if (kind == reflect::EDataNodeKind::Sequence || kind == reflect::EDataNodeKind::Map)
				{
					for (uint32 i = 0u; i < Tree.GetCount(Node); ++i)
					{
						Value(Tree.GetValue(Node, i), info->Element, Depth + 1u);
					}
				}
				return;
			}
			default: return;
		}
	}

	CDataTreeEdit& Tree;
	std::span<const SDropUnknownField> Drops;
};


// A document's objects for CUnknownDropper: a data asset's root, or a table's Defaults and rows.
uint32 DropUnknownKeys (CDataTreeEdit& Tree, TypeId Type, std::span<const SDropUnknownField> Drops)
{
	if (Drops.empty() || Tree.IsEmpty())
	{
		return 0u;
	}
	CUnknownDropper dropper(Tree, Drops);
	const uint32 root = Tree.GetRoot();
	if (Type == reflect::core_types::Get().DataTable)
	{
		const uint32 rowTypeNode = Tree.FindChild(root, "$rowType");
		const TypeId rowType = rowTypeNode != CDataTreeEdit::InvalidNode
			? FindBoundDocumentType(Tree.GetText(rowTypeNode))
			: reflect::InvalidTypeId;
		if (rowType == reflect::InvalidTypeId)
		{
			return 0u;
		}
		if (const uint32 defaults = Tree.FindChild(root, "Defaults"); defaults != CDataTreeEdit::InvalidNode)
		{
			dropper.Object(defaults, rowType);
		}
		if (const uint32 rows = Tree.FindChild(root, "Rows");
			rows != CDataTreeEdit::InvalidNode && Tree.GetKind(rows) == reflect::EDataNodeKind::Map)
		{
			for (uint32 i = 0u; i < Tree.GetCount(rows); ++i)
			{
				dropper.Object(Tree.GetValue(rows, i), rowType);
			}
		}
		return dropper.Dropped;
	}
	// No drop names a `$`-key (ParseDropUnknownFields refuses one), so a root's `$type`, `$version` and a row's `$id` stay.
	dropper.Object(root, Type);
	return dropper.Dropped;
}

[[nodiscard]] SAssetOpStep MakeRewrite (FStringView MountPath, FStringView Text, const hash::SContentHash& Prior)
{
	SAssetOpStep step;
	step.Kind = EAssetOpStep::WriteFile;
	step.Path = FString(MountPath);
	step.Bytes.assign(Text.AsBytes().begin(), Text.AsBytes().end());
	step.Prior = EAssetOpPrior::Holds;
	step.PriorHash = Prior;
	return step;
}

// Why Step cannot be one step of a journalled op (FitsOpJournalFrame): the writer refuses a whole op that holds it.
[[nodiscard]] FString DescribeTooLarge (FStringView MountPath, const SAssetOpStep& Step)
{
	return FString::Format(
		"{} would be {} MiB rewritten, past the {} MiB the operation journal holds in one step",
		ToDisplayText(MountPath), (Step.Bytes.size() + (1u << 20u) - 1u) >> 20u, record_frames::MaxPayloadBytes >> 20u);
}

// What a parse or emit refusal says, positioned at the document.
[[nodiscard]] SDiagnostic MakeReadProblem (
	const CMountTable& Mounts,
	FStringView MountPath,
	const SDiagnostic& Error,
	FStringView What)
{
	SDiagnostic problem = MakeProblem(
		&Mounts, ESeverity::Error, 0u, MountPath,
		FString::Format("{} {}: {}", What, ToDisplayText(MountPath), Error.Message));
	problem.Line = Error.Line;
	problem.Column = Error.Column;
	return problem;
}

// A file's bytes from one unchanged version of it; nullopt when it cannot be read or changed meanwhile.
[[nodiscard]] std::optional<FString> ReadStableBytes (const CMountTable& Mounts, FStringView MountPath)
{
	const std::optional<std::filesystem::path> path = Mounts.FromMountPath(MountPath);
	if (!path.has_value())
	{
		return std::nullopt;
	}
	FString bytes;
	const platform::EStableRead read = platform::ReadFileChunksStable(*path, [&bytes] (std::span<const uint8> Chunk)
	{
		bytes += FStringView(reinterpret_cast<const char*>(Chunk.data()), static_cast<uint32>(Chunk.size()));
	});
	return read == platform::EStableRead::Stable ? std::optional<FString>(std::move(bytes)) : std::nullopt;
}

// ReadDocumentForWrite's parse of bytes already read.
bool ParseDocumentBytes (
	const CMountTable& Mounts,
	FStringView MountPath,
	FString&& Bytes,
	SDocumentRead& Out,
	SDiagnostic* OutProblem);

[[nodiscard]] FString FormatPin (uint64 Pin)
{
	return FString::Format("${:016x}", Pin);
}

// The documents of the records `is:redirected` lists, in assets and in rows (a row's is its table's file).
std::set<FString> CollectRedirected (const CRegistryView& View)
{
	std::set<FString> files;
	for (const ERecordScope scope : { ERecordScope::Assets, ERecordScope::Rows })
	{
		std::optional<SAssetQuery> query = SAssetQuery::Parse("is:redirected");
		SCompiledQuery compiled;
		if (!query.has_value() || !View.Compile(query->Scope(scope), compiled))
		{
			continue;
		}
		std::vector<SRecordId> records;
		(void)View.Run(compiled, records);
		for (const SRecordId record : records)
		{
			SAssetData data;
			if (View.GetRecord(record, data))
			{
				const FStringView path = data.MountPath.View();
				const uint32 hash = path.Find('#');
				files.insert(FString(hash == FStringView::NotFound ? path : path.Left(hash)));
			}
		}
	}
	return files;
}
}


bool IsDocumentPath (FStringView MountPath) noexcept
{
	const FStringView leaf = GetMountPathLeaf(MountPath);
	return leaf.Len() > 4u && leaf.EndsWith<ESearchCase::IgnoreCase>(".frt");
}

TypeId FindBoundDocumentType (FStringView Name) noexcept
{
	const STypeInfo* info = FindBoundType(Name);
	return info != nullptr ? info->Id : reflect::InvalidTypeId;
}

TypeId ResolveDocumentTypeName (FStringView Name, FString& OutError)
{
	const STypeNameResolution found = ResolveTypeName(
		Name, [] (const STypeInfo& Info) { return Info.Kind == EKind::Struct && !Info.Name.StartsWith('$'); });
	if (found.Type != reflect::InvalidTypeId)
	{
		return found.Type;
	}
	if (found.Candidates.empty())
	{
		OutError = FString::Format(
			"no reflected type '{}' is registered (FRT.bat assets types lists them; a game type needs its module built)",
			Name);
		return reflect::InvalidTypeId;
	}
	FString names;
	for (const FStringView candidate : found.Candidates)
	{
		names += names.IsEmpty() ? "" : ", ";
		names += candidate;
	}
	OutError = FString::Format("'{}' names more than one type: {} (write the full name)", Name, names);
	return reflect::InvalidTypeId;
}

bool IsNewerDocument (TypeId Type, reflect::HDataNode Root) noexcept
{
	if (!Root.IsMap())
	{
		return false;
	}
	FStringView key = "$version";
	const STypeInfo* info = GetBound(Type);
	if (Type == reflect::core_types::Get().DataTable)
	{
		key = "$rowVersion";
		info = GetBound(FindBoundDocumentType(GetRootText(Root, "$rowType")));
	}
	if (info == nullptr)
	{
		return false;
	}
	const reflect::HDataNode version = Root.FindChild(key);
	if (!version.IsScalar() || version.IsNull())
	{
		return false;
	}
	const std::optional<int64> value = version.AsInt64();
	return value.has_value() && *value > static_cast<int64>(info->Version);
}

bool ReadDocumentForWrite (
	const CMountTable& Mounts,
	FStringView MountPath,
	SDocumentRead& Out,
	SDiagnostic* OutProblem)
{
	std::optional<FString> bytes = ReadStableBytes(Mounts, MountPath);
	if (!bytes.has_value())
	{
		if (OutProblem != nullptr)
		{
			*OutProblem = MakeProblem(
				&Mounts, ESeverity::Error, 0u, MountPath,
				FString::Format("cannot read {} (gone, or changing while read)", ToDisplayText(MountPath)));
		}
		return false;
	}
	return ParseDocumentBytes(Mounts, MountPath, std::move(*bytes), Out, OutProblem);
}


namespace
{
bool ParseDocumentBytes (
	const CMountTable& Mounts,
	FStringView MountPath,
	FString&& bytes,
	SDocumentRead& Out,
	SDiagnostic* OutProblem)
{
	const auto fail = [&] (SDiagnostic Problem)
	{
		if (OutProblem != nullptr)
		{
			*OutProblem = std::move(Problem);
		}
		return false;
	};
	SDiagnostic error;
	reflect::CDataTree tree;
	if (!reflect::ParseYaml(bytes, tree, &error))
	{
		return fail(MakeReadProblem(Mounts, MountPath, error, "cannot parse"));
	}
	if (!tree.GetRoot().IsMap())
	{
		return fail(MakeProblem(
			&Mounts, ESeverity::Error, Type001, MountPath,
			FString::Format(
				"{} is no map: a .frt document is a map whose first "
				"key is $type",
				ToDisplayText(MountPath))));
	}
	Out.Hash = hash::HashContent(bytes.View().AsBytes());
	Out.Route = RouteDocument(GetRootText(tree.GetRoot(), "$type"), GetRootText(tree.GetRoot(), "$rowType"));
	Out.Type = Out.Route.IsRouted() ? Out.Route.Type : reflect::InvalidTypeId;
	Out.Bytes = std::move(bytes);
	Out.Tree = std::move(tree);
	return true;
}
}


bool RemapDocumentGuids (CDataTreeEdit& Tree, std::span<const std::pair<SGuid, SGuid>> Map)
{
	if (Map.empty() || Tree.IsEmpty())
	{
		return false;
	}
	std::map<SGuid, SGuid> map;
	for (const auto& [from, to] : Map)
	{
		map.emplace(from, to);
	}
	bool bChanged = false;
	// Every live node: ids are never reused, and the walk edits scalars in place only.
	std::vector<uint32> stack { Tree.GetRoot() };
	while (!stack.empty())
	{
		const uint32 node = stack.back();
		stack.pop_back();
		const reflect::EDataNodeKind kind = Tree.GetKind(node);
		if (kind != reflect::EDataNodeKind::Map && kind != reflect::EDataNodeKind::Sequence)
		{
			continue;
		}
		for (uint32 i = 0u, count = Tree.GetCount(node); i < count; ++i)
		{
			const uint32 value = Tree.GetValue(node, i);
			if (kind == reflect::EDataNodeKind::Map && Tree.GetKey(node, i) == AssetKey.View()
				&& Tree.GetKind(value) == reflect::EDataNodeKind::Scalar)
			{
				const std::optional<SGuid> guid = SGuid::Parse(Tree.GetText(value));
				const auto found = guid.has_value() ? map.find(*guid) : map.end();
				if (found != map.end())
				{
					(void)Tree.SetScalarText(value, found->second.ToString(), reflect::EScalarStyle::Plain);
					bChanged = true;
				}
				continue;
			}
			stack.push_back(value);
		}
	}
	return bChanged;
}

bool RefreshReferenceHints (CDataTreeEdit& Tree, const std::map<SGuid, FString>& NewPaths)
{
	if (NewPaths.empty() || Tree.IsEmpty())
	{
		return false;
	}
	bool bChanged = false;
	std::vector<uint32> stack { Tree.GetRoot() };
	while (!stack.empty())
	{
		const uint32 node = stack.back();
		stack.pop_back();
		const reflect::EDataNodeKind kind = Tree.GetKind(node);
		if (kind != reflect::EDataNodeKind::Map && kind != reflect::EDataNodeKind::Sequence)
		{
			continue;
		}
		if (kind == reflect::EDataNodeKind::Map)
		{
			const uint32 asset = Tree.FindChild(node, AssetKey);
			const uint32 hint = Tree.FindChild(node, PathKey);
			if (asset != CDataTreeEdit::InvalidNode && hint != CDataTreeEdit::InvalidNode
				&& Tree.GetKind(asset) == reflect::EDataNodeKind::Scalar
				&& Tree.GetKind(hint) == reflect::EDataNodeKind::Scalar)
			{
				const std::optional<SGuid> guid = SGuid::Parse(Tree.GetText(asset));
				const auto found = guid.has_value() ? NewPaths.find(*guid) : NewPaths.end();
				if (found != NewPaths.end())
				{
					if (Tree.GetText(hint) != found->second.View())
					{
						(void)Tree.SetScalarText(hint, found->second, reflect::EScalarStyle::Plain);
						bChanged = true;
					}
					continue;
				}
			}
		}
		for (uint32 i = 0u, count = Tree.GetCount(node); i < count; ++i)
		{
			stack.push_back(Tree.GetValue(node, i));
		}
	}
	return bChanged;
}

std::vector<SAssetOpStep> PlanHintRefreshes (
	const CMountTable& Mounts,
	const CRegistryView& View,
	std::span<const MountId> OwnMounts,
	std::span<const SRecordId> Renamed,
	const std::map<SGuid, FString>& NewPaths,
	FStringView What,
	std::vector<SDiagnostic>& OutProblems)
{
	std::vector<FString> referrers;
	for (const SRecordId record : Renamed)
	{
		View.ForEachReferencer(record, EDepFlags {}, EDepFlags::Path, [&] (const SDependencyView& Edge)
		{
			SAssetData data;
			if (!Edge.bGuidTarget || !View.GetRecord(View.GetOwner(Edge.From), data) || !IsDocumentPath(data.MountPath))
			{
				return;
			}
			const SMount* mount = Mounts.Find(GetMountNameOf(data.MountPath));
			if (mount != nullptr && std::find(OwnMounts.begin(), OwnMounts.end(), mount->Id) != OwnMounts.end()
				&& std::find(referrers.begin(), referrers.end(), data.MountPath) == referrers.end())
			{
				referrers.push_back(std::move(data.MountPath));
			}
		});
	}
	std::sort(
		referrers.begin(), referrers.end(),
		[] (const FString& A, const FString& B) { return LessPortableThenBytes(A, B); });

	std::vector<SAssetOpStep> steps;
	for (const FString& referrer : referrers)
	{
		SDocumentRead document;
		SDiagnostic problem;
		if (!ReadDocumentForWrite(Mounts, referrer, document, &problem))
		{
			problem.Severity = ESeverity::Warning;
			problem.Message +=
				FString::Format(": its hints to the {} keep their old paths (the GUIDs still resolve)", What);
			OutProblems.push_back(std::move(problem));
			continue;
		}
		if (IsNewerDocument(document.Type, document.Tree.GetRoot()))
		{
			OutProblems.push_back(MakeProblem(
				&Mounts, ESeverity::Warning, Type005, referrer,
				FString::Format(
					"{} was written by a newer build: its hints to the {} keep their old paths",
					ToDisplayText(referrer), What)));
			continue;
		}
		CDataTreeEdit edit(document.Tree);
		if (!RefreshReferenceHints(edit, NewPaths))
		{
			continue;
		}
		reflect::CDataTree tree;
		SDiagnostic error;
		FString text;
		if (!edit.Finish(tree, &error) || !reflect::EmitDocument(tree, document.Route.Type, text, &error))
		{
			OutProblems.push_back(MakeProblem(
				&Mounts, ESeverity::Warning, 0u, referrer,
				FString::Format(
					"{} cannot be rewritten ({}): its hints to the {} keep their old paths", ToDisplayText(referrer),
					error.Message, What)));
			continue;
		}
		SAssetOpStep step = MakeRewrite(referrer, text, document.Hash);
		if (!FitsOpJournalFrame(step))
		{
			// In the op it would make the writer refuse every Move too, on every run.
			OutProblems.push_back(MakeProblem(
				&Mounts, ESeverity::Warning, 0u, referrer,
				DescribeTooLarge(referrer, step)
					+ FString::Format(": its hints to the {} keep their old paths (the GUIDs still resolve)", What)));
			continue;
		}
		steps.push_back(std::move(step));
	}
	return steps;
}

bool PlanDocumentGuidRemap (
	const CMountTable& Mounts,
	FStringView MountPath,
	std::span<const std::pair<SGuid, SGuid>> Map,
	std::optional<SAssetOpStep>& OutStep,
	std::vector<SDiagnostic>& OutProblems)
{
	OutStep.reset();
	SDocumentRead document;
	SDiagnostic problem;
	if (!ReadDocumentForWrite(Mounts, MountPath, document, &problem))
	{
		problem.Message += ": its references to the other copies keep their old GUIDs";
		OutProblems.push_back(std::move(problem));
		return false;
	}
	if (IsNewerDocument(document.Type, document.Tree.GetRoot()))
	{
		OutProblems.push_back(MakeProblem(
			&Mounts, ESeverity::Warning, Type005, MountPath,
			FString::Format(
				"{} was written by a newer build: "
				"it is not rewritten, so its references to the other copies keep their old GUIDs",
				ToDisplayText(MountPath))));
		return false;
	}
	CDataTreeEdit edit(document.Tree);
	if (!RemapDocumentGuids(edit, Map))
	{
		return true;
	}
	SDiagnostic error;
	reflect::CDataTree tree;
	FString text;
	// Route.Type: the document's type, or frt.DataTable for a table whose $rowType failed; InvalidTypeId (no descriptors,
	// every other byte as read) for a `$type` the importer reports as TYPE001, never the descriptors of a type it names.
	if (!edit.Finish(tree, &error) || !reflect::EmitDocument(tree, document.Route.Type, text, &error))
	{
		OutProblems.push_back(MakeReadProblem(Mounts, MountPath, error, "cannot rewrite"));
		return false;
	}
	SAssetOpStep step = MakeRewrite(MountPath, text, document.Hash);
	if (!FitsOpJournalFrame(step))
	{
		// In the op, it would make the writer refuse every meta of the batch too.
		OutProblems.push_back(MakeProblem(
			&Mounts, ESeverity::Warning, 0u, MountPath,
			DescribeTooLarge(MountPath, step)
				+ ": it is not rewritten, so its references to the other copies keep their old GUIDs"));
		return false;
	}
	OutStep = std::move(step);
	return true;
}

bool PlanRowPins (
	const CAssetWriter& Writer,
	FStringView Table,
	std::span<const SRowPin> Pins,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems,
	std::vector<bool>* OutPinned)
{
	OutOp = SAssetOp {};
	OutOp.Id = SGuid::NewRandom();
	OutOp.Verb = "pin-row";
	if (OutPinned != nullptr)
	{
		OutPinned->assign(Pins.size(), false);
	}
	const CMountTable* mounts = Writer.GetMounts();
	const auto refuse = [&] (uint32 Code, ESeverity Severity, FString Message)
	{
		OutProblems.push_back(MakeProblem(mounts, Severity, Code, Table, std::move(Message)));
		return false;
	};
	if (mounts == nullptr || !IsDocumentPath(Table) || Writer.FindProvider(Table) == nullptr || Pins.empty())
	{
		return refuse(
			0u, ESeverity::Error,
			FString::Format("cannot pin a row of {} here: not a .frt table this process writes", ToDisplayText(Table)));
	}
	SDocumentRead document;
	SDiagnostic problem;
	if (!ReadDocumentForWrite(*mounts, Table, document, &problem))
	{
		OutProblems.push_back(std::move(problem));
		return false;
	}
	if (document.Route.Type != reflect::core_types::Get().DataTable)
	{
		return refuse(
			0u, ESeverity::Error, FString::Format("{} is no data table: no row to pin", ToDisplayText(Table)));
	}
	const TypeId tableType = reflect::core_types::Get().DataTable;
	if (IsNewerDocument(tableType, document.Tree.GetRoot()))
	{
		return refuse(
			Type005, ESeverity::Warning,
			FString::Format("{} was written by a newer build: it is not rewritten here", ToDisplayText(Table)));
	}
	CDataTreeEdit edit(document.Tree);
	const uint32 rows = edit.FindChild(edit.GetRoot(), "Rows");
	std::vector<bool> pinned(Pins.size(), false);
	for (size_t i = 0u; i < Pins.size(); ++i)
	{
		const FStringView key = Pins[i].Row;
		const uint32 row = rows != CDataTreeEdit::InvalidNode && !key.IsEmpty()
			? edit.FindChild(rows, key)
			: CDataTreeEdit::InvalidNode;
		if (row == CDataTreeEdit::InvalidNode)
		{
			(void)refuse(
				0u, ESeverity::Error,
				FString::Format("{} has no row '{}' any more: nothing pinned", ToDisplayText(Table), key));
			continue;
		}
		uint32 target = row;
		if (edit.IsNull(row))
		{
			target = edit.SetMap(rows, key);
		}
		else if (edit.GetKind(row) != reflect::EDataNodeKind::Map)
		{
			(void)refuse(
				0u, ESeverity::Error,
				FString::Format("{}: row '{}' is no map: nothing pinned", ToDisplayText(Table), key));
			continue;
		}
		else if (edit.FindChild(row, "$id") != CDataTreeEdit::InvalidNode)
		{
			(void)refuse(
				0u, ESeverity::Error,
				FString::Format("{}: row '{}' has a $id already: nothing pinned", ToDisplayText(Table), key));
			continue;
		}
		(void)edit.SetScalar(target, "$id", FormatPin(Pins[i].Pin), reflect::EScalarStyle::Plain);
		pinned[i] = true;
	}
	if (std::find(pinned.begin(), pinned.end(), true) == pinned.end())
	{
		return false;
	}
	SDiagnostic error;
	reflect::CDataTree tree;
	FString text;
	if (!edit.Finish(tree, &error) || !reflect::EmitDocument(tree, tableType, text, &error))
	{
		OutProblems.push_back(MakeReadProblem(*mounts, Table, error, "cannot rewrite"));
		return false;
	}
	SAssetOpStep step = MakeRewrite(Table, text, document.Hash);
	if (!FitsOpJournalFrame(step))
	{
		return refuse(0u, ESeverity::Error, DescribeTooLarge(Table, step) + ": nothing pinned");
	}
	OutOp.Steps.push_back(std::move(step));
	if (OutPinned != nullptr)
	{
		*OutPinned = std::move(pinned);
	}
	return true;
}

bool PlanRowPin (
	const CAssetWriter& Writer,
	FStringView Table,
	FStringView Row,
	uint64 Pin,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems)
{
	const SRowPin pin { FString(Row), Pin };
	return PlanRowPins(Writer, Table, std::span<const SRowPin>(&pin, 1u), OutOp, OutProblems);
}

std::vector<SLifecycleAction> CollectRowPinFixIts (
	const CRegistryView& View,
	const CAssetRepairs& Repairs,
	std::optional<std::span<const FString>> Paths)
{
	std::vector<SLifecycleAction> pins;
	if (Paths.has_value() && Paths->empty())
	{
		return pins;   // a limited run that names nothing (`validate --staged --fix` with nothing staged)
	}
	View.ForEachProblem([&] (FStringView Subject, EProblemSource Source, const SDiagnostic& Problem)
	{
		if (Source != EProblemSource::Registry || Problem.Code != Ref002)
		{
			return;
		}
		SDiagnostic problem = Problem;
		problem.Subject = Problem.Subject.IsEmpty() ? FString(Subject) : Problem.Subject;
		if (Paths.has_value()
			&& std::none_of(
				Paths->begin(), Paths->end(),
				[&] (const FString& Path) { return IsMountPathAtOrBelow(problem.Subject, Path, true); }))
		{
			return;
		}
		for (SLifecycleAction& action : Repairs.GetFixIts(problem))
		{
			const bool bKnown = action.Kind != ELifecycleAction::PinRow
				|| std::any_of(pins.begin(), pins.end(), [&] (const SLifecycleAction& Known)
			{
				return Known.Path == action.Path && Known.Row == action.Row && Known.Pin == action.Pin;
			});
			if (!bKnown)
			{
				pins.push_back(std::move(action));
			}
		}
	});
	return pins;
}

bool ParseDropUnknownFields (FStringView Text, std::vector<SDropUnknownField>& Out, FString& OutError)
{
	for (const FStringView part : Text.Split(','))
	{
		const FStringView entry = part.TrimStartAndEnd();
		if (entry.IsEmpty())
		{
			continue;
		}
		const uint32 dot = entry.FindLast('.');
		if (dot == FStringView::NotFound || dot == 0u || dot + 1u >= entry.Len())
		{
			OutError = FString::Format("'{}' is not Type.Field (--drop-unknown=Game.Weapon.OldField)", entry);
			return false;
		}
		SDropUnknownField drop;
		drop.Field = FString(entry.RightChop(dot + 1u));
		if (drop.Field.View().StartsWith('$'))
		{
			OutError = FString::Format(
				"'{}' names a $-key: $-keys ($id, $note, ...) are the document's own, not unknown fields, and --drop-unknown "
				"never removes one",
				entry);
			return false;
		}
		drop.Type = ResolveDocumentTypeName(entry.Left(dot), OutError);
		if (drop.Type == reflect::InvalidTypeId)
		{
			return false;
		}
		const STypeInfo* info = GetBound(drop.Type);
		if (info == nullptr || info->Kind != EKind::Struct)
		{
			OutError = FString::Format("'{}' is no struct type: it has no fields", entry.Left(dot));
			return false;
		}
		if (FindSerializedField(info, drop.Field) != nullptr)
		{
			OutError = FString::Format(
				"{} is a field of {}, not an unknown key: --drop-unknown removes only keys the type no longer has",
				drop.Field, info->Name);
			return false;
		}
		Out.push_back(std::move(drop));
	}
	if (Out.empty())
	{
		OutError = "names no Type.Field";
		return false;
	}
	return true;
}

std::vector<SAssetOp> PlanResaveDocuments (
	const CAssetWriter& Writer,
	const CRegistryView& View,
	std::span<const MountId> Mounts,
	const SResaveDocumentsOptions& Options,
	SResaveDocumentsResult& Out)
{
	// Each rewrite's bytes live once, in its step, from the emit to the op.
	std::vector<SAssetOpStep> steps;
	const CMountTable* mounts = Writer.GetMounts();
	if (mounts == nullptr)
	{
		return {};
	}
	const TypeId dataTable = reflect::core_types::Get().DataTable;
	const std::set<FString> redirected =
		Options.Selection == EResaveSelection::Redirected ? CollectRedirected(View) : std::set<FString> {};
	const auto skip = [&] (ESeverity Severity, uint32 Code, FStringView Path, FString Message)
	{
		Out.Skipped.push_back(MakeProblem(mounts, Severity, Code, Path, std::move(Message)));
	};

	View.ForEachFile([&] (uint32 Row)
	{
		SFileData file;
		// An asset only: a `.frt` the rules exclude (a type the scope's Types filter leaves out included) is no asset, and
		// the person excluded it on purpose.
		if (!View.GetFile(Row, file) || file.Class != EFileClass::Asset
			|| std::find(Mounts.begin(), Mounts.end(), file.Mount) == Mounts.end()
			|| Writer.FindProvider(file.MountPath) == nullptr)
		{
			return;
		}
		const bool bDocument = IsDocumentPath(file.MountPath);
		if (Options.Selection == EResaveSelection::Redirected)
		{
			if (!redirected.contains(FString(file.MountPath)))
			{
				return;
			}
			if (!bDocument)
			{
				skip(
					ESeverity::Info, 0u, file.MountPath,
					FString::Format(
						"{} is listed by is:redirected but is no .frt document: rename what it "
						"reads through a former name by hand (a CSV table's column, for one)",
						ToDisplayText(file.MountPath)));
				return;
			}
		}
		else if (!bDocument)
		{
			return;
		}
		else if (SAssetData record;
			file.Record.IsValid() && View.GetRecord(file.Record, record) && record.Type != Options.Type
			&& record.Type != dataTable && GetBound(record.Type) != nullptr)
		{
			return;   // the registry read it as another bound type: not read again (a table's row type needs its header)
		}

		SDocumentRead document;
		SDiagnostic problem;
		std::optional<FString> bytes = ReadStableBytes(*mounts, file.MountPath);
		if (bytes.has_value() && Options.Selection == EResaveSelection::Type)
		{
			// The header decides most files without a parse (decision 3); one it cannot read is parsed. So is a table whose
			// header holds no $rowType: the header ends at the first field, so a $rowType written after one (the
			// non-canonical file resave exists to fix) is not seen there (DocumentHeader.h), and only the parse can say "not
			// this type".
			const reflect::SDocumentHeader header = reflect::ScanDocumentHeader(*bytes);
			if (header.bTypeFirst && header.bComplete)
			{
				const TypeId type = FindBoundDocumentType(header.Type);
				const bool bOfType = type == Options.Type
					|| (type == dataTable && FindBoundDocumentType(header.RowType) == Options.Type);
				const bool bRowTypeUnseen = type == dataTable && header.RowType.IsEmpty();
				if (!bOfType && !bRowTypeUnseen)
				{
					return;
				}
			}
		}
		if (!bytes.has_value())
		{
			problem = MakeProblem(
				mounts, ESeverity::Error, 0u, file.MountPath,
				FString::Format("cannot read {} (gone, or changing while read)", ToDisplayText(file.MountPath)));
		}
		if (!bytes.has_value() || !ParseDocumentBytes(*mounts, file.MountPath, std::move(*bytes), document, &problem))
		{
			problem.Severity = ESeverity::Warning;
			problem.Message += ": left as it is";
			Out.Skipped.push_back(std::move(problem));
			return;
		}
		const reflect::HDataNode root = document.Tree.GetRoot();
		if (Options.Selection == EResaveSelection::Type)
		{
			// Selected by the names it writes (a document the importer does not route is listed below, never rewritten).
			const TypeId named = FindBoundDocumentType(GetRootText(root, "$type"));
			const bool bOfType = named == Options.Type
				|| (named == dataTable && FindBoundDocumentType(GetRootText(root, "$rowType")) == Options.Type);
			if (!bOfType)
			{
				return;
			}
		}
		const SDocumentRoute& route = document.Route;
		if (!route.IsRouted() && route.bUnknownName && route.Type == reflect::InvalidTypeId)
		{
			skip(
				ESeverity::Info, Type001, file.MountPath,
				FString::Format(
					"{}: $type '{}' is not registered here, so it cannot be written "
					"canonically: left as it is",
					ToDisplayText(file.MountPath), GetRootText(root, "$type")));
			return;
		}
		if (!route.IsRouted() && route.bUnknownName)
		{
			// Without its row type's descriptors a table would lose what they order and keep (`$rowVersion`, the row order),
			// and a newer build's could not be told apart.
			skip(
				ESeverity::Info, Type001, file.MountPath,
				FString::Format(
					"{}: $rowType '{}' is not registered here, so its rows cannot be "
					"written canonically: left as it is",
					ToDisplayText(file.MountPath), GetRootText(root, "$rowType")));
			return;
		}
		if (!route.IsRouted())
		{
			// What the importer reports as TYPE001 whatever loads (no `$type` or `$rowType`, a type of another role,
			// frt.Material before M7): no type's descriptors write it.
			skip(
				ESeverity::Info, Type001, file.MountPath,
				FString::Format("{}: {}: left as it is", ToDisplayText(file.MountPath), route.Problem));
			return;
		}
		CDataTreeEdit edit(document.Tree);
		reflect::SUpgradeOptions upgrade;
		upgrade.Subject = file.MountPath;
		const reflect::SUpgradeResult upgraded = reflect::RunUpgraders(document.Type, edit, upgrade);
		if (upgraded.bNewerVersion)
		{
			Out.Newer.emplace_back(file.MountPath);
			return;
		}
		if (!upgraded.bOk)
		{
			FString why;
			for (const SDiagnostic& diagnostic : upgraded.Diagnostics)
			{
				if (diagnostic.Severity == ESeverity::Error)
				{
					why = diagnostic.Message;
					break;
				}
			}
			skip(
				ESeverity::Warning, 0u, file.MountPath,
				FString::Format(
					"{}: its upgrade failed ({}): left as it is", ToDisplayText(file.MountPath),
					why.IsEmpty() ? FString("an upgrader returned false") : why));
			return;
		}
		const uint32 dropped = DropUnknownKeys(edit, document.Type, Options.DropUnknown);
		SDiagnostic error;
		reflect::CDataTree tree;
		FString text;
		if (!edit.Finish(tree, &error) || !reflect::EmitDocument(tree, document.Type, text, &error))
		{
			SDiagnostic emitProblem = MakeReadProblem(*mounts, file.MountPath, error, "cannot write");
			emitProblem.Severity = ESeverity::Warning;
			Out.Skipped.push_back(std::move(emitProblem));
			return;
		}
		if (text == document.Bytes)
		{
			++Out.Canonical;
			return;
		}
		const hash::SContentHash read = document.Hash;
		document.Bytes = FString();   // the bytes read and their tree are no longer needed
		document.Tree = reflect::CDataTree {};
		tree = reflect::CDataTree {};
		SAssetOpStep step = MakeRewrite(file.MountPath, text, read);
		text = FString();
		if (!FitsOpJournalFrame(step))
		{
			// The writer would refuse every op holding it: reported alone, and the others go on.
			Out.Problems.push_back(MakeProblem(
				mounts, ESeverity::Error, 0u, file.MountPath,
				DescribeTooLarge(file.MountPath, step) + ": left as it is (split it into smaller documents)"));
			return;
		}
		Out.Dropped += dropped;
		steps.push_back(std::move(step));
	});

	const auto byPath = [] (const auto& A, const auto& B) { return LessPortableThenBytes(A, B); };
	const auto bySubject = [&] (const SDiagnostic& A, const SDiagnostic& B) { return byPath(A.Subject, B.Subject); };
	std::sort(
		steps.begin(), steps.end(),
		[&] (const SAssetOpStep& A, const SAssetOpStep& B) { return byPath(A.Path, B.Path); });
	std::sort(Out.Newer.begin(), Out.Newer.end(), byPath);
	std::stable_sort(Out.Skipped.begin(), Out.Skipped.end(), bySubject);
	std::stable_sort(Out.Problems.begin(), Out.Problems.end(), bySubject);

	std::vector<SAssetOp> ops;
	uint64 opBytes = 0u;
	for (SAssetOpStep& step : steps)
	{
		const uint64 bytes = step.Bytes.size();
		if (ops.empty() || ops.back().Steps.size() >= MaxResaveSteps
			|| (opBytes + bytes > MaxResaveOpBytes && !ops.back().Steps.empty()))
		{
			SAssetOp& op = ops.emplace_back();
			op.Id = SGuid::NewRandom();
			op.Verb = "resave-documents";
			opBytes = 0u;
		}
		opBytes += bytes;
		Out.Rewritten.push_back(step.Path);
		ops.back().Steps.push_back(std::move(step));
	}
	return ops;
}

SResaveDocumentsResult ResaveDocuments (
	CAssetRegistry& Registry,
	std::span<const MountId> Mounts,
	const SResaveDocumentsOptions& Options)
{
	SResaveDocumentsResult out;
	CAssetRepairs* repairs = Registry.GetRepairs();
	if (repairs == nullptr)
	{
		return out;
	}
	std::vector<FString> touched;
	for (const auto& [writer, mounts] : GroupMountsByWriter(*repairs, Mounts))
	{
		SResaveDocumentsResult planned;
		std::vector<SAssetOp> ops = PlanResaveDocuments(*writer, Registry.Live(), mounts, Options, planned);
		out.Canonical += planned.Canonical;
		out.Newer.insert(out.Newer.end(), planned.Newer.begin(), planned.Newer.end());
		out.Skipped.insert(out.Skipped.end(), planned.Skipped.begin(), planned.Skipped.end());
		out.Problems.insert(out.Problems.end(), planned.Problems.begin(), planned.Problems.end());
		if (Options.bDryRun)
		{
			out.Dropped += planned.Dropped;
			out.Rewritten.insert(out.Rewritten.end(), planned.Rewritten.begin(), planned.Rewritten.end());
			continue;
		}
		SResaveRun run;
		RunResaveOps(*writer, ops, "document", run);
		if (run.bAllRan)
		{
			out.Dropped += planned.Dropped;
		}
		out.Rewritten.insert(out.Rewritten.end(), run.Rewritten.begin(), run.Rewritten.end());
		out.Problems.insert(out.Problems.end(), run.Problems.begin(), run.Problems.end());
		touched.insert(touched.end(), run.Touched.begin(), run.Touched.end());
	}
	// One order whatever the writers: by path.
	const auto byPath = [] (const auto& A, const auto& B) { return LessPortableThenBytes(A, B); };
	const auto bySubject = [&] (const SDiagnostic& A, const SDiagnostic& B) { return byPath(A.Subject, B.Subject); };
	std::sort(out.Rewritten.begin(), out.Rewritten.end(), byPath);
	std::sort(out.Newer.begin(), out.Newer.end(), byPath);
	std::stable_sort(out.Skipped.begin(), out.Skipped.end(), bySubject);
	std::stable_sort(out.Problems.begin(), out.Problems.end(), bySubject);
	if (!touched.empty())
	{
		(void)Registry.ScanPathsSynchronous(touched);
	}
	return out;
}
}
