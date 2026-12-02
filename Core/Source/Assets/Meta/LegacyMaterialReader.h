#pragma once

#include <filesystem>

#include "Core.h"
#include "Containers/String.h"


namespace frt::graphics
{
struct SMaterialFields;
}


/**
 * The legacy material read (AssetManager-Design §14 intro, §14.1; M7 decisions 15, 36, 45; pieces G7 and D7): one
 * `.frtmat.yml` - a v1 key:value file, or v2 or v3 YAML - read over a caller's default exactly as the legacy
 * CMaterialLibrary read it, so that the library and the field golden (Core-Test/Graphics/Golden/MaterialFields.txt, which
 * MaterialFieldGoldenTest writes from this function) shared one code path. Until R7 the library read every material
 * through it; it is the reference reader of both M7 migrations (Meta/MigrateMaterials.h), whose compares hold it against
 * the conversion (Pipeline/Importers/LegacyMaterialTree.h). Since M9a's decision 61 it reads into the migrations' record,
 * SMaterialFields (Graphics/Render/MaterialFields.h), which keeps the raster state's words in enums of its own: the
 * library's runtime bookkeeping (SourcePath, LastWriteTime, Version) is no part of a read, and the file's texture strings
 * stay as written, relative to its folder (ResolveLegacyTexturePath).
 *
 * Since D7 it reads over the tree archive (Reflect/DataTreeArchive.h, CTreeReadArchive over ParseYaml's tree), not
 * yaml-cpp: the YAML text is parsed once by FRT's parser, and numbers are read through std::from_chars (decision 45). It
 * keeps the yaml-cpp reader's meaning wherever the committed materials could tell them apart, and the field golden proves
 * it for every one of them byte for byte: a null (an empty value, `~`, `null`, and the `Null` and `NULL` ParseYaml keeps
 * as text) leaves its field, group or colour component at the default; a group or colour that is no map is skipped; a
 * boolean takes yaml-cpp's words (`y`, `yes`, `true`, `on` and their negatives, all lower case, all upper case or
 * capitalised); a value that cannot be read leaves its field as it was. One deliberate difference: a number yaml-cpp would
 * also take in another spelling (a quoted `"0.5"`, `1.`) is no number to the strict reader, so its field keeps the default;
 * the conversion keeps the same text, which frt.Material's typed read refuses, so a migration refuses such a file alone
 * (as it does one whose boolean is a yaml-cpp word other than true or false) rather than reading it two ways.
 *
 * Dev only (FRT_WITH_DEV_TOOLS) since R7 and D7: R7's façade over the asset stage is the only runtime reader of
 * materials, and only the migrations and the field golden read a legacy file. Main thread: SMaterialFields holds FStrings.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
/**
 * The legacy library's LoadMaterialFromFile read, name and derive steps, without its create and upgrade writes, over the
 * migrations' record (decision 61):
 * 1. Out = Default, every member;
 * 2. the reader picked by the file's content as the library's serializer registry picked it: the YAML reader when the
 *    file's `version` is 2 or 3 (text::GetTextAssetVersionFromText), else the v1 key:value reader when it is 1; its keys
 *    overlay Out;
 * 3. the name, while Out's is still empty, from File's stem (FString::FromPath(File.stem()));
 * 4. the derived state, as the library's UpdateDerivedState: Flags' UseBaseColorTexture exactly when BaseColorTexturePath
 *    is not empty, and bAlphaBlend = bAlphaBlend || AlphaMode == Blend (the library's Version + 1 and its SourcePath are
 *    runtime state the record does not hold).
 * It writes nothing. False, with Error, when no reader takes the file (it is missing, unreadable, or of another version)
 * or the reader refuses it (the YAML is not text FRT's parser reads, or its `version` is not 2 or 3); Out then holds steps
 * 1, 3 and 4 over what was read, which is what the library hands out for such a file.
 */
FRT_CORE_API bool ReadLegacyMaterialFile (const std::filesystem::path& File, const graphics::SMaterialFields& Default,
	graphics::SMaterialFields& Out, FString& Error);

/**
 * ReadLegacyMaterialFile over the file's text already read and decoded (platform::DecodeTextFile, as platform::ReadFileText
 * decodes it), for a caller that holds the bytes it compares and writes (the migrations): File is only the material's path
 * (the stem, the messages), never opened.
 */
FRT_CORE_API bool ReadLegacyMaterialText (FStringView Text, const std::filesystem::path& File, const graphics::SMaterialFields& Default,
	graphics::SMaterialFields& Out, FString& Error);

/**
 * The file a texture string of the legacy material MaterialFile opened, as the legacy runtime joined them
 * (SMaterial::ResolveTexturePath until the v10 bump): empty for an empty string, a relative one against MaterialFile's
 * folder (while MaterialFile is not empty), lexically normal.
 */
[[nodiscard]] FRT_CORE_API std::filesystem::path ResolveLegacyTexturePath (const std::filesystem::path& MaterialFile, FStringView Texture);
}
#endif
