#include "Assets/Pipeline/Builders/DataAssetBuilder.h"

#include <span>
#include <utility>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Platform/Platform.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TypeRegistry.h"
#include "Reflect/Upgrade.h"


// The DataAsset builder and what the DataTable builder shares with it (DataAssetBuilder.h). A builder source
// (Assets/BuilderVersions.inl, the DataAsset and DataTable rows): a pure function of what it reads through IBuildContext,
// so Tools/Lint/CheckPipeline.py passes over it.
namespace frt::assets
{
namespace data_build
{
namespace
{
// Whether any scalar of the tree below Node could be a text-form reference (a mount path, or a name with a colon): the
// typed copy runs only then. A `{ $asset, ... }` map is a reference already (its path hint is no text form).
bool HasReferenceText (reflect::HDataNode Node, uint32 Depth)
{
	if (Depth > reflect::MaxWalkDepth || (Node.IsMap() && Node.FindChild("$asset").IsValid()))
	{
		return false;
	}
	if (Node.IsScalar() && !Node.IsNull())
	{
		const FStringView text = Node.GetText();
		return text.StartsWith('/') || text.Contains(':');
	}
	for (uint32 i = 0u; i < Node.GetCount(); ++i)
	{
		if (HasReferenceText(Node.GetValue(i), Depth + 1u))
		{
			return true;
		}
	}
	return false;
}


// The typed copy of ResolveTextReferences: Node, a value of Type, into Builder (a value is due), text references resolved.
class CReferenceResolver
{
public:
	CReferenceResolver (IBuildContext& InContext, const reflect::CTypeRegistry& InTypes)
		: Context(InContext)
		, Types(InTypes)
	{}

	bool bOk = true;

	void CopyValue (
		reflect::TypeId Type,
		reflect::HDataNode Node,
		reflect::CDataTreeBuilder& Builder,
		FStringView Path,
		uint32 Depth)
	{
		const reflect::STypeInfo* info = Type != reflect::InvalidTypeId ? Types.Get(Type) : nullptr;
		while (info != nullptr && info->Kind == reflect::EKind::Optional)
		{
			info = Types.Get(info->Element);
		}
		if (info == nullptr || Depth > reflect::MaxWalkDepth)
		{
			(void)Builder.Subtree(Node);
			return;
		}
		switch (info->Kind)
		{
			case reflect::EKind::Struct:
				if (Node.IsMap())
				{
					CopyMap(Node, Builder, Path, Depth, [&] (FStringView Key) -> reflect::TypeId
					{
						if (Key.StartsWith('$'))
						{
							return reflect::InvalidTypeId;
						}
						const reflect::SFieldInfo* const field = reflect::FindSerializedField(Types, info->Id, Key);
						return field != nullptr ? field->Type : reflect::InvalidTypeId;
					});
					return;
				}
				break;
			case reflect::EKind::Array:
				if (Node.IsSequence())
				{
					Builder.BeginSequence(Node.GetLine(), Node.GetColumn(), Node.GetCollectionStyle());
					for (uint32 i = 0u; i < Node.GetCount(); ++i)
					{
						CopyValue(
							info->Element, Node.GetValue(i), Builder, FString::Format("{}[{}]", Path, i).View(),
							Depth + 1u);
					}
					Builder.End();
					return;
				}
				if (Node.IsMap())   // a keyed array: a mapping keyed by its key field
				{
					CopyMap(Node, Builder, Path, Depth, [&] (FStringView) { return info->Element; });
					return;
				}
				break;
			case reflect::EKind::StringMap:
				if (Node.IsMap())
				{
					CopyMap(Node, Builder, Path, Depth, [&] (FStringView) { return info->Element; });
					return;
				}
				break;
			case reflect::EKind::AssetRef:
			case reflect::EKind::SoftAssetRef:
			case reflect::EKind::RowRef:
			case reflect::EKind::SoftRowRef:
				if (Node.IsScalar() && !Node.IsNull())
				{
					ResolveText(
						info->Kind == reflect::EKind::RowRef || info->Kind == reflect::EKind::SoftRowRef, Node, Builder,
						Path);
					return;
				}
				break;
			default: break;
		}
		(void)Builder.Subtree(Node);
	}

private:
	template <typename TTypeOf>
	void CopyMap (
		reflect::HDataNode Node,
		reflect::CDataTreeBuilder& Builder,
		FStringView Path,
		uint32 Depth,
		TTypeOf&& TypeOf)
	{
		Builder.BeginMap(Node.GetLine(), Node.GetColumn(), Node.GetCollectionStyle());
		for (uint32 i = 0u; i < Node.GetCount(); ++i)
		{
			const reflect::SDataChild child = Node.GetChild(i);
			Builder.Key(child.Key, child.KeyLine, child.KeyColumn);
			const reflect::TypeId type = TypeOf(child.Key);
			if (type == reflect::InvalidTypeId)
			{
				(void)Builder.Subtree(child.Value);
				continue;
			}
			const FString path = Path.IsEmpty() ? FString(child.Key) : FString::Format("{}.{}", Path, child.Key);
			CopyValue(type, child.Value, Builder, path.View(), Depth + 1u);
		}
		Builder.End();
	}

	// A reference's text form (§4.4): a mount path (asset references) or `Alias:Name` / `DataTable:Table#Row`, resolved
	// through the context (a recorded Build:Path input).
	void ResolveText (bool bRow, reflect::HDataNode Node, reflect::CDataTreeBuilder& Builder, FStringView Path)
	{
		const FStringView text = Node.GetText();
		const auto fail = [&] (FString Message)
		{
			Report(Context, ESeverity::Error, Data009, std::move(Message), Path, Node);
			bOk = false;
			(void)Builder.Null(Node.GetLine(), Node.GetColumn());
		};
		if (bRow && text.StartsWith('/'))
		{
			fail(FString::Format("'{}': a row reference names its row as DataTable:Table#Row", text));
			return;
		}
		const SAssetId id = Context.ResolvePath(text, FStringView());
		if (!id.IsValid())
		{
			fail(FString::Format("'{}' names no asset the registry knows", text));
			return;
		}
		SArchiveRef ref;
		ref.Id = id;
		const uint32 hash = text.Find('#');
		if (bRow)
		{
			if (hash == FStringView::NotFound || id.SubId == 0u)
			{
				fail(FString::Format("'{}' names no row", text));
				return;
			}
			ref.Row = FString(text.RightChop(hash + 1u));
		}
		else if (text.StartsWith('/'))
		{
			ref.Path = FString(hash == FStringView::NotFound ? text : text.Left(hash));
		}
		FString error;
		if (!reflect::WriteAssetRefNode(Builder, ref, &error))
		{
			fail(FString::Format("'{}' resolved to a reference that cannot be written: {}", text, error));
		}
	}

	IBuildContext& Context;
	const reflect::CTypeRegistry& Types;
};


class CDataAssetBuilder final : public IAssetBuilder
{
public:
	CDataAssetBuilder () noexcept
	{
		Info.Name = DataAssetBuilderName;
		Info.Bucket = DataAssetBucket;
		// The row's GUID: the version every DataAsset key carries (the build service reads the same row).
		const SBuilderInfo* const row = FindBuilder(DataAssetBuilderName);
		Info.Version = row != nullptr ? row->Version : SGuid {};
		Info.Facet = ETargetFacet::None;
	}

	virtual const SAssetBuilderInfo& GetInfo () const override { return Info; }

	// A document has no importer settings: nothing but its inputs enters its key.
	virtual void WriteKeySettings (
		const SResolvedSettings& /*Settings*/,
		const STargetView& /*Target*/,
		CKeyWriter& /*Writer*/) const override
	{}

	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& /*Settings*/,
		SBuildOutputs& Out) const override
	{
		if (Context.IsCancelled())
		{
			return EBuildResult::Cancelled;
		}
		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		const SBuildAssetInfo& asset = Context.GetAsset();
		const reflect::STypeInfo* const info = types.Get(asset.Type);
		if (info == nullptr || info->Kind != reflect::EKind::Struct || !info->bFinalized || info->bRefused
			|| asset.Type == reflect::core_types::Get().DataTable)
		{
			Report(
				Context, ESeverity::Error, Type001,
				FString::Format(
					"{} is no data-asset type this build can cook",
					info != nullptr ? info->Name : FStringView("the record's type")));
			return EBuildResult::Failed;
		}
		reflect::CDataTree document;
		if (!ReadDocumentTree(Context, asset.Type, document))
		{
			return EBuildResult::Failed;
		}
		const reflect::HDataNode typeNode = document.GetRoot().FindChild("$type");
		if (!typeNode.IsScalar() || types.Find(typeNode.GetText()).Type != asset.Type)
		{
			Report(
				Context, ESeverity::Error, Type001, FString::Format("the document's $type is not {}", info->Name),
				"$type", typeNode);
			return EBuildResult::Failed;
		}
		reflect::CDataTree resolved;
		const STypedNode roots[] = { { asset.Type, document.GetRoot() } };
		if (!ResolveTextReferences(Context, document, roots, resolved))
		{
			return EBuildResult::Failed;
		}
		if (Context.IsCancelled())
		{
			return EBuildResult::Cancelled;
		}
		CImportTable imports(Context, resolved.GetRoot());
		std::vector<uint8> payload;
		reflect::SWalkOptions options;
		options.Subject = asset.MountPath;
		reflect::SWalkReport walk;
		const reflect::HDataNode layers[] = { resolved.GetRoot() };
		const bool bCooked = reflect::WriteCookedFromTree(
			asset.Type, layers, imports, payload, reflect::cooked::EVariant::Cook, options, &walk);
		if (!ReportWalk(Context, walk) || !bCooked || imports.HasErrors())
		{
			if (!walk.HasErrors() && !imports.HasErrors())
			{
				Report(Context, ESeverity::Error, 0u, FString::Format("the document does not cook as {}", info->Name));
			}
			return EBuildResult::Failed;
		}
		WriteHeaderChunk(
			DataAssetTypeVersion, info->Name, GetCookedHashPrefix(info->Schema.SchemaHashCook), 0u,
			imports.GetImports(), payload, Out.Add("Header"));
		return EBuildResult::Ok;
	}

private:
	SAssetBuilderInfo Info;
};
}


void Report (
	IBuildContext& Context,
	ESeverity Severity,
	uint32 Code,
	FString Message,
	FStringView FieldPath,
	reflect::HDataNode At)
{
	SDiagnostic diagnostic;
	diagnostic.Severity = Severity;
	diagnostic.Code = Code;
	diagnostic.Subject = FString(Context.GetAsset().MountPath);
	diagnostic.FieldPath = FString(FieldPath);
	diagnostic.Message = std::move(Message);
	if (At.IsValid())
	{
		diagnostic.Line = At.GetLine();
		diagnostic.Column = At.GetColumn();
	}
	Context.Report(diagnostic);
}

bool ReportWalk (IBuildContext& Context, const reflect::SWalkReport& Walk)
{
	for (const SDiagnostic& found : Walk.Diagnostics)
	{
		SDiagnostic diagnostic = found;
		diagnostic.Subject = FString(Context.GetAsset().MountPath);
		Context.Report(diagnostic);
	}
	return !Walk.HasErrors();
}

bool ReadDocumentTree (IBuildContext& Context, reflect::TypeId DocumentType, reflect::CDataTree& Out)
{
	const std::span<const uint8> bytes = Context.ReadSource();
	if (bytes.size() > 0xFFFFFFFFull)
	{
		Report(Context, ESeverity::Error, 0u, FString("the document is larger than 4 GiB"));
		return false;
	}
	std::optional<FString> text = platform::DecodeTextFile(
		FString(FStringView(reinterpret_cast<const char*>(bytes.data()), static_cast<uint32>(bytes.size()))));
	if (!text.has_value() || !text->IsValidUtf8())
	{
		Report(Context, ESeverity::Error, 0u, FString("the document is not UTF-8 text"));
		return false;
	}
	SDiagnostic error;
	if (!reflect::ParseYaml(text->View(), Out, &error))
	{
		Report(Context, ESeverity::Error, 0u, FString::Format("not a YAML document: {}", error.Message));
		return false;
	}
	if (!Out.GetRoot().IsMap())
	{
		Report(Context, ESeverity::Error, Type001, FString("a .frt document is a map whose first key is $type"));
		return false;
	}
	reflect::SUpgradeOptions upgrade;
	upgrade.Subject = Context.GetAsset().MountPath;
	if (!reflect::NeedsUpgraders(DocumentType, Out.GetRoot(), upgrade))
	{
		return true;
	}
	reflect::CDataTreeEdit edit(Out);
	reflect::SUpgradeResult result = reflect::RunUpgraders(DocumentType, edit, upgrade);
	bool bOk = result.bOk;
	for (SDiagnostic& diagnostic : result.Diagnostics)
	{
		bOk = bOk && diagnostic.Severity != ESeverity::Error;
		diagnostic.Subject = FString(Context.GetAsset().MountPath);
		Context.Report(diagnostic);
	}
	if (!bOk)
	{
		return false;
	}
	reflect::CDataTree upgraded;
	if (!edit.Finish(upgraded, &error))
	{
		Report(
			Context, ESeverity::Error, 0u,
			FString::Format("the upgraded document could not be finished: {}", error.Message));
		return false;
	}
	Out = std::move(upgraded);
	return true;
}

bool ResolveTextReferences (
	IBuildContext& Context,
	const reflect::CDataTree& Tree,
	std::span<const STypedNode> Nodes,
	reflect::CDataTree& Out)
{
	bool bAny = false;
	for (const STypedNode& node : Nodes)
	{
		bAny = bAny || (node.Node.IsValid() && HasReferenceText(node.Node, 0u));
	}
	if (!bAny)
	{
		Out = Tree;
		return true;
	}
	// Rebuilds the tree: each node of Nodes through the typed copy, everything else as it is. Nodes are maps of the root
	// or of its `Rows:` map (a table's Defaults: and rows), found by identity on the way down.
	CReferenceResolver resolver(Context, reflect::CTypeRegistry::Get());
	reflect::CDataTreeBuilder builder;
	const auto typeOf = [&] (reflect::HDataNode Node) -> reflect::TypeId
	{
		for (const STypedNode& node : Nodes)
		{
			if (node.Node == Node)
			{
				return node.Type;
			}
		}
		return reflect::InvalidTypeId;
	};
	const auto copy = [&] (auto& Self, reflect::HDataNode Node, FStringView Path, uint32 Depth) -> void
	{
		if (const reflect::TypeId type = typeOf(Node); type != reflect::InvalidTypeId)
		{
			resolver.CopyValue(type, Node, builder, Path, Depth);
			return;
		}
		if (!Node.IsMap() || Depth > 2u)
		{
			(void)builder.Subtree(Node);
			return;
		}
		builder.BeginMap(Node.GetLine(), Node.GetColumn(), Node.GetCollectionStyle());
		for (uint32 i = 0u; i < Node.GetCount(); ++i)
		{
			const reflect::SDataChild child = Node.GetChild(i);
			builder.Key(child.Key, child.KeyLine, child.KeyColumn);
			const FString path = Path.IsEmpty() ? FString(child.Key) : FString::Format("{}.{}", Path, child.Key);
			Self(Self, child.Value, path.View(), Depth + 1u);
		}
		builder.End();
	};
	copy(copy, Tree.GetRoot(), FStringView(), 0u);
	SDiagnostic error;
	if (!builder.Finish(Out, &error))
	{
		Report(
			Context, ESeverity::Error, 0u,
			FString::Format("the document with its references resolved could not be built: {}", error.Message));
		return false;
	}
	return resolver.bOk;
}


CImportTable::CImportTable (IBuildContext& InContext, reflect::HDataNode Root)
	: Context(InContext)
	, Self(InContext.GetAsset().Id.Guid)
{
	Collect(Root, 0u);
}

void CImportTable::Collect (reflect::HDataNode Node, uint32 Depth)
{
	if (Depth > reflect::MaxWalkDepth || !Node.IsValid())
	{
		return;
	}
	if (Node.IsMap() && Node.FindChild("$asset").IsValid())
	{
		SArchiveRef ref;
		if (reflect::ReadAssetRefNode(Node, ref) && !ref.IsNull())
		{
			// What the walker hands over: a row reference's table, an asset reference's (sub-)asset.
			const SAssetId authored = ref.IsRow() ? SAssetId { ref.Id.Guid, 0u } : ref.Id;
			Authored.emplace(MakeAssetId64(authored).Value, authored);
		}
		return;
	}
	for (uint32 i = 0u; i < Node.GetCount(); ++i)
	{
		Collect(Node.GetValue(i), Depth + 1u);
	}
}

uint32 CImportTable::ImportIndex (SAssetId64 Target, EDepFlags Flags)
{
	if (const auto found = Indices.find(Target.Value); found != Indices.end())
	{
		return found->second;
	}
	const auto authored = Authored.find(Target.Value);
	if (authored == Authored.end())
	{
		Report(
			Context, ESeverity::Error, 0u,
			FString::Format("a reference to {:016x} has no text in the document to take its GUID from", Target.Value));
		bErrors = true;
		return reflect::cooked::NullImportIndex;
	}
	SCookedImport import { authored->second.Guid, authored->second.SubId };
	if (import.Guid == Self)
	{
		import.Guid = SGuid {};   // the asset itself (§11.3)
	}
	const uint32 index = static_cast<uint32>(Imports.size());
	Imports.push_back(import);
	Indices.emplace(Target.Value, index);
	(void)Context.AddReference(authored->second, Flags, FStringView());
	return index;
}

void WriteHeaderChunk (
	uint16 TypeVersion,
	FStringView TypeName,
	uint64 SchemaHash,
	uint64 LayoutHash,
	std::span<const SCookedImport> Imports,
	std::span<const uint8> Payload,
	std::vector<uint8>& Out)
{
	SCookedDataHeader header;
	header.TypeVersion = TypeVersion;
	header.TypeId = GetCookedTypeId(TypeName);
	header.SchemaHash = SchemaHash;
	header.LayoutHash = LayoutHash;
	WriteCookedDataChunk(header, Imports, Payload, Out);
}
}


const IAssetBuilder& GetDataAssetBuilder () noexcept
{
	static const data_build::CDataAssetBuilder builder;
	return builder;
}
}
