#pragma once

#include <filesystem>

#include "Core.h"
#include "Containers/String.h"


namespace frt::graphics
{
struct SMaterial;
}


/**
 * The legacy material read (AssetManager-Design §14 intro, §14.1; M7 decisions 15, 36; piece G7): one `.frtmat.yml` - a
 * v1 key:value file, or v2 or v3 YAML - read over a caller's default exactly as the legacy CMaterialLibrary reads it, so
 * that the library and the field golden (Core-Test/Graphics/Golden/MaterialFields.txt, which MaterialFieldGoldenTest
 * writes from this function) share one code path. Until R7 the library reads every material through it; from D7 it is the
 * reference reader of both M7 migrations, rewritten over DataTreeArchive.
 *
 * Compiled into every configuration until D7 (the legacy library reads materials in Release until R7); D7 makes it dev
 * only. Main thread: SMaterial holds FStrings.
 */
namespace frt::assets
{
/**
 * Today's LoadMaterialFromFile read, name and derive steps, without its create and upgrade writes:
 * 1. Out = Default, every member, then Out.SourcePath = File;
 * 2. the reader picked by the file's content as CSerializerRegistry::PickReader picks the library's: the YAML reader
 *    (graphics::CMaterialYamlSerializer) when the file's `version` is 2 or 3, else the v1 key:value reader
 *    (graphics::CMaterialLegacyTextSerializer) when it is 1; its keys overlay Out;
 * 3. the name, while Out's is still empty, from File's stem (FString::FromPath(File.stem()));
 * 4. the derived state, as the library's UpdateDerivedState: Flags' UseBaseColorTexture exactly when BaseColorTexturePath
 *    is not empty, bAlphaBlend = bAlphaBlend || AlphaMode == Blend, and Version + 1.
 * It writes nothing and does not read LastWriteTime (the library takes it after its own writes). False, with Error, when no
 * reader takes the file (it is missing, unreadable, or of another version) or the reader refuses it; Out then holds steps
 * 1, 3 and 4 over what was read, which is what the library hands out for such a file.
 */
FRT_CORE_API bool ReadLegacyMaterialFile (const std::filesystem::path& File, const graphics::SMaterial& Default,
	graphics::SMaterial& Out, FString& Error);
}
