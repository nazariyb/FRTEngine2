#include "Assets/Pipeline/Builders/MaterialBuilder.h"

#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/DataAssetBuilder.h"
#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Types/CookedContainer.h"
#include "Graphics/Render/MaterialData.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"


/**
 * The Material builder (MaterialBuilder.h; M7 decisions 12, 13, 49; piece B7; M9a decisions 15-17, piece B9). A builder
 * source (Assets/BuilderVersions.inl, the Material row): a pure function of what it reads through IBuildContext, so
 * Tools/Lint/CheckPipeline.py passes over it. It shares the DataAsset builder's reading and cooking (data_build:
 * ReadDocumentTree, ResolveTextReferences, CImportTable, WriteHeaderChunk), so a material document cooks as a data asset
 * document does; what it adds is the present mask, `base:` and a model's `material:` sub-assets.
 *
 * Build, on a worker, never creating a typed instance (M6 decision 15):
 * 1. the type through GetType("frt.Material") - a recorded Schema input, so the DDC key follows the type's cook SchemaHash
 *    and DefaultsHash (the build service keys data assets' schemas in their StaticKey; a material's enters as this input);
 * 2. the document: a `.frt` parsed (ReadDocumentTree), whose `$type` must be frt.Material (TYPE001). A Material.Legacy
 *    `.frtmat.yml` is never built: that importer names no build since piece C7d (decision 15), which deleted the legacy
 *    input this builder had until then (ConvertLegacyMaterialTree with ResolvePath as the resolver, a Build:Path input per
 *    legacy texture path);
 * 3. `base:` (a reserved root key, decision 14: `{ $asset, sub?, path? }`): GetUpstream(base, "Header") - NotReady returns
 *    NeedInputs, and the scheduler restarts the step once the base built; the base's Header must be a frt.Material of this
 *    build's TypeVersion and cook schema; its payload's mask and stream read back with reflect::ReadCookedTree (the base's
 *    self-imports given its GUID) and pruned to the leaves its mask decides. A base may be a model's `material:` sub-asset
 *    (M9a decision 17): asked for by its own id, never through SubAssets.Remap (M9a decision 16), so a document that is its
 *    model's Remap target names the imported material, not itself;
 * 4. WriteCookedFromTree over [GetDefaultsTree(frt.Material), base, document] (the C++ defaults layer is the walker's), so
 *    a document key overrides the base per leaf and a null or `~` group tombstones the base's values for that group (they
 *    take the C++ defaults: orchestrator decision after S0); the import table (CImportTable) over the merged layers, so the
 *    base's texture imports that survive merge into the output's;
 * 5. the payload: u64 PresentMask = the base's mask | ComputeMaterialPresentMask(document), then the stream; the Header:
 *    TypeVersion MaterialTypeVersion, TypeId = XXH3_64("frt.Material"), the cook SchemaHash's first 8 bytes, LayoutHash 0.
 * A model's `material:` sub-asset (M9a decision 17; the importer's GetBuilds names this builder for it) takes steps 2'-4'
 * instead of 2-4, and never reads its source (the model's file):
 * 2'. the intermediate: GetIntermediate("Intermediate") - the Upstream value of the record's own Translate step, by
 *     content (NotReady returns NeedInputs) - read with ReadModelIntermediate; the material is the one whose label's
 *     sub-id (MakeSubId) is the sub-asset's;
 * 3'. its description as a frt.Material tree, as a document would state it: the factors (each scalar float in its
 *     shortest round-trip text, each colour channel in its exact value's, so the stream holds Translate's bits; see
 *     WriteColour), the alpha mode by frt.AlphaMode's name, and each slot's texture through ModelTextureSlots'
 *     variant-first rule (M9a decision 15), or, for a slot whose intermediate names a label (FRMI v2, M9c decision 47: an
 *     embedded image), that sub-asset of the slot's file alone; normal.scale and occlusion.strength, which the glTF import
 *     never reads, are the C++ defaults' layer;
 * 4'. WriteCookedFromTree over [GetDefaultsTree(frt.Material), the description], the import table over the description;
 *     the payload's mask is every leaf (MaterialAllLeavesMask, §14.1): an imported material decides all of them, so a
 *     document whose base it is only changes what it states itself.
 * Problems are Reported with their field path (`base`, a field's); a `base:` that cannot be used is BUILD001 (decision 13):
 * one that names nothing (the build service records the absent asset, so the material builds again once it appears), one
 * that names a sub-asset its asset does not have (a `material:` label the glTF no longer has: "names no sub-asset <label>
 * of <model>", M9a decision 16), a base whose output is no frt.Material, a sub-asset of another kind than `material:` or
 * one named by its native id (`sub: $<hex>`, which says nothing of its kind; both refused before anything is asked for),
 * and a base whose output the build service cannot hand over (built in memory only, which the service reports itself, or
 * gone from the DDC: the BUILD001 then says it is the consequence). A cycle is the scheduler's. A model material whose
 * intermediate the build service cannot hand over fails with the service's BUILD001 (its own error, the consequence, has
 * no code); one whose intermediate does not read, or describes no material (or two) of the sub-asset's label, is BUILD001.
 */
namespace frt::assets
{
namespace
{
using reflect::CDataTreeBuilder;
using reflect::EScalarStyle;
using reflect::HDataNode;

constexpr FStringLiteral BaseKey = "base";
constexpr FStringLiteral MaterialSubPrefix = "material:";

/**
 * The intermediate's texture slots (EModelMaterialSlot order) as frt.Material fields, each with the colour-space variant the
 * GPU scene claims that slot's texture in (M8 decision 10: base colour and emissive Srgb, normal Normal, metallic-roughness
 * Linear). The variant labels are TextureVariantLabel's (Assets/Types/TextureTypes.h), spelled here so the Material row
 * globs no texture code; MaterialFromModelTest checks them, and the spaces, against TextureVariantLabel and the scene's
 * slots (Assets/Meta/MigrateTextures.h, MaterialTextureSlots). Occlusion is claimed in no space (the GPU scene has no
 * occlusion slot), so its texture is the main asset.
 */
struct SModelTextureSlot
{
	FStringLiteral Group;     // the field's group map; empty for a root field
	FStringLiteral Key;
	FStringLiteral Variant;   // the sub-asset label tried first; empty: the main asset only
};

constexpr SModelTextureSlot ModelTextureSlots[ModelMaterialSlotCount] = {
	{ "albedo", "texture", "variant:Srgb" },
	{ "normal", "texture", "variant:Normal" },
	{ "", "metallicRoughnessTexture", "variant:Linear" },
	{ "emissive", "texture", "variant:Srgb" },
	{ "occlusion", "texture", "" },
};
static_assert(static_cast<uint32>(EModelMaterialSlot::BaseColor) == 0u && static_cast<uint32>(EModelMaterialSlot::Normal) == 1u
	&& static_cast<uint32>(EModelMaterialSlot::MetallicRoughness) == 2u && static_cast<uint32>(EModelMaterialSlot::Emissive) == 3u
	&& static_cast<uint32>(EModelMaterialSlot::Occlusion) == 4u && ModelMaterialSlotCount == 5u, "ModelTextureSlots' order");

// The intermediate stores graphics::EAlphaMode's values (ModelIntermediate.h).
[[nodiscard]] constexpr graphics::EAlphaMode ToAlphaMode (EModelAlphaMode Mode) noexcept
{
	switch (Mode)
	{
	case EModelAlphaMode::Mask: return graphics::EAlphaMode::Mask;
	case EModelAlphaMode::Blend: return graphics::EAlphaMode::Blend;
	case EModelAlphaMode::Opaque:
	default: return graphics::EAlphaMode::Opaque;
	}
}

// frt.AlphaMode's name for Mode (its reflected entry, so the tree spells it as a document does); empty when none has it.
[[nodiscard]] FStringView AlphaModeName (const reflect::CTypeRegistry& Types, EModelAlphaMode Mode) noexcept
{
	const reflect::TypeId type = Types.Find(reflect::TTypeTraits<graphics::EAlphaMode>::Name).Type;
	const reflect::STypeInfo* const info = type != reflect::InvalidTypeId ? Types.Get(type) : nullptr;
	if (info != nullptr)
	{
		for (const reflect::SEnumEntryInfo& entry : info->EnumEntries)
		{
			if (entry.Value == static_cast<int64>(ToAlphaMode(Mode)))
			{
				return entry.Name;
			}
		}
	}
	return {};
}

// A float field's text: the shortest that reads back as the same float (Reflect/CanonicalEmitter.h), which a float
// field's reader parses straight from the text (Reflect/KindConversion.cpp), so every float comes back bit for bit.
void WriteNumber (CDataTreeBuilder& Builder, float Value)
{
	FString text;
	reflect::AppendCanonicalNumber(text, Value);
	Builder.Scalar(text.View(), EScalarStyle::Plain, 0u, 0u);
}

/**
 * A colour field: SColor's `[r, g, b, a]`, each channel in the shortest text of its exact value as a double. SColor's
 * reader (Reflect/CustomOps.h, ReadFloatSequence) parses a channel as a double and narrows it, so a float's own shortest
 * text rounds twice and misses a few floats: 0x15ae43fd ("7.038531e-26") and its negative read back one ulp up. The
 * double's text names the float's value itself, which both roundings keep (a float field's reader would get the same
 * float from it too). The text is never written anywhere: only the cooked floats are.
 */
void WriteColour (CDataTreeBuilder& Builder, FStringView Key, float R, float G, float B, float A)
{
	Builder.Key(Key, 0u, 0u);
	Builder.BeginSequence(0u, 0u, reflect::ECollectionStyle::Flow);
	for (const float channel : { R, G, B, A })
	{
		FString text;
		reflect::AppendCanonicalNumber(text, static_cast<double>(channel));
		Builder.Scalar(text.View(), EScalarStyle::Plain, 0u, 0u);
	}
	Builder.End();
}

void WriteNumberField (CDataTreeBuilder& Builder, FStringView Key, float Value)
{
	Builder.Key(Key, 0u, 0u);
	WriteNumber(Builder, Value);
}

/**
 * A slot's texture under Key (M9a decision 15; M8 decision 10's variant-first rule): the slot's variant of the texture at
 * MountPath when its record has one, else its main asset, each probe an IBuildContext::ResolvePath - a recorded Build:Path
 * input, so a texture or variant that appears or goes rebuilds the material - written as `{ $asset, sub?, path }`; a null
 * when no record answers (an image no importer claims, a file gone), which renders the factors alone, as today's texture
 * manager did for a file it could not load, and is no error. An empty MountPath is no texture in the slot and asks nothing.
 * A slot with a Label (FRMI v2, M9c decision 47: an embedded image, the model's own `image:<label>` entry) names that
 * sub-asset alone - ResolvePath(MountPath, Label), with no variant probe - written as `{ $asset, sub: image:<label>, path }`.
 */
void WriteSlotTexture (IBuildContext& Context, CDataTreeBuilder& Builder, FStringView Key, FStringView MountPath, FStringView Label,
	FStringView Variant)
{
	Builder.Key(Key, 0u, 0u);
	SAssetId id;
	FStringView label;
	if (!MountPath.IsEmpty() && !Label.IsEmpty())
	{
		id = Context.ResolvePath(MountPath, Label);
		label = Label;
	}
	else
	{
		if (!MountPath.IsEmpty() && !Variant.IsEmpty())
		{
			id = Context.ResolvePath(MountPath, Variant);
			label = Variant;
		}
		if (!MountPath.IsEmpty() && !id.IsValid())
		{
			id = Context.ResolvePath(MountPath, FStringView());
			label = {};
		}
	}
	if (!id.IsValid())
	{
		Builder.Null(0u, 0u);
		return;
	}
	SArchiveRef ref;
	ref.Id = id;
	// The label as text when it gives the id; any other sub-asset by its native id (`sub: $<hex>`).
	ref.Sub = id.SubId != 0u && !label.IsEmpty() && MakeSubId(label) == id.SubId ? FString(label) : FString();
	// The hint is for people and is never cooked; one the reference writer would refuse is left out.
	ref.Path = IsWellFormedMountPath(MountPath) ? FString(MountPath) : FString();
	FString error;
	if (!reflect::WriteAssetRefNode(Builder, ref, &error))
	{
		Builder.Fail(FString::Format("the texture {} is no reference the tree can hold: {}", MountPath, error).View(), 0u, 0u);
	}
}

// Material's description as a frt.Material tree (step 3' above), in descriptor order.
void WriteModelMaterialTree (IBuildContext& Context, const reflect::CTypeRegistry& Types, const SModelMaterial& Material,
	CDataTreeBuilder& Builder)
{
	const auto slot = [&] (EModelMaterialSlot Slot)
	{
		const uint32 index = static_cast<uint32>(Slot);
		WriteSlotTexture(Context, Builder, ModelTextureSlots[index].Key, Material.SlotMountPaths[index].View(), Material.SlotLabels[index].View(),
			ModelTextureSlots[index].Variant);
	};
	Builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Block);

	Builder.Key("albedo", 0u, 0u);
	Builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Block);
	WriteColour(Builder, "color", Material.BaseColor[0], Material.BaseColor[1], Material.BaseColor[2], Material.BaseColor[3]);
	slot(EModelMaterialSlot::BaseColor);
	Builder.End();

	WriteNumberField(Builder, "metallic", Material.Metallic);
	WriteNumberField(Builder, "roughness", Material.Roughness);

	Builder.Key("emissive", 0u, 0u);
	Builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Block);
	WriteColour(Builder, "color", Material.Emissive[0], Material.Emissive[1], Material.Emissive[2], 1.0f);
	WriteNumberField(Builder, "intensity", Material.EmissiveIntensity);
	slot(EModelMaterialSlot::Emissive);
	Builder.End();

	slot(EModelMaterialSlot::MetallicRoughness);

	// normal.scale and occlusion.strength: the C++ defaults' layer (the glTF import never reads them).
	Builder.Key("normal", 0u, 0u);
	Builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Block);
	slot(EModelMaterialSlot::Normal);
	Builder.End();
	Builder.Key("occlusion", 0u, 0u);
	Builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Block);
	slot(EModelMaterialSlot::Occlusion);
	Builder.End();

	Builder.Key("alpha", 0u, 0u);
	Builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Block);
	Builder.Key("mode", 0u, 0u);
	const FStringView mode = AlphaModeName(Types, Material.AlphaMode);
	if (mode.IsEmpty())
	{
		Builder.Fail("frt.AlphaMode has no entry for the intermediate's alpha mode", 0u, 0u);
	}
	Builder.Scalar(mode, EScalarStyle::Plain, 0u, 0u);
	WriteNumberField(Builder, "cutoff", Material.AlphaCutoff);
	Builder.End();

	Builder.Key("doubleSided", 0u, 0u);
	Builder.Scalar(Material.bDoubleSided ? FStringView("true") : FStringView("false"), EScalarStyle::Plain, 0u, 0u);

	Builder.Key("specular", 0u, 0u);
	Builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Block);
	WriteNumberField(Builder, "factor", Material.SpecularFactor);
	WriteNumberField(Builder, "ior", Material.Ior);
	WriteNumberField(Builder, "transmission", Material.Transmission);
	Builder.End();

	Builder.End();
}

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
		if (asset.Id.SubId != 0u)
		{
			// A frt.Material sub-asset is a model's `material:` entry: a document is always a main asset.
			return BuildModelMaterial(Context, *info, Out);
		}

		// 2. The document.
		reflect::CDataTree document;
		if (!data_build::ReadDocumentTree(Context, type, document))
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
	// Steps 2'-4' (see the file's comment): a model's `material:` sub-asset, from its record's intermediate.
	static EBuildResult BuildModelMaterial (IBuildContext& Context, const reflect::STypeInfo& Material, SBuildOutputs& Out)
	{
		const SBuildAssetInfo& asset = Context.GetAsset();
		SBlobView blob;
		switch (Context.GetIntermediate(ModelIntermediateValue, blob))
		{
		case EInputResult::Ok:
			break;
		case EInputResult::NotReady:
			return EBuildResult::NeedInputs;
		case EInputResult::Missing:
			// The build service reports a record whose importer has no Translate step with its own BUILD001 (the contract of
			// IBuildContext::GetIntermediate); a Translate step that wrote no such value it records without a report. This
			// error is the consequence, so it has no code: one cause, one BUILD001.
			data_build::Report(Context, ESeverity::Error, 0u, FString::Format("a model material is built from its model's intermediate, "
				"and this record has none: its importer has no Translate step (the build service's BUILD001 names it), or that step "
				"wrote no '{}' value", ModelIntermediateValue));
			return EBuildResult::Failed;
		case EInputResult::Failed:
		default:
			// A Translate step built in memory only (the service reports it, with BUILD001), or its DDC record gone or damaged
			// (the service repairs it and runs this step again). A Translate step that failed never gets here: the scheduler
			// fails the steps that need it first. The consequence again, without a code.
			data_build::Report(Context, ESeverity::Error, 0u, FString("a model material is built from its model's intermediate, which "
				"this build cannot read: its Translate step was built in memory only (the build service's BUILD001 names it) or its "
				"output is gone from the DDC"));
			return EBuildResult::Failed;
		}
		SModelIntermediate intermediate;
		FString why;
		if (!ReadModelIntermediate(blob.Bytes, intermediate, why))
		{
			data_build::Report(Context, ESeverity::Error, Build001, FString::Format("its model's intermediate does not read: {}", why));
			return EBuildResult::Failed;
		}
		const SModelMaterial* material = nullptr;
		uint32 matches = 0u;
		FString labels;
		for (const SModelMaterial& candidate : intermediate.Materials)
		{
			labels.AppendFormat("{}{}", labels.IsEmpty() ? "" : ", ", candidate.Label);
			if (MakeSubId(candidate.Label.View()) == asset.Id.SubId)
			{
				material = material != nullptr ? material : &candidate;
				++matches;
			}
		}
		if (matches != 1u)
		{
			data_build::Report(Context, ESeverity::Error, Build001, matches == 0u
				? FString::Format("its model's intermediate describes no material of this sub-asset's label (sub-id {:016x}; it describes {})",
					asset.Id.SubId, labels.IsEmpty() ? FStringView("none") : labels.View())
				: FString::Format("its model's intermediate describes {} materials labelled {}", matches, material->Label));
			return EBuildResult::Failed;
		}
		if (Context.IsCancelled())
		{
			return EBuildResult::Cancelled;
		}

		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		CDataTreeBuilder builder;
		WriteModelMaterialTree(Context, types, *material, builder);
		reflect::CDataTree description;
		SDiagnostic error;
		if (!builder.Finish(description, &error))
		{
			data_build::Report(Context, ESeverity::Error, Build001, FString::Format("the description of {} does not make a {} tree: {}",
				material->Label, Material.Name, error.Message));
			return EBuildResult::Failed;
		}
		const HDataNode layers[] = { description.GetRoot() };
		reflect::SWalkOptions options;
		options.Subject = asset.MountPath;
		data_build::CImportTable imports(Context, description.GetRoot());
		std::vector<uint8> payload;
		AppendCookedLe(payload, graphics::MaterialAllLeavesMask, 8u);
		reflect::SWalkReport walk;
		const bool bCooked = reflect::WriteCookedFromTree(Material.Id, layers, imports, payload, reflect::cooked::EVariant::Cook, options, &walk);
		if (!data_build::ReportWalk(Context, walk) || !bCooked || imports.HasErrors())
		{
			if (!walk.HasErrors() && !imports.HasErrors())
			{
				data_build::Report(Context, ESeverity::Error, 0u, FString::Format("the material {} does not cook as {}", material->Label, Material.Name));
			}
			return EBuildResult::Failed;
		}
		data_build::WriteHeaderChunk(graphics::MaterialTypeVersion, Material.Name, GetCookedHashPrefix(Material.Schema.SchemaHashCook), 0u,
			imports.GetImports(), payload, Out.Add("Header"));
		return EBuildResult::Ok;
	}

	/**
	 * The root `base:` as a reference (decision 14): `{ $asset, sub?, path? }` or null (no base). A malformed map, a text
	 * form or a row reference is DATA009. A sub-asset is a base when its label says it is a model's `material:` entry
	 * (built from the model's intermediate, M9a decision 17). Any other is BUILD001, refused before anything is asked for:
	 * a sub-asset of another kind (`mesh:`, `image:`, a texture's `variant:`), and one named by its native id (`sub:
	 * $<hex>`), whose kind the builder cannot tell - asked for, an external `image:` entry (no build) would fail in the
	 * scheduler with no code and no field path, and a `mesh:` one, or an embedded image's entry (M9c decision 45), would build
	 * an unrelated mesh or texture first. Canonical writers
	 * spell a sub-asset by its label whenever the label gives its id, so only a hand-written base meets this.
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
		if (!Out.IsNull() && Out.Id.SubId != 0u && Out.Sub.IsEmpty())
		{
			data_build::Report(Context, ESeverity::Error, Build001, FString::Format("base: names the sub-asset {} by its native id, which "
				"does not say it is a material: name a model's material by its label (sub: \"material:<label>\")", DescribeId(Out.Id)),
				BaseKey, Node);
			return EBuildResult::Failed;
		}
		if (!Out.IsNull() && Out.Id.SubId != 0u && !Out.Sub.View().StartsWith(MaterialSubPrefix))
		{
			data_build::Report(Context, ESeverity::Error, Build001, FString::Format("base: names the sub-asset {} ({}), not a material",
				DescribeId(Out.Id), Out.Sub), BaseKey, Node);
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
			if (Ref.Id.SubId != 0u)
			{
				// No record has the sub-asset (ReadBaseReference let only a `material:` label through): a label the model's
				// source no longer has (renamed or gone; REF005 and SubAssets.Renamed arrive with M11's Confirm rename, M9a
				// decision 16), or a model that went.
				data_build::Report(Context, ESeverity::Error, Build001, FString::Format("base: names no sub-asset {} of {} (path hint {})",
					Ref.Sub, Ref.Id.Guid.ToString(), Ref.Path.IsEmpty() ? FStringView("none") : Ref.Path.View()), BaseKey);
				return EBuildResult::Failed;
			}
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
