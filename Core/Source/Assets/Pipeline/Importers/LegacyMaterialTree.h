#pragma once

#include <optional>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Functional/FunctionRef.h"
#include "Reflect/DataTree.h"


/**
 * The one legacy material reader (AssetManager-Design §14.1, §14.8; M7 decisions 15, 16; piece L7): a `.frtmat.yml`'s
 * tree - v1 key:value (importers::ReadKeyValueTree), v2 and v3 YAML, or the v4 body under a legacy header (decision 16) -
 * converted to the v4 frt.Material tree. Its callers: Material.Legacy's Analyze (no resolver) and both migrations (the
 * registry's path index); the Material builder called it too (IBuildContext::ResolvePath as the resolver) until piece
 * C7d deleted the builder's legacy input. Pure and worker-safe: no TArray, TRefShared, std::filesystem, paths:: or
 * config, as Tools/Lint/CheckPipeline.py checked while its source was among the Material builder's.
 *
 * The conversion: `$type: frt.Material` and `$version: 4` first; `version:` and `name:` removed (the name returned);
 * `shaders`, `depth`, `cull` and `blend` (v1 `alpha_blend`) dropped, with bBlendEnabled when the dropped value was true;
 * colour maps become `[r, g, b, a]` sequences, a missing component taking the field's C++ default component (albedo
 * White, emissive Black: alpha 1 in both), each completed field listed; alpha-mode words lower-cased; a texture `""`
 * becomes a present null; a non-empty texture path, resolved against the material's directory by mount-path arithmetic,
 * becomes `{ $asset, path }` through the resolver - a present null plus a legacy reference when the resolver finds
 * nothing, and with no resolver a legacy reference only (left out of the tree); a path that names no file under a mount
 * (a drive, a rooted path, a '..' above the mount root) is never given to the resolver and is that legacy reference with
 * an empty MountPath. Only the references not converted are returned. In v2 and v3 a null (an empty value, `~`,
 * `null`, `Null`, `NULL`) decides nothing, as the runtime's reader skipped it and kept the caller's value: its key is
 * left out (a null colour component is a missing one); the v4 body's null is a present null (§6.5) and stays. The v4
 * body may carry the document's own `$type: frt.Material` and `$version: 4` (EmitDocument's first lines): they are the
 * ones the conversion writes. Keys keep their source text, so floats parse once, through from_chars, when the tree is
 * read. Refused (Error set, Tree empty): an unknown version, a malformed colour, a texture value that is not a string, a
 * v4 body's `$type` or `$version` that names another type or version.
 */
namespace frt::assets
{
// A texture path the conversion did not turn into a reference: the field, the texture's mount path, and the path as the
// file wrote it at its position there (the importer's REF007 and warnings point at the value, as before M7).
struct SLegacyTextureRef
{
	FString FieldPath;   // "albedo.texture"
	FString MountPath;   // resolved against the material's directory ("/Project/Textures/Rock.png"); empty when the
	                     // path names no file under a mount (a drive, a rooted path, a '..' above the mount root)
	FString Text;        // the path as written ("Textures\Rock.png")
	uint32 Line = 0u;    // the value's position in the legacy tree (0: unknown)
	uint32 Column = 0u;
};

struct SLegacyMaterialRead
{
	reflect::CDataTree Tree;                    // the v4 tree; empty when refused
	FString Name;                               // the legacy `name:`, for the migration's report (empty: none)
	int32 Version = 0;                          // the legacy version read (1-4)
	std::vector<SLegacyTextureRef> LegacyRefs;  // for the importer's Build|Path edges and REF007, the migration's refusals
	std::vector<FString> CompletedColours;      // field paths of the colours a missing component was completed in
	bool bBlendEnabled = false;                 // a dropped `blend.enable` (v1 `alpha_blend`) was true
	bool bHasComments = false;                  // the source has a comment (HasLegacyMaterialComments of its bytes)
	std::optional<SDiagnostic> Error;           // refused: why (Subject the material's mount path, FieldPath when a field)
};

// Analyze's form: no resolver, every non-empty texture path returned as a legacy reference and left out of the tree.
[[nodiscard]] FRT_CORE_API SLegacyMaterialRead ConvertLegacyMaterialTree (const reflect::CDataTree& Legacy,
	FStringView MaterialMountPath);

// The builder's and the migrations' form: Resolver maps a texture's mount path to its GUID (nullopt: nothing there).
[[nodiscard]] FRT_CORE_API SLegacyMaterialRead ConvertLegacyMaterialTree (const reflect::CDataTree& Legacy,
	FStringView MaterialMountPath, TFunctionRef<std::optional<SGuid> (FStringView MountPath)> Resolver);

// The raw bytes' comment scan the conversion cannot do over a tree: a `#` outside a quoted scalar that starts a comment.
// Callers set SLegacyMaterialRead::bHasComments from it (the migrations refuse a file with comments).
[[nodiscard]] FRT_CORE_API bool HasLegacyMaterialComments (FStringView Text) noexcept;
}
