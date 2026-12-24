#pragma once

#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"
#include "Graphics/Render/MaterialFields.h"


/**
 * The material-use recordings, format v1, and their one reader (AssetManager-Design §14 intro, §14.1, §14.3). While games
 * asked for a material by its path, with a default of their own for the fields its file left out, a scripted run could
 * record every distinct use: which material, who asked, and that default. The migrations that turn such a project's files
 * into documents - material-refs, texture-colorspaces and model-materials - act on the recordings and never on file names
 * alone, since only the caller knew its default. Both templates' recordings are committed as
 * Core-Test/Assets/Golden/MaterialUses-{Blank,Demo}.txt, frozen migration input.
 *
 * A recorded default is read as the migrations' record, SMaterialFields (MaterialFields.h).
 *
 * Core-internal: no game-facing header includes this file, and nothing here is module ABI.
 */
namespace frt::graphics
{
#if FRT_WITH_DEV_TOOLS
/**
 * One recorded use, and format v1 (dev builds only): UTF-8, LF, the header line, then one line per distinct use, sorted by
 * the line's bytes:
 *
 *   # FRT material uses v1
 *   <material GUID, 32 hex, or -> <requested mount path> <standalone | model:<model mount path>#<Assimp index>>
 *       <default hash, 16 hex> <default>
 *
 * (one line, fields separated by one space). The GUID is the one the requested path resolved to (`-`: it resolved to
 * nothing). A path is written plain, or double-quoted when it is empty or holds a space, a `"`, a `\` or a control character
 * (escapes `\"`, `\\` and `\xHH`); a path outside every mount is written as its absolute generic path. `<default>` is the
 * caller's default as a canonical flow map of the 18 authored fields - the canonical emitter's one line, keys in the
 * material document's order (Graphics/Render/MaterialData.h), colours as `[ r, g, b, a ]`, floats the shortest round trip,
 * texture strings exactly as passed (relative to the material's directory, as a model import made them) - and the hash is
 * XXH3-64 of that text. The full default is recorded, not only its hash, because §14.3 step 2 recomputes old(N) from the
 * default each call site passed.
 */
struct SMaterialUse
{
	assets::SGuid Guid;          // not IsValid: `-`, the requested path resolved to nothing
	FString MaterialPath;        // the requested path, as a mount path
	FString ModelPath;           // the model's mount path; empty for a standalone call
	uint32 AssimpIndex = 0u;     // a model call's Assimp material index
	uint64 DefaultHash = 0u;     // hash::Xxh3_64(Default)
	FString Default;             // FormatMaterialDefault of the caller's default

	[[nodiscard]] bool IsStandalone () const noexcept { return ModelPath.IsEmpty(); }
};

// The format's header line, without its LF.
inline constexpr FStringLiteral MaterialUsesHeader = "# FRT material uses v1";

// A default as format v1 holds it: the canonical flow map of its 18 authored fields (decision 36), one line, no LF. Every
// other member of Default (the name, Flags, the shader names, the raster fields) is left out. Empty when a texture string is
// not valid UTF-8, which no line can hold.
[[nodiscard]] FRT_CORE_API FString FormatMaterialDefault (const SMaterialFields& Default);

// Uses as format v1 text: the header, then one line per use in the order given, each ending in LF. What the reader gave,
// written again, is the text it read.
[[nodiscard]] FRT_CORE_API FString FormatMaterialUses (std::span<const SMaterialUse> Uses);

/**
 * The one reader of format v1 (exported for AssetTool): the three migrations (`--material-uses`) and the field-equal check
 * read recordings through it. Text is a whole file; Out gets its uses in file order. Strict: the header line exactly, then
 * lines of exactly the five fields, each default the canonical text of its own fields (FormatMaterialDefault of what it
 * says) and its hash XXH3-64 of that text, the file's lines sorted and distinct, LF only, the last line ending in LF. False,
 * Out empty, with Error naming the first bad line by its number ("line 3: ...").
 */
FRT_CORE_API bool ReadMaterialUses (FStringView Text, std::vector<SMaterialUse>& Out, FString& Error);

// The default a use recorded, as the record of what its caller passed: its 18 authored fields bit for bit, every other
// member SMaterialFields{}'s (SMaterial{}'s). Use must come from ReadMaterialUses (asserted: its default parses).
[[nodiscard]] FRT_CORE_API SMaterialFields MakeRecordedDefault (const SMaterialUse& Use);
#endif
}
