#pragma once

#include "Assets/AssetRefConst.h"


/**
 * The engine's own assets named from C++ (AssetManager-Design §10.7, §14.6; M6 decision 5; piece K6): FRT_ASSET constants
 * whose GUIDs are the ones the committed metas beside the files hold (Core/Content/<path>.meta). A GUID constant resolves
 * with no lookup; the path is the hint dev builds check once (CAssetManager::Resolve). Moving one of these files keeps the
 * constant working; regenerating its meta does not, so a meta here is never regenerated (Core-Test/Engine/AssetStageTest
 * reads every meta and compares).
 */
namespace frt::assets::builtin
{
// The UI font and its fallbacks (§14.6; UI/ImGuiFonts.h): read through CAssetManager::ReadRaw, all frt.Raw
// (Core/Config/Assets.yml lists /Engine/Fonts/*.{ttf,otf} as Raw).
inline constexpr SAssetRefConst RobotoMediumFont =
	FRT_ASSET("7107a5a99bb64fe0af8476c2c351d63c", "/Engine/Fonts/Roboto-Medium.ttf");
inline constexpr SAssetRefConst NotoSansCjkFont =
	FRT_ASSET("cfe0af3fd0da46f08be5d96628192990", "/Engine/Fonts/NotoSansCJKsc-Medium-Subset.otf");
inline constexpr SAssetRefConst NotoEmojiFont =
	FRT_ASSET("a47af069b21149fb880756c01399bf2a", "/Engine/Fonts/NotoEmoji-Medium-Subset.ttf");
inline constexpr SAssetRefConst NotoSymbolsFont =
	FRT_ASSET("8468e0c3f4d24c9b9a6b135957bca2a7", "/Engine/Fonts/NotoSansSymbols2-Regular-Subset.ttf");

// The primary font first, then the fallbacks in the order they merge into it (UI/ImGuiFonts.cpp).
inline constexpr SAssetRefConst UiFonts[] = { RobotoMediumFont, NotoSansCjkFont, NotoEmojiFont, NotoSymbolsFont };
}
