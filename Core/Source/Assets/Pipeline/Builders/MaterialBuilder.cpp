#include "Assets/Pipeline/Builders/MaterialBuilder.h"

#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/DataAssetBuilder.h"
#include "Assets/Pipeline/Importers/LegacyMaterialTree.h"
#include "Assets/Pipeline/Importers/LegacyTextReader.h"
#include "Assets/TextAssetIO.h"
#include "Assets/Types/CookedContainer.h"
#include "Graphics/Render/MaterialData.h"
#include "Platform/Platform.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"


/**
 * The Material builder (MaterialBuilder.h; M7 decisions 12, 13, 49; piece B7). A builder source (Assets/BuilderVersions.inl,
 * the Material row): a pure function of what it reads through IBuildContext, so Tools/Lint/CheckPipeline.py passes over it.
 * It shares the DataAsset builder's reading and cooking (data_build: ReadDocumentTree, ResolveTextReferences, CImportTable,
 * WriteHeaderChunk), so a material document cooks as a data asset document does; what it adds is the present mask, the
 * legacy input until C7d and `base:`.
 *
 * Build, on a worker, never creating a typed instance (M6 decision 15):
 * 1. the type through GetType("frt.Material") - a recorded Schema input, so the DDC key follows the type's cook SchemaHash
 *    and DefaultsHash (the build service keys data assets' schemas in their StaticKey; a material's enters as this input);
 * 2. the document: a `.frt` parsed (ReadDocumentTree), or, until C7d, a Material.Legacy `.frtmat.yml` read as Analyze reads
 *    it (its version, then YAML or v1 key:value lines) and converted by ConvertLegacyMaterialTree with ResolvePath as the
 *    resolver: one recorded Build:Path input per legacy texture path, a path that resolves to nothing a present null;
 * 3. `base:` (a reserved root key, decision 14: `{ $asset, sub?, path? }`): GetUpstream(base, "Header") - NotReady returns
 *    NeedInputs, and the scheduler restarts the step once the base built; the base's Header must be a frt.Material of this
 *    build's TypeVersion and cook schema; its payload's mask and stream read back with reflect::ReadCookedTree (the base's
 *    self-imports given its GUID) and pruned to the leaves its mask decides;
 * 4. WriteCookedFromTree over [GetDefaultsTree(frt.Material), base, document] (the C++ defaults layer is the walker's), so
 *    a document key overrides the base per leaf and a null or `~` group tombstones the base's values for that group (they
 *    take the C++ defaults: orchestrator decision after S0); the import table (CImportTable) over the merged layers, so the
 *    base's texture imports that survive merge into the output's;
 * 5. the payload: u64 PresentMask = the base's mask | ComputeMaterialPresentMask(document), then the stream; the Header:
 *    TypeVersion MaterialTypeVersion, TypeId = XXH3_64("frt.Material"), the cook SchemaHash's first 8 bytes, LayoutHash 0.
 * Problems are Reported with their field path (`base`, a field's); a `base:` that cannot be used is BUILD001 (decision 13):
 * one that names nothing (the build service records the absent asset, so the material builds again once it appears), a
 * base whose output is no frt.Material, a model's `material:` sub-asset (no producer until M9a), and a base whose output
 * the build service cannot hand over (built in memory only, which the service reports itself, or gone from the DDC: the
 * BUILD001 then says it is the consequence). A cycle is the scheduler's.
 */
namespace frt::assets
{
namespace
{
using reflect::HDataNode;

// BUILD001, "failed or crashed build step" (design §13.4): reported by the builder with its cause. Spelled here until
// Assets/AssetDiagnosticCodes.h holds it beside Docs/Assets.md's BUILD001 row (its docs coverage check reads both).
constexpr uint32 Build001 = DiagnosticCode("BUILD001");

constexpr FStringLiteral BaseKey = "base";
constexpr FStringLiteral LegacyMaterialExtension = ".frtmat.yml";

// A reference's id as people read it: the GUID, and `#` with the sub-id when there is one.
FString DescribeId (const SAssetId& Id)
{
	return Id.SubId == 0u ? Id.Guid.ToString() : FString::Format("{}#{:016x}", Id.Guid.ToString(), Id.SubId);
}

// The registered type whose cooked TypeId (XXH3_64 of its stable name) is TypeId: its name, else the id in hex.
FString DescribeCookedType (const reflect::CTypeRegistry& Types, uint64 TypeId)
{
	for (uint32 i = 0u; i < Types.GetCount(); ++i)
	{
		const reflect::STypeInfo* const info = Types.Get(static_cast<reflect::TypeId>(i));
		if (info != nullptr && GetCookedTypeId(info->Name) == TypeId)
		{
			return FString(info->Name);
		}
	}
	return FString::Format("type {:016x}", TypeId);
}

// The leaves of Mask kept from a base's full tree (ReadCookedTree's: every field, in descriptor order): a root leaf by its
// key, a group's leaves inside the group's map; a group none of whose leaves the mask has is left out.
void CopyDecidedLeaves (HDataNode Base, uint64 Mask, reflect::CDataTreeBuilder& Builder)
{
	Builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Block);
	for (uint32 i = 0u; i < Base.GetCount(); ++i)
	{
		const reflect::SDataChild child = Base.GetChild(i);
		bool bGroup = false;
		uint64 groupMask = 0u;
		for (uint32 leaf = 0u; leaf < graphics::MaterialLeafCount; ++leaf)
		{
			const FStringView path = graphics::MaterialLeafPaths[leaf];
			const uint32 dot = path.Find('.');
			const uint64 bit = uint64 { 1u } << leaf;
			if (dot == FStringView::NotFound)
			{
				if (path == child.Key && (Mask & bit) != 0u)
				{
					Builder.Key(child.Key, 0u, 0u);
					Builder.Subtree(child.Value);
				}
			}
			else if (path.Left(dot) == child.Key)
			{
				bGroup = true;
				groupMask |= Mask & bit;
			}
		}
		if (!bGroup || groupMask == 0u || !child.Value.IsMap())
		{
			continue;
		}
		Builder.Key(child.Key, 0u, 0u);
		Builder.BeginMap(0u, 0u, child.Value.GetCollectionStyle());
		for (uint32 j = 0u; j < child.Value.GetCount(); ++j)
		{
			const reflect::SDataChild leafChild = child.Value.GetChild(j);
			for (uint32 leaf = 0u; leaf < graphics::MaterialLeafCount; ++leaf)
			{
				const FStringView path = graphics::MaterialLeafPaths[leaf];
				const uint32 dot = path.Find('.');
				if (dot != FStringView::NotFound && path.Left(dot) == child.Key && path.RightChop(dot + 1u) == leafChild.Key
					&& (Mask & (uint64 { 1u } << leaf)) != 0u)
				{
					Builder.Key(leafChild.Key, 0u, 0u);
					Builder.Subtree(leafChild.Value);
				}
			}
		}
		Builder.End();
	}
	Builder.End();
}

// What a base contributes: its tree pruned to the leaves it decides, and its mask.
struct SBaseLayer
{
	reflect::CDataTree Tree;
	uint64 Mask = 0u;
};

class CMaterialBuilder final : public IAssetBuilder
{
public:
	CMaterialBuilder () noexcept
	{
		Info.Name = MaterialBuilderName;
		Info.Bucket = MaterialBucket;
		// The row's GUID: the version every Material key carries (the build service reads the same row).
		const SBuilderInfo* const row = FindBuilder(MaterialBuilderName);
		Info.Version = row != nullptr ? row->Version : SGuid {};
		Info.Facet = ETargetFacet::None;
	}

	const SAssetBuilderInfo& GetInfo () const override { return Info; }

	// A material has no importer settings: nothing but its inputs enters its key.
	void WriteKeySettings (const SResolvedSettings& /*Settings*/, const STargetView& /*Target*/, CKeyWriter& /*Writer*/) const override {}

	EBuildResult Build (IBuildContext& Context, const SResolvedSettings& /*Settings*/, SBuildOutputs& Out) const override
	{
		if (Context.IsCancelled())
		{
			return EBuildResult::Cancelled;
		}
		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		const reflect::TypeId type = Context.GetType(reflect::TTypeTraits<graphics::SMaterialData>::Name);
		const reflect::STypeInfo* const info = type != reflect::InvalidTypeId ? types.Get(type) : nullptr;
		const SBuildAssetInfo& asset = Context.GetAsset();
		if (info == nullptr || info->Kind != reflect::EKind::Struct || !info->bFinalized || info->bRefused || asset.Type != type)
		{
			data_build::Report(Context, ESeverity::Error, Type001, FString::Format("the record's type is not {}, which this builder cooks",
				reflect::TTypeTraits<graphics::SMaterialData>::Name));
			return EBuildResult::Failed;
		}

		// 2. The document.
		reflect::CDataTree document;
		const bool bLegacy = asset.MountPath.EndsWith<ESearchCase::IgnoreCaseAscii>(LegacyMaterialExtension);
		if (bLegacy ? !ReadLegacyTree(Context, document) : !data_build::ReadDocumentTree(Context, type, document))
		{
			return EBuildResult::Failed;
		}
		const HDataNode root = document.GetRoot();
		const HDataNode typeNode = root.FindChild("$type");
		if (!typeNode.IsScalar() || types.Find(typeNode.GetText()).Type != type)
		{
			data_build::Report(Context, ESeverity::Error, Type001, FString::Format("the document's $type is not {}", info->Name), "$type",
				typeNode);
			return EBuildResult::Failed;
		}

		// 3. `base:`.
		std::optional<SBaseLayer> base;
		if (const HDataNode baseNode = root.FindChild(BaseKey); baseNode.IsValid())
		{
			SArchiveRef ref;
			const EBuildResult read = ReadBaseReference(Context, baseNode, ref);
			if (read != EBuildResult::Ok)
			{
				return read;
			}
			if (!ref.IsNull())
			{
				base.emplace();
				const EBuildResult upstream = ReadBase(Context, *info, ref, *base);
				if (upstream != EBuildResult::Ok)
				{
					return upstream;
				}
			}
		}
		if (Context.IsCancelled())
		{
			return EBuildResult::Cancelled;
		}

		// 4. The layers, cooked.
		reflect::CDataTree resolved;
		const data_build::STypedNode roots[] = { { type, root } };
		if (!data_build::ResolveTextReferences(Context, document, roots, resolved))
		{
			return EBuildResult::Failed;
		}
		std::vector<HDataNode> layers;
		if (base)
		{
			layers.push_back(base->Tree.GetRoot());
		}
		layers.push_back(resolved.GetRoot());
		reflect::SWalkOptions options;
		options.Subject = asset.MountPath;
		// The import table takes the GUIDs as authored from the `$asset` maps of what the cook reads: the document alone,
		// or, under a base, the merged layers (the base's surviving references as ReadCookedTree wrote them).
		const reflect::CDataTree merged = base ? reflect::MergeLayers(type, layers, options) : reflect::CDataTree();
		data_build::CImportTable imports(Context, base ? merged.GetRoot() : resolved.GetRoot());
		std::vector<uint8> payload;
		AppendCookedLe(payload, (base ? base->Mask : 0u) | graphics::ComputeMaterialPresentMask(resolved.GetRoot()), 8u);
		reflect::SWalkReport walk;
		const bool bCooked = reflect::WriteCookedFromTree(type, layers, imports, payload, reflect::cooked::EVariant::Cook, options, &walk);
		if (!data_build::ReportWalk(Context, walk) || !bCooked || imports.HasErrors())
		{
			if (!walk.HasErrors() && !imports.HasErrors())
			{
				data_build::Report(Context, ESeverity::Error, 0u, FString::Format("the material does not cook as {}", info->Name));
			}
			return EBuildResult::Failed;
		}

		// 5. The Header.
		data_build::WriteHeaderChunk(graphics::MaterialTypeVersion, info->Name, GetCookedHashPrefix(info->Schema.SchemaHashCook), 0u,
			imports.GetImports(), payload, Out.Add("Header"));
		return EBuildResult::Ok;
	}

private:
	/**
	 * A Material.Legacy `.frtmat.yml` (until C7d) as the importer's Analyze reads it - decoded as a text file, its first
	 * key's `version` deciding the reader (2, 3 and the v4 body under a legacy header: YAML; 1: key:value lines) - then
	 * ConvertLegacyMaterialTree with ResolvePath as the resolver, so each legacy texture path is a recorded Build:Path input
	 * and one that resolves to nothing a present null (creating the file changes the input and rebuilds the material).
	 */
	static bool ReadLegacyTree (IBuildContext& Context, reflect::CDataTree& Out)
	{
		const std::span<const uint8> bytes = Context.ReadSource();
		if (bytes.size() > 0xFFFFFFFFull)
		{
			data_build::Report(Context, ESeverity::Error, 0u, FString("the material is larger than 4 GiB"));
			return false;
		}
		const std::optional<FString> text = platform::DecodeTextFile(FString(FStringView(reinterpret_cast<const char*>(bytes.data()),
			static_cast<uint32>(bytes.size()))));
		if (!text.has_value() || !text->IsValidUtf8())
		{
			data_build::Report(Context, ESeverity::Error, 0u, FString("the material is not UTF-8 text"));
			return false;
		}
		const int32 version = text::GetTextAssetVersionFromText(*text);
		reflect::CDataTree legacy;
		if (version >= 2 && version <= 4)
		{
			SDiagnostic error;
			if (!reflect::ParseYaml(text->View(), legacy, &error))
			{
				SDiagnostic diagnostic = error;
				diagnostic.Severity = ESeverity::Error;
				diagnostic.Subject = FString(Context.GetAsset().MountPath);
				diagnostic.Message = FString::Format("the legacy material is not YAML FRT reads: {}", error.Message);
				Context.Report(diagnostic);
				return false;
			}
		}
		else if (version == 1)
		{
			legacy = importers::ReadKeyValueTree(text->View());
		}
		else
		{
			data_build::Report(Context, ESeverity::Error, 0u, version == 0
				? FString("the legacy material does not start with a `version:` key, so no reader takes it")
				: FString::Format("the legacy material's version {} has no reader (1 to 4 have one)", version));
			return false;
		}
		const auto resolve = [&Context] (FStringView MountPath) -> std::optional<SGuid>
		{
			const SAssetId id = Context.ResolvePath(MountPath, FStringView());
			return id.IsValid() ? std::optional<SGuid>(id.Guid) : std::nullopt;
		};
		SLegacyMaterialRead read = ConvertLegacyMaterialTree(legacy, Context.GetAsset().MountPath, resolve);
		if (read.Error.has_value())
		{
			SDiagnostic diagnostic = std::move(*read.Error);
			diagnostic.Severity = ESeverity::Error;
			diagnostic.Subject = FString(Context.GetAsset().MountPath);
			Context.Report(diagnostic);
			return false;
		}
		if (read.Tree.IsEmpty() || !read.Tree.GetRoot().IsMap())
		{
			data_build::Report(Context, ESeverity::Error, 0u, FString("the legacy material converts to no material tree"));
			return false;
		}
		Out = std::move(read.Tree);
		return true;
	}

	/**
	 * The root `base:` as a reference (decision 14): `{ $asset, sub?, path? }` or null (no base). A malformed map, a text
	 * form or a row reference is DATA009; a sub-asset is BUILD001 - in M7 the only frt.Material sub-assets are a model's
	 * `material:` entries, which nothing builds until M9a, and any other sub-asset is no material.
	 */
	static EBuildResult ReadBaseReference (IBuildContext& Context, HDataNode Node, SArchiveRef& Out)
	{
		SDiagnostic error;
		if (!reflect::ReadAssetRefNode(Node, Out, &error))
		{
			data_build::Report(Context, ESeverity::Error, Data009, FString::Format("base: is not a reference ({}): {}", "{ $asset, path }",
				error.Message), BaseKey, Node);
			return EBuildResult::Failed;
		}
		if (Out.IsRow())
		{
			data_build::Report(Context, ESeverity::Error, Data009, FString::Format("base: names the row '{}' of {}; a base is a material",
				Out.Row, Out.Id.Guid.ToString()), BaseKey, Node);
			return EBuildResult::Failed;
		}
		if (!Out.IsNull() && Out.Id.SubId != 0u)
		{
			const bool bMaterialSub = Out.Sub.IsEmpty() || Out.Sub.View().StartsWith("material:");
			data_build::Report(Context, ESeverity::Error, Build001, bMaterialSub
				? FString::Format("base: names the sub-asset {}: material sub-assets of models are built from M9a", DescribeId(Out.Id))
				: FString::Format("base: names the sub-asset {} ({}), not a material", DescribeId(Out.Id), Out.Sub), BaseKey, Node);
			return EBuildResult::Failed;
		}
		return EBuildResult::Ok;
	}

	// The base's output (decision 13): its Header through GetUpstream, checked, read back as a tree and pruned to its mask.
	static EBuildResult ReadBase (IBuildContext& Context, const reflect::STypeInfo& Material, const SArchiveRef& Ref, SBaseLayer& Out)
	{
		SBlobView blob;
		switch (Context.GetUpstream(Ref.Id, "Header", blob))
		{
		case EInputResult::Ok:
			break;
		case EInputResult::NotReady:
			return EBuildResult::NeedInputs;
		case EInputResult::Missing:
			data_build::Report(Context, ESeverity::Error, Build001, FString::Format("base: names nothing ({}, path hint {})", DescribeId(Ref.Id),
				Ref.Path.IsEmpty() ? FStringView("none") : Ref.Path.View()), BaseKey);
			return EBuildResult::Failed;
		case EInputResult::Failed:
		default:
			// The build service could not hand the output over: a base built in memory only (it reported that itself, with
			// the base's path), or a summary or DDC record gone (it reports nothing). This BUILD001 is the consequence, so a
			// failure always carries its code and field path, and it points at the service's error rather than reading as a
			// second problem.
			data_build::Report(Context, ESeverity::Error, Build001, FString::Format("base: the output of {} (path hint {}) is not readable "
				"by this build: built in memory only (the build service's error names it) or gone from the DDC", DescribeId(Ref.Id),
				Ref.Path.IsEmpty() ? FStringView("none") : Ref.Path.View()), BaseKey);
			return EBuildResult::Failed;
		}
		const auto fail = [&] (FString Message)
		{
			data_build::Report(Context, ESeverity::Error, Build001, FString::Format("base: {}", Message), BaseKey);
			return EBuildResult::Failed;
		};
		SCookedDataView view;
		FString why;
		if (!ReadCookedDataChunk(blob.Bytes, view, &why))
		{
			return fail(FString::Format("the output of {} is no cooked Header: {}", DescribeId(Ref.Id), why));
		}
		if (view.Header.TypeId != GetCookedTypeId(Material.Name))
		{
			return fail(FString::Format("names a {}, not a material", DescribeCookedType(reflect::CTypeRegistry::Get(), view.Header.TypeId)));
		}
		if (view.Header.TypeVersion != graphics::MaterialTypeVersion || view.Header.SchemaHash != GetCookedHashPrefix(Material.Schema.SchemaHashCook)
			|| view.Payload.size() < 8u)
		{
			return fail(FString::Format("the output of {} is not this build's {} (TypeVersion {}, schema {:016x})", DescribeId(Ref.Id),
				Material.Name, view.Header.TypeVersion, view.Header.SchemaHash));
		}
		const uint64 mask = ReadCookedLe(view.Payload, 0u, 8u);
		if ((mask & ~graphics::MaterialAllLeavesMask) != 0u)
		{
			return fail(FString::Format("the output of {} has a present mask with bits past the {} leaves ({:016x})", DescribeId(Ref.Id),
				graphics::MaterialLeafCount, mask));
		}
		// Its imports as authored, a zero GUID (the base itself) given the base's GUID: under this material it names the base.
		std::vector<SAssetId> imports(view.ImportCount);
		for (uint32 i = 0u; i < view.ImportCount; ++i)
		{
			const SCookedImport import = view.GetImport(i);
			imports[i] = SAssetId { import.Guid.IsValid() ? import.Guid : Ref.Id.Guid, import.SubId };
		}
		const std::span<const uint8> stream = view.Payload.subspan(8u);
		reflect::CDataTree full;
		const uint32 read = reflect::ReadCookedTree(Material.Id, stream, imports, full, reflect::cooked::EVariant::Cook);
		if (read != stream.size() || !full.GetRoot().IsMap())
		{
			return fail(FString::Format("the payload of {} does not read as {}", DescribeId(Ref.Id), Material.Name));
		}
		reflect::CDataTreeBuilder builder;
		CopyDecidedLeaves(full.GetRoot(), mask, builder);
		SDiagnostic error;
		if (!builder.Finish(Out.Tree, &error))
		{
			return fail(FString::Format("its decided leaves could not be kept: {}", error.Message));
		}
		Out.Mask = mask;
		return EBuildResult::Ok;
	}

	SAssetBuilderInfo Info;
};
}


const IAssetBuilder& GetMaterialBuilder () noexcept
{
	static const CMaterialBuilder builder;
	return builder;
}
}
