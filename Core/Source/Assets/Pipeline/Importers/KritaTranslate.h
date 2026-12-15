#pragma once

#include <string_view>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/ZipRead.h"
#include "Containers/String.h"


/**
 * The Texture.Krita importer's Translate step (M9c decisions 6 and 8; AssetManager-Design §7.11's Texture.Krita row, §7.12):
 * a `.kra` or `.ora` file is a zip archive whose root `mergedimage.png` is the flattened image (Krita usually stores it;
 * OpenRaster requires it since 0.0.5). The step reads the source whole (the key hashes it anyway), extracts that PNG through
 * the zip reader (Pipeline/ZipRead.h: its CRC-32 checked) and writes it, byte for byte as the archive stores it, as the one
 * value `Image` (Builders/TranslatedImage.h's header, ColorSpace FromSettings), which the record's Texture steps decode with
 * the record's Texture settings (decision 11). So a save that leaves the PNG's bytes as they were - a selection, a guide, a
 * layer rename - stops here: the value is equal and no texture rebuilds. An archive without the entry fails with IMP011; a
 * damaged one with BUILD001. The step's key is the build service's generic Translate key: its row (Translate:Texture.Krita,
 * Assets/BuilderVersions.inl, which lists this file, the zip reader, the CRC and stb_image), the source and the resolved
 * Texture settings. Pure: the importer's Analyze and its file reads are KritaImporter.cpp's, in no row. Any thread.
 */
namespace frt::assets
{
// The row and the TranslateBuilder of Texture.Krita (Pipeline/ImporterTable.cpp).
inline constexpr FStringLiteral KritaTranslateBuilderName = "Translate:Texture.Krita";

// The flattened image's entry name, at the archive's root.
inline constexpr std::string_view KritaMergedImageName = "mergedimage.png";
// The mimetype entry (optional: deflated, empty or not first in some real files) and the two values it may have.
inline constexpr std::string_view KritaMimetypeName = "mimetype";
inline constexpr std::string_view KritaMimetype = "application/x-krita";
inline constexpr std::string_view OpenRasterMimetype = "image/openraster";

// The root `mergedimage.png` of Directory, with OutCount how many it has (more than one is a damaged archive): null when none.
[[nodiscard]] FRT_CORE_API const SZipEntry* FindKritaMergedImage (const SZipDirectory& Directory, uint32& OutCount) noexcept;

/**
 * The Translate step's body (IAssetImporter::Translate of Texture.Krita): the source's merged image into Out's value `Image`.
 * Failed after one diagnostic: IMP011 when the archive has no root mergedimage.png (it vanished since Analyze), BUILD001
 * when the archive is damaged (a directory, a header, a stream, a size or the CRC-32), too large or unsupported.
 */
[[nodiscard]] FRT_CORE_API EBuildResult TranslateKritaImage (IBuildContext& Context, SBuildOutputs& Out);
}
