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
#include "Assets/Meta/MetaVerbs.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryView.h"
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

[[nodiscard]] SDiagnostic MakeProblem (const CMountTable* Mounts, ESeverity Severity, uint32 Code, FStringView Subject, FString Message)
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
		if (info == nullptr || info->Kind != EKind::Struct || Tree.GetKind(Node) != reflect::EDataNodeKind::Map || Depth > 64u)
		{
			return;
		}
		for (const SDropUnknownField& drop : Drops)
		{
			if (IsOrDerives(Type, drop.Type) && FindSerializedField(info, drop.Field) == nullptr && Tree.Remove(Node, drop.Field))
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
		case EKind::Struct:
			Object(Node, Type, Depth);
			return;
		case EKind::Optional:
			Value(Node, info->Element, Depth + 1u);
			return;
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
		default:
			return;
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
		const TypeId rowType = rowTypeNode != CDataTreeEdit::InvalidNode ? FindBoundDocumentType(Tree.GetText(rowTypeNode)) : reflect::InvalidTypeId;
		if (rowType == reflect::InvalidTypeId)
		{
			return 0u;
		}
		if (const uint32 defaults = Tree.FindChild(root, "Defaults"); defaults != CDataTreeEdit::InvalidNode)
		{
			dropper.Object(defaults, rowType);
		}
		if (const uint32 rows = Tree.FindChild(root, "Rows"); rows != CDataTreeEdit::InvalidNode && Tree.GetKind(rows) == reflect::EDataNodeKind::Map)
		{
			for (uint32 i = 0u; i < Tree.GetCount(rows); ++i)
			{
				dropper.Object(Tree.GetValue(rows, i), rowType);
			}
		}
		return dropper.Dropped;
	}
	// A data asset's root holds its `$`-keys beside its fields: never a field, so they are left alone.
	std::vector<SDropUnknownField> fields;
	for (const SDropUnknownField& drop : Drops)
	{
		if (!drop.Field.View().StartsWith('$'))
		{
			fields.push_back(drop);
		}
	}
	CUnknownDropper rootDropper(Tree, fields);
	rootDropper.Object(root, Type);
	return rootDropper.Dropped;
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

// What a parse or emit refusal says, positioned at the document.
[[nodiscard]] SDiagnostic MakeReadProblem (const CMountTable& Mounts, FStringView MountPath, const SDiagnostic& Error, FStringView What)
{
	SDiagnostic problem = MakeProblem(&Mounts, ESeverity::Error, 0u, MountPath, FString::Format("{} {}: {}", What, ToDisplayText(MountPath),
		Error.Message));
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
bool ParseDocumentBytes (const CMountTable& Mounts, FStringView MountPath, FString&& Bytes, SDocumentRead& Out, SDiagnostic* OutProblem);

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
	if (Name.IsEmpty())
	{
		return reflect::InvalidTypeId;
	}
	const reflect::STypeLookup lookup = CTypeRegistry::Get().Find(Name);
	return GetBound(lookup.Type) != nullptr ? lookup.Type : reflect::InvalidTypeId;
}

TypeId ResolveDocumentTypeName (FStringView Name, FString& OutError)
{
	if (const TypeId exact = FindBoundDocumentType(Name); exact != reflect::InvalidTypeId)
	{
		return exact;
	}
	// The short name: unique under the portable fold among bound named struct types (decision 28).
	const CTypeRegistry& types = CTypeRegistry::Get();
	const FString folded = FString(Name).FoldCase();
	std::vector<const STypeInfo*> candidates;
	for (uint32 i = 0u, count = types.GetCount(); i < count; ++i)
	{
		const STypeInfo* info = GetBound(static_cast<TypeId>(i));
		if (info == nullptr || info->Kind != EKind::Struct || info->Name.IsEmpty() || info->Name.StartsWith('$'))
		{
			continue;
		}
		const uint32 dot = info->Name.FindLast('.');
		const FStringView shortName = dot == FStringView::NotFound ? info->Name : info->Name.RightChop(dot + 1u);
		if (FString(shortName).FoldCase() == folded)
		{
			candidates.push_back(info);
		}
	}
	if (candidates.size() == 1u)
	{
		return candidates.front()->Id;
	}
	if (candidates.empty())
	{
		OutError = FString::Format("no reflected type '{}' is registered (FRT.bat assets types lists them; a game type needs its module built)",
			Name);
		return reflect::InvalidTypeId;
	}
	FString names;
	for (const STypeInfo* info : candidates)
	{
		names += names.IsEmpty() ? "" : ", ";
		names += info->Name;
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

bool ReadDocumentForWrite (const CMountTable& Mounts, FStringView MountPath, SDocumentRead& Out, SDiagnostic* OutProblem)
{
	std::optional<FString> bytes = ReadStableBytes(Mounts, MountPath);
	if (!bytes.has_value())
	{
		if (OutProblem != nullptr)
		{
			*OutProblem = MakeProblem(&Mounts, ESeverity::Error, 0u, MountPath, FString::Format("cannot read {} (gone, or changing while read)",
				ToDisplayText(MountPath)));
		}
		return false;
	}
	return ParseDocumentBytes(Mounts, MountPath, std::move(*bytes), Out, OutProblem);
}

namespace
{
bool ParseDocumentBytes (const CMountTable& Mounts, FStringView MountPath, FString&& bytes, SDocumentRead& Out, SDiagnostic* OutProblem)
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
		return fail(MakeProblem(&Mounts, ESeverity::Error, Type001, MountPath, FString::Format("{} is no map: a .frt document is a map whose first "
			"key is $type", ToDisplayText(MountPath))));
	}
	Out.Hash = hash::HashContent(bytes.View().AsBytes());
	Out.Type = FindBoundDocumentType(GetRootText(tree.GetRoot(), "$type"));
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

bool PlanDocumentGuidRemap (const CMountTable& Mounts, FStringView MountPath, std::span<const std::pair<SGuid, SGuid>> Map,
	std::optional<SAssetOpStep>& OutStep, std::vector<SDiagnostic>& OutProblems)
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
		OutProblems.push_back(MakeProblem(&Mounts, ESeverity::Warning, Type005, MountPath, FString::Format("{} was written by a newer build: "
			"it is not rewritten, so its references to the other copies keep their old GUIDs", ToDisplayText(MountPath))));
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
	if (!edit.Finish(tree, &error) || !reflect::EmitDocument(tree, document.Type, text, &error))
	{
		OutProblems.push_back(MakeReadProblem(Mounts, MountPath, error, "cannot rewrite"));
		return false;
	}
	OutStep = MakeRewrite(MountPath, text, document.Hash);
	return true;
}

bool PlanRowPin (const CAssetWriter& Writer, FStringView Table, FStringView Row, uint64 Pin, SAssetOp& OutOp, std::vector<SDiagnostic>& OutProblems)
{
	OutOp = SAssetOp {};
	OutOp.Id = SGuid::NewRandom();
	OutOp.Verb = "pin-row";
	const CMountTable* mounts = Writer.GetMounts();
	const auto refuse = [&] (uint32 Code, ESeverity Severity, FString Message)
	{
		OutProblems.push_back(MakeProblem(mounts, Severity, Code, Table, std::move(Message)));
		return false;
	};
	if (mounts == nullptr || !IsDocumentPath(Table) || Writer.FindProvider(Table) == nullptr || Row.IsEmpty())
	{
		return refuse(0u, ESeverity::Error, FString::Format("cannot pin a row of {} here: not a .frt table this process writes", ToDisplayText(Table)));
	}
	SDocumentRead document;
	SDiagnostic problem;
	if (!ReadDocumentForWrite(*mounts, Table, document, &problem))
	{
		OutProblems.push_back(std::move(problem));
		return false;
	}
	if (document.Type != reflect::core_types::Get().DataTable && GetRootText(document.Tree.GetRoot(), "$type") != FStringView("frt.DataTable"))
	{
		return refuse(0u, ESeverity::Error, FString::Format("{} is no data table: no row to pin", ToDisplayText(Table)));
	}
	const TypeId tableType = reflect::core_types::Get().DataTable;
	if (IsNewerDocument(tableType, document.Tree.GetRoot()))
	{
		return refuse(Type005, ESeverity::Warning, FString::Format("{} was written by a newer build: it is not rewritten here", ToDisplayText(Table)));
	}
	CDataTreeEdit edit(document.Tree);
	const uint32 rows = edit.FindChild(edit.GetRoot(), "Rows");
	const uint32 row = rows != CDataTreeEdit::InvalidNode ? edit.FindChild(rows, Row) : CDataTreeEdit::InvalidNode;
	if (row == CDataTreeEdit::InvalidNode)
	{
		return refuse(0u, ESeverity::Error, FString::Format("{} has no row '{}' any more: nothing pinned", ToDisplayText(Table), Row));
	}
	uint32 target = row;
	if (edit.IsNull(row))
	{
		target = edit.SetMap(rows, Row);
	}
	else if (edit.GetKind(row) != reflect::EDataNodeKind::Map)
	{
		return refuse(0u, ESeverity::Error, FString::Format("{}: row '{}' is no map: nothing pinned", ToDisplayText(Table), Row));
	}
	else if (edit.FindChild(row, "$id") != CDataTreeEdit::InvalidNode)
	{
		return refuse(0u, ESeverity::Error, FString::Format("{}: row '{}' has a $id already: nothing pinned", ToDisplayText(Table), Row));
	}
	(void)edit.SetScalar(target, "$id", FormatPin(Pin), reflect::EScalarStyle::Plain);
	SDiagnostic error;
	reflect::CDataTree tree;
	FString text;
	if (!edit.Finish(tree, &error) || !reflect::EmitDocument(tree, tableType, text, &error))
	{
		OutProblems.push_back(MakeReadProblem(*mounts, Table, error, "cannot rewrite"));
		return false;
	}
	OutOp.Steps.push_back(MakeRewrite(Table, text, document.Hash));
	return true;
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
			OutError = FString::Format("{} is a field of {}, not an unknown key: --drop-unknown removes only keys the type no longer has", drop.Field,
				info->Name);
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

std::vector<SAssetOp> PlanResaveDocuments (const CAssetWriter& Writer, const CRegistryView& View, std::span<const MountId> Mounts,
	const SResaveDocumentsOptions& Options, SResaveDocumentsResult& Out)
{
	struct SRewrite
	{
		FString Path;
		FString Text;
		hash::SContentHash Read;
	};
	std::vector<SRewrite> rewrites;
	const CMountTable* mounts = Writer.GetMounts();
	if (mounts == nullptr)
	{
		return {};
	}
	const TypeId dataTable = reflect::core_types::Get().DataTable;
	const std::set<FString> redirected = Options.Selection == EResaveSelection::Redirected ? CollectRedirected(View) : std::set<FString> {};
	const auto skip = [&] (ESeverity Severity, uint32 Code, FStringView Path, FString Message)
	{
		Out.Skipped.push_back(MakeProblem(mounts, Severity, Code, Path, std::move(Message)));
	};

	View.ForEachFile([&] (uint32 Row)
	{
		SFileData file;
		if (!View.GetFile(Row, file) || file.Class == EFileClass::Meta || std::find(Mounts.begin(), Mounts.end(), file.Mount) == Mounts.end()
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
				skip(ESeverity::Info, 0u, file.MountPath, FString::Format("{} is listed by is:redirected but is no .frt document: rename what it "
					"reads through a former name by hand (a CSV table's column, for one)", ToDisplayText(file.MountPath)));
				return;
			}
		}
		else if (!bDocument)
		{
			return;
		}

		SDocumentRead document;
		SDiagnostic problem;
		std::optional<FString> bytes = ReadStableBytes(*mounts, file.MountPath);
		if (bytes.has_value() && Options.Selection == EResaveSelection::Type)
		{
			// The header decides most files without a parse (decision 3); one it cannot read is parsed.
			const reflect::SDocumentHeader header = reflect::ScanDocumentHeader(*bytes);
			if (header.bTypeFirst && header.bComplete)
			{
				const TypeId type = FindBoundDocumentType(header.Type);
				const bool bOfType = type == Options.Type || (type == dataTable && FindBoundDocumentType(header.RowType) == Options.Type);
				if (!bOfType)
				{
					return;
				}
			}
		}
		if (!bytes.has_value())
		{
			problem = MakeProblem(mounts, ESeverity::Error, 0u, file.MountPath, FString::Format("cannot read {} (gone, or changing while read)",
				ToDisplayText(file.MountPath)));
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
			const bool bOfType = document.Type == Options.Type
				|| (document.Type == dataTable && FindBoundDocumentType(GetRootText(root, "$rowType")) == Options.Type);
			if (!bOfType)
			{
				return;
			}
		}
		if (document.Type == reflect::InvalidTypeId)
		{
			skip(ESeverity::Info, Type001, file.MountPath, FString::Format("{}: $type '{}' is not registered here, so it cannot be written "
				"canonically: left as it is", ToDisplayText(file.MountPath), GetRootText(root, "$type")));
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
			skip(ESeverity::Warning, 0u, file.MountPath, FString::Format("{}: its upgrade failed ({}): left as it is", ToDisplayText(file.MountPath),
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
		Out.Dropped += dropped;
		rewrites.push_back(SRewrite { FString(file.MountPath), std::move(text), document.Hash });
	});

	const auto byPath = [] (const auto& A, const auto& B) { return LessPortableThenBytes(A, B); };
	std::sort(rewrites.begin(), rewrites.end(), [&] (const SRewrite& A, const SRewrite& B) { return byPath(A.Path, B.Path); });
	std::sort(Out.Newer.begin(), Out.Newer.end(), byPath);
	std::stable_sort(Out.Skipped.begin(), Out.Skipped.end(), [&] (const SDiagnostic& A, const SDiagnostic& B) { return byPath(A.Subject, B.Subject); });

	std::vector<SAssetOp> ops;
	uint64 opBytes = 0u;
	for (SRewrite& rewrite : rewrites)
	{
		const uint64 bytes = rewrite.Text.View().AsBytes().size();
		if (ops.empty() || ops.back().Steps.size() >= MaxResaveSteps || (opBytes + bytes > MaxResaveOpBytes && !ops.back().Steps.empty()))
		{
			SAssetOp& op = ops.emplace_back();
			op.Id = SGuid::NewRandom();
			op.Verb = "resave-documents";
			opBytes = 0u;
		}
		opBytes += bytes;
		ops.back().Steps.push_back(MakeRewrite(rewrite.Path, rewrite.Text, rewrite.Read));
		Out.Rewritten.push_back(std::move(rewrite.Path));
	}
	return ops;
}

SResaveDocumentsResult ResaveDocuments (CAssetRegistry& Registry, std::span<const MountId> Mounts, const SResaveDocumentsOptions& Options)
{
	SResaveDocumentsResult out;
	CAssetRepairs* repairs = Registry.GetRepairs();
	if (repairs == nullptr)
	{
		return out;
	}
	// Each writer once, with the mounts it writes (/Project and its plugins share the owner root's).
	std::map<CAssetWriter*, std::vector<MountId>> byWriter;
	for (const MountId mount : Mounts)
	{
		if (CAssetWriter* writer = repairs->GetWriterOf(mount); writer != nullptr)
		{
			byWriter[writer].push_back(mount);
		}
	}
	std::vector<FString> touched;
	for (const auto& [writer, mounts] : byWriter)
	{
		SResaveDocumentsResult planned;
		const std::vector<SAssetOp> ops = PlanResaveDocuments(*writer, Registry.Live(), mounts, Options, planned);
		out.Canonical += planned.Canonical;
		out.Newer.insert(out.Newer.end(), planned.Newer.begin(), planned.Newer.end());
		out.Skipped.insert(out.Skipped.end(), planned.Skipped.begin(), planned.Skipped.end());
		if (Options.bDryRun)
		{
			out.Dropped += planned.Dropped;
			out.Rewritten.insert(out.Rewritten.end(), planned.Rewritten.begin(), planned.Rewritten.end());
			continue;
		}
		bool bAllRan = true;
		for (const SAssetOp& op : ops)
		{
			const SAssetCommandResult result = RunAssetOp(*writer, op);
			if (!result.IsOk())
			{
				// Nothing of it was written, or what was is the journal's: the next run of the writer finishes it.
				bAllRan = false;
				out.Problems.insert(out.Problems.end(), result.Problems.begin(), result.Problems.end());
				if (result.Report.bChangedDisk)
				{
					for (const SAssetOpStep& step : op.Steps)
					{
						touched.push_back(step.Path);
					}
				}
				continue;
			}
			for (const SAssetOpStep& step : op.Steps)
			{
				out.Rewritten.push_back(step.Path);
				touched.push_back(step.Path);
			}
		}
		if (bAllRan)
		{
			out.Dropped += planned.Dropped;
		}
	}
	if (!touched.empty())
	{
		(void)Registry.ScanPathsSynchronous(touched);
	}
	return out;
}
}
