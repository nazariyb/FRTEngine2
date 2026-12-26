#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <vector>

#include "BuildConfig.h"
#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Types/TextureTypes.h"


/**
 * What the three texture importers share (M9c decision 12): Texture (`.png`, `.jpg`, `.jpeg`, `.tga`, `.bmp`), Texture.Psd
 * (`.psd`) and Texture.Krita (`.kra`, `.ora`) all take frt.TextureSettings and make the same record - the header facts
 * Width, Height, Channels and HasAlpha, one `variant:<Space>` sub-asset per name of Settings.Variants, and the Texture
 * builder for the image and each variant - so every `Texture/*` preset, `For: Texture` setting and meta texture setting
 * applies to all three alike. Moved from TextureImporter.cpp's anonymous namespace, unchanged in what the Texture importer
 * records. Also the one PNG-header reader of the engine (GetImageInfo: a `.png`, and a Krita file's merged PNG, decision 7).
 * Analyze code, in no builder row. Any thread.
 */
namespace frt::assets::importers
{
// An image's header facts as stb_image counts them: 1 grey, 2 grey + alpha, 3 RGB, 4 RGBA (a palette with transparency 4).
struct SImageInfo
{
	int Width = 0;
	int Height = 0;
	int Channels = 0;
};


// The header facts of Bytes (a whole image or its first bytes) through stbi_info_from_memory, a PNG once CheckPngChunks
// (Pipeline/Builders/TextureKernel.h) passed its chunks up to its image data; nullopt when there are none.
[[nodiscard]] FRT_CORE_API std::optional<SImageInfo> GetImageInfo (std::span<const uint8> Bytes) noexcept;
// The same with OutError saying why there are none: the check's words or stb's. Core's own.
[[nodiscard]] std::optional<SImageInfo> GetImageInfo (std::span<const uint8> Bytes, FString& OutError) noexcept;
// The same of the first Bytes of a file of FileBytes: OutFinal says that the check refused the file for what no longer read
// of it can change (a chunk past the file's end, a critical chunk stb does not know). Core's own.
[[nodiscard]] std::optional<SImageInfo> GetImageInfo (
	std::span<const uint8> Bytes,
	uint64 FileBytes,
	FString& OutError,
	bool& OutFinal) noexcept;

// Whether a prefix GetImageInfo found no header in may hold one further on: a JPEG (its SOF after large APP segments - an
// EXIF thumbnail, an ICC profile) or a PNG (a paletted one's PLTE / tRNS after large ancillary chunks). Anything else fails
// from its prefix.
[[nodiscard]] FRT_CORE_API bool MayNeedMoreThanThePrefix (std::span<const uint8> Prefix) noexcept;

/**
 * The texture's variants (M8 decision 26): Settings.Variants parsed against the main ColorSpace (ParseTextureVariants, the
 * one parser) into OutVariants, in enum order. False after one error naming the setting, its value and where it is set (the
 * resolver's provenance, else the file's meta at the key's line): the file is not analyzed. No settings resolved (a test
 * calling Analyze directly): the type's defaults, no variant.
 */
bool ReadTextureVariants (
	const SAnalyzeInput& In,
	const SResolvedSettings& Settings,
	SAnalyzeResult& Out,
	std::vector<ETextureColorSpace>& OutVariants);

// Out's record of a texture: the tags Width, Height, Channels and HasAlpha (in that order), then one frt.Texture sub-entry
// `variant:<Space>` per space of Variants.
void AddTextureRecord (
	SAnalyzeResult& Out,
	int64 Width,
	int64 Height,
	int64 Channels,
	bool bHasAlpha,
	std::span<const ETextureColorSpace> Variants);

// The Texture builder for the image (SubId 0) and for each `variant:<Space>` sub-asset of Analysis (M8 decisions 22, 26):
// every one a step of its own, built in its own space. A sub-entry of another label names no build.
void GetTextureBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out);

#if FRT_WITH_DEV_TOOLS
/**
 * Core-Test: Hook runs inside the Texture.Krita importer's ranged-read helper (KritaImporter.cpp, which has no header of its
 * own; decision 6) before each of its reads but the first, with the file and the read's index (1 for the second), so a test
 * can rewrite the file between the tail read and the entry read; null removes it. Set while no Analyze runs.
 */
FRT_CORE_API void SetKritaReadHookForTest (void (*Hook)(const std::filesystem::path& File, uint32 Read));
/**
 * Core-Test: the same for the Texture.Psd importer's ranged reads (PsdImporter.cpp): Hook runs before each read but the
 * first, so a test can rewrite or cut the file between the first 64 KiB and a field past them. Set while no Analyze runs.
 */
FRT_CORE_API void SetPsdReadHookForTest (void (*Hook)(const std::filesystem::path& File, uint32 Read));
#endif
}
