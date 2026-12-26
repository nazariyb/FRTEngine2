#pragma once

#include <optional>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/Types/TextureTypes.h"
#include "Containers/String.h"
#include "Graphics/Render/MaterialData.h"
#include "Reflect/TypeDesc.h"


/**
 * `migrate texture-colorspaces` (AssetManager-Design §14.2, §14.8 step 4; M8 decisions 26-28; piece T8): each used
 * texture's colour space from how the root's materials use it, written into its `.meta` (`Settings.ColorSpace`, and
 * `Settings.Variants` for a texture used in two or more spaces), one step of the migrate table (Migrations.h: the
 * `texture-colorspaces` step's Run), run per repository root, dev only.
 *
 * Per root it refuses, writing nothing, while the root's Schemas/Migrations.yml does not record `material-refs` or any
 * REF007 (a legacy texture reference) remains in its mounts. `--material-uses` stays optional (M9a decision 41): a root with
 * glTF models is no longer refused without it, since their imported materials' textures are read from the glTFs (c).
 *
 * Uses, each a texture at a slot's space (EnsureMaterial's table: albedo and emissive Srgb, metallic-roughness Linear,
 * normal Normal; occlusion has no slot and decides nothing):
 * (a) every texture field of every frt.Material document of the root (a `.frt`, or a `.frtmat.yml` at the legacy header's
 *     version 4) whose `$asset` reference is non-null, in the document's effective tree: per slot the field of the first
 *     document along its `base:` chain that decides the leaf, as the Material builder merges them. A field documents
 *     inherit is a use of each of them and of the base that holds it (each claims it at run time), so with three
 *     children it counts four times; a rewrite it needs is the base's. A document whose chain cannot be read counts its
 *     own fields alone (a warning); a base of another root whose field must change aborts the root. A `base:` naming a
 *     model material ends the chain with every leaf decided; its slots are counted in (c) once for the model;
 * (b) with `--material-uses`, every recorded use (ReadMaterialUses, MakeRecordedDefault: the migrations' record,
 *     SMaterialFields, M9a decision 61) whose material is in the root or
 *     missing (`-`, or a GUID no record has now): each texture leaf the material asset leaves undecided - its present
 *     mask through its `base:` chain - whose default string is non-empty, anchored against the requested path's folder by
 *     AnchorTextureMountPath (Assets/MountPaths.h);
 * (c) every texture slot of every material with a build (Assimp imports it and Analyze declares its label) in each
 *     Model.Gltf record of the root (M9a decision 41). ParseGltfJson reads the model's JSON through cgltf as Analyze does.
 *     Each slot's texture supplies an image URI, resolved to a texture record by M9a decision 15's registry probe: the URI
 *     as written, then with its URI escapes decoded. An unreadable model is refused, leaving the step unrecorded.
 * A use of a texture of another root is that root's (each root migrates with its own recordings).
 *
 * Per texture: one space - its meta's `Settings.ColorSpace` is written where the effective space (rules plus meta,
 * ResolveTextureSpaces) differs; two or more - the main space is the effective one if used, else the most used (ties
 * Srgb, Linear, Normal), written likewise, and `Settings.Variants` lists the other used spaces together with any variant
 * the texture already has (enum order; a person's variant is kept, never one equal to the main space). Every document
 * field whose reference does not claim the asset built in its slot's space - the main asset for the main space, else
 * `sub: "variant:<Space>"` - is rewritten to claim it, through EmitDocument (DocumentWriters.h names this writer); a
 * default-string or glTF-slot use needs no edit (the GPU scene and the model's built material claim the variant by slot
 * space, falling back to the main asset). A document
 * whose field must change and cannot be rewritten (a `.frtmat.yml`: `migrate documents` first; a newer build's, TYPE005;
 * one left for a person; one past the op journal's step) aborts the root, since a texture's meta and the fields that claim
 * it go together. A used texture with no meta is refused (META001 first), as is one whose meta cannot be rewritten
 * (broken, a newer format) or sets a colour space per target; the other textures are still migrated, and the step is not
 * recorded.
 *
 * Before anything is written the plan is checked per use: the effective spaces each planned meta gives (ResolveFile over
 * it), and the reference each planned document holds as its emitted bytes read back, must make the asset that use claims
 * be built in the use's space; any other outcome aborts the root (SMigrateResult::Error, nothing written). The metas and
 * documents are written as one journalled op of the root's writer (RunAssetOp: one CheckOut of every file), then scanned
 * again; `--dry-run` writes nothing and prints the plan; a second run changes nothing. The dispatcher records
 * `texture-colorspaces` once the step is complete (nothing refused, no error).
 */
namespace frt::assets
{
class CRulesEngine;
struct SAssetMeta;


/**
 * The GPU scene's texture slots (EnsureMaterial, M8 decision 10), in its claim order, with the space each claims and the
 * leaf's key path in a material document: what makes a texture field a use of a space, for the migration and MIG002.
 * Occlusion has no slot, so it is not here: it decides nothing.
 */
struct SMaterialTextureSlot
{
	graphics::EMaterialLeaf Leaf;
	ETextureColorSpace Space;
	FStringLiteral Path;
};


inline constexpr SMaterialTextureSlot MaterialTextureSlots[] = {
	{ graphics::EMaterialLeaf::AlbedoTexture, ETextureColorSpace::Srgb, "albedo.texture" },
	{ graphics::EMaterialLeaf::NormalTexture, ETextureColorSpace::Normal, "normal.texture" },
	{ graphics::EMaterialLeaf::MetallicRoughnessTexture, ETextureColorSpace::Linear, "metallicRoughnessTexture" },
	{ graphics::EMaterialLeaf::EmissiveTexture, ETextureColorSpace::Srgb, "emissive.texture" },
};

// The colour-space variant a reference's sub-id names (MakeSubId of "variant:<Space>"); nullopt for the main asset (0)
// and for any other sub-asset.
[[nodiscard]] FRT_CORE_API std::optional<ETextureColorSpace> FindTextureVariantOfSubId (uint64 SubId) noexcept;


/**
 * The colour spaces a texture is built in: its main asset's (the effective `Settings.ColorSpace`) and its variants' (the
 * effective `Settings.Variants`, ParseTextureVariants against Main, in enum order). VariantsError: Variants does not parse
 * (the importer's Analyze error, M8 decision 26), and Variants is empty.
 */
struct STextureSpaces
{
	ETextureColorSpace Main = ETextureColorSpace::Srgb;
	std::vector<ETextureColorSpace> Variants;
	FString VariantsError;
};


/**
 * The effective spaces of the texture at TextureMountPath, as the build service resolves its settings (importer default <
 * rules < Meta; null Meta: the file has none): Rules' scope of its folder, ResolveFile with Type (the record's reflected
 * type, for Type selectors) and Meta. With no target, as the build does: Rules is the registry's engine, whose Target is
 * empty in every host (AssetRegistry.h), and the build service resolves a texture's settings through that same engine
 * (BuildService.cpp, ResolveSettings; its own target goes only into the DDC key and the step), so a `Targets` block of a
 * rule or a meta reaches neither the built texture nor this. nullopt when the rules give the file no importer of
 * frt.TextureSettings.
 * Shared by the migration and `validate`'s MIG002 colour-space pattern (Validation.h), compiled into every configuration.
 * Reads the folders' rule files the rules engine has not read yet; any thread the rules engine allows.
 */
[[nodiscard]] FRT_CORE_API std::optional<STextureSpaces> ResolveTextureSpaces (
	const CRulesEngine& Rules,
	FStringView TextureMountPath,
	reflect::TypeId Type,
	const SAssetMeta* Meta);

#if FRT_WITH_DEV_TOOLS
[[nodiscard]] FRT_CORE_API SMigrateResult MigrateTextureColorSpaces (const SMigrateContext& Context);

/**
 * Core-Test only (the plan check's seam, M8 decision 27's compare): from this call the plan check takes every asset a use
 * of the texture at TextureMountPath claims as built in the space after the one the plan gives it (Srgb, Linear, Normal,
 * then Srgb again), so a test sees a mismatch abort the root before any write; an empty path puts the check back. Main
 * thread, while no migration runs; never called by engine code.
 */
FRT_CORE_API void SetTextureColorSpaceMismatchForTest (FStringView TextureMountPath);
#endif
}
