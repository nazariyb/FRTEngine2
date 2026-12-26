#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Discovery/Mounts.h"
#include "Containers/String.h"
#include "Graphics/Render/MaterialFields.h"
#include "Graphics/Render/MaterialUseReader.h"


/**
 * The material goldens' one reader and writer (AssetManager-Design §14.1; M7 decisions 9, 36; piece G7): the field golden
 * Core-Test/Graphics/Golden/MaterialFields.txt, which MaterialFieldGoldenTest writes from today's runtime path and every
 * field-equal check compares with (R7a's MaterialFieldEqualTest reuses this file), and the helpers both need: the templates'
 * committed materials and mounts, the recorded uses, texture fields as mount paths.
 *
 * MaterialFields.txt, format v1 (LF; a checkout's CRLF is read as LF, ReadGoldenText):
 *
 *   # FRT material fields v1
 *   # ... (comment lines up to the first blank line)
 *
 *   material <GUID, 32 hex>
 *   use <standalone | model:<model mount path>#<Assimp index> | none>
 *   default <the use's default hash, 16 hex>
 *   file <the material's mount path when the block was written>
 *   DiffuseAlbedo <8 hex> <8 hex> <8 hex> <8 hex> # <r> <g> <b> <a>
 *   BaseColorTexturePath "<mount path, or empty>"
 *   Metallic <8 hex> # <decimal>
 *   ... decision 36's 18 fields in DiffMaterialFields' order, then
 *   Flags <8 hex>
 *
 * one block per (material GUID, use, default hash), blocks sorted by that key and separated by one blank line. A use is a
 * recorded use's caller (the default its call site passed: MakeRecordedDefault), or `none` for a committed material no use
 * records, read over SMaterial{}. Floats are 8 hex digits of their bits, the shortest round-trip decimal in the comment
 * after them; texture fields are double-quoted (escapes `\"`, `\\`, `\xHH`) mount paths of the files the runtime would open
 * (ResolveLegacyTexturePath against the material's file, then the template's mount table); colours four floats. Keyed by GUID,
 * so the renames of `migrate documents` keep it valid (`file` stays the spelling it was written with). Dev builds only, as
 * the recordings' reader it uses.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::test::material_goldens
{
// A block's use for a committed material no recorded use names: its fields over SMaterial{}.
inline constexpr FStringLiteral UnusedMaterial = "none";
// The templates whose content and recordings the goldens cover.
inline constexpr FStringLiteral Templates[] = { "Blank", "Demo" };


struct SMaterialFieldBlock
{
	assets::SGuid Guid;
	FString Use;                        // DescribeCaller of a recorded use, or UnusedMaterial
	uint64 DefaultHash = 0u;            // the use's DefaultHash; UnusedMaterial: XXH3-64 of FormatMaterialDefault(SMaterial{})
	FString File;                       // informative: the material's mount path at writing
	graphics::SMaterialFields Fields;   // decision 36's 18 fields and Flags (texture fields as mount paths); nothing else is read

	// The sort key's comparison: GUID text, then Use, then DefaultHash.
	[[nodiscard]] bool IsBefore (const SMaterialFieldBlock& Other) const;
	[[nodiscard]] bool HasKeyOf (const SMaterialFieldBlock& Other) const;
};


// A use's caller as a block names it: "standalone", or "model:<model mount path>#<Assimp index>".
[[nodiscard]] FString DescribeCaller (const graphics::SMaterialUse& Use);
// The hash a block of UnusedMaterial carries.
[[nodiscard]] uint64 GetUnusedMaterialHash ();

// One block, its lines each ending in LF.
[[nodiscard]] FString FormatMaterialFieldBlock (const SMaterialFieldBlock& Block);
// The whole file: the header and its comment, a blank line, then the blocks in the order given (the caller sorts them).
[[nodiscard]] FString FormatMaterialFields (std::span<const SMaterialFieldBlock> Blocks);
// The one reader: strict (the header, then comments, a blank line, blocks of exactly the lines above in their order,
// sorted and distinct by key, LF only, a final LF). False, Out empty, with Error naming the first bad line by its number.
bool ReadMaterialFields (FStringView Text, std::vector<SMaterialFieldBlock>& Out, FString& Error);

// Core-Test/Graphics/Golden/MaterialFields.txt and Core-Test/Assets/Golden/MaterialUses-<Template>.txt of this checkout.
[[nodiscard]] std::filesystem::path GetMaterialFieldsPath ();
[[nodiscard]] std::filesystem::path GetMaterialUsesPath (FStringView Template);
// A golden's text with any CRLF read as LF (a checkout's core.autocrlf), or nullopt when it cannot be read.
[[nodiscard]] std::optional<FString> ReadGoldenText (const std::filesystem::path& File);

// The mount table of this engine with Templates/<Template> as the project, as its hosts resolve it.
[[nodiscard]] assets::CMountTable ResolveTemplateMounts (FStringView Template);


// A committed material of a template, from its meta (read in place, read-only).
struct SCommittedMaterial
{
	assets::SGuid Guid;
	std::filesystem::path File;
	FString MountPath;
	std::vector<FString> FormerPaths;
};


/**
 * Every material committed under the non-engine mounts of a template's table (ResolveTemplateMounts): each `.frtmat.yml`, and each `.frt` whose header says
 * `$type: frt.Material`, with the GUID and FormerPaths of its meta; sorted by mount path. False with Error for a material
 * without a readable meta.
 */
bool FindCommittedMaterials (const assets::CMountTable& Mounts, std::vector<SCommittedMaterial>& Out, FString& Error);

// Whether File is still a legacy material the legacy runtime reads (a `.frtmat.yml` of version 1, 2 or 3): what the field
// golden is re-derived from, until `migrate material-refs` (C7a) makes it a v4 body.
[[nodiscard]] bool IsLegacyRuntimeMaterial (const std::filesystem::path& File);

// Material's texture fields as the mount paths of the files the legacy runtime opened: ResolveLegacyTexturePath (a relative
// string against MaterialFile, the material's file, an absolute one as it is; SMaterial::ResolveTexturePath until module ABI
// 10) through Mounts; an empty field stays empty. False with Error for a
// texture outside every mount.
bool ToMountTextures (
	graphics::SMaterialFields& Material,
	const std::filesystem::path& MaterialFile,
	const assets::CMountTable& Mounts,
	FString& Error);

// Each GUID's distinct default hashes among Uses, for the rule that a material has at most one (decision 5: the runtime
// that was recorded gave a material the first default it was asked for with).
[[nodiscard]] std::map<assets::SGuid, std::vector<uint64>> CollectDefaultHashes (
	std::span<const graphics::SMaterialUse> Uses);
}
#endif
