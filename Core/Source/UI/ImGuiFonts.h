#pragma once

#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetRefConst.h"
#include "Containers/String.h"


struct ImFont;
struct ImFontAtlas;


namespace frt::assets
{
class CAssetManager;
}


namespace frt::ui
{
// One font file for CFontSet::AddTo: the name ImGui shows for it (its file name, as AddFontFromFileTTF names a font) and
// its bytes; empty Bytes: the file is missing.
struct SFontFile
{
	FString Name;
	std::vector<uint8> Bytes;
};


/**
 * The UI font: Roboto Medium (Latin, Greek, Cyrillic) with fallbacks merged into the same ImFont
 * for what it lacks - Noto Sans CJK (ideographs, kana, Hangul, and the symbols of the CJK
 * character sets), Noto Emoji (monochrome) and Noto Sans Symbols 2. Text in any mix of scripts
 * draws with the one font. The files are in the engine's Content/Fonts; README.md there lists
 * what each covers and how the fallbacks were cut down to it (Tools/Fonts/SubsetFonts.py).
 *
 * They are assets (frt.Raw, assets::builtin::UiFonts; design 14.6): the UI reads each through
 * CAssetManager::ReadRaw - the DDC's value in dev, the cooked chunk in a package - and keeps its
 * copy here, so it holds no asset reference and a font's asset reload never moves memory ImGui
 * reads. No file is opened by path.
 *
 * ImGui 1.92 rasterises a glyph the first time it is drawn, at the size it is drawn, so the
 * fallbacks cost what their files hold in memory (about 7.5 MB, kept here), not atlas space.
 *
 * Every fallback is drawn at the em size the primary font has: ImGui sizes each source by its own
 * line height (hhea ascender - descender, stbtt_ScaleForPixelHeight), and Noto Sans CJK's is 1.45
 * em where Roboto's is 1.17, so at the same size its ideographs would come out a fifth too small.
 *
 * Headless builds have no ImGui: these are declared there, but defined only where ImGui is.
 */
class FRT_CORE_API CFontSet
{
public:
	// Adds the font to Atlas at SizePixels and returns it: the atlas's default font if it is the first. Files[0] is the
	// primary, the rest merge into it in order. A missing fallback is left out; without the primary it is ImGui's
	// built-in font (ASCII). The bytes stay here, where the atlas reads them until it is destroyed.
	ImFont* AddTo (ImFontAtlas& Atlas, std::vector<SFontFile> Files, float SizePixels);
	// Fonts (the primary first, then the fallbacks in merge order: assets::builtin::UiFonts) each read through
	// Assets.ReadRaw, a synchronous load (the caller's loading phase makes it no gameplay sync load), then added as above,
	// each named by the last segment of its path. A font that does not read is missing (ReadRaw's load logged why).
	ImFont* AddTo (
		ImFontAtlas& Atlas,
		assets::CAssetManager& Assets,
		std::span<const assets::SAssetRefConst> Fonts,
		float SizePixels);

	// Frees the font files, which the atlas reads until it is destroyed.
	void Release ();

	// Bytes read: the files the atlas holds on to.
	size_t GetMemoryBytes () const;

private:
	ImFont* AddFile (ImFontAtlas& Atlas, const FString& Name, std::vector<uint8> Bytes, float SizePixels, bool bMerge);

	std::vector<std::vector<uint8>> FontData;
};


// A TrueType / OpenType file's line height in ems, (hhea ascender - descender) / head unitsPerEm:
// what ImGui's rasteriser (stb_truetype) divides a font's size by to scale it. 0 if the file has
// no such tables.
FRT_CORE_API float GetLineHeightInEms (std::span<const uint8> FontFile);
}
