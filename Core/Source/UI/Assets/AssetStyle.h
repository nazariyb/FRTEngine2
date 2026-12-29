#pragma once

#include "imgui.h"

#include "CoreTypes.h"


/**
 * How the editor draws what it says about assets: the colours, glyphs and sizes that all panels share, so that an error looks
 * the same wherever it stands. The word for a glyph stands in its tooltip. The committed fonts have every glyph below.
 */
namespace frt::ui
{
inline constexpr ImVec4 kErrorColor(1.0f, 0.45f, 0.35f, 1.0f);
inline constexpr ImVec4 kWarningColor(1.0f, 0.8f, 0.2f, 1.0f);
inline constexpr ImVec4 kInfoColor(0.65f, 0.65f, 0.65f, 1.0f);
// A value that is not set where it is shown: it comes from a base, the table's Defaults, a rule or the type.
inline constexpr ImVec4 kInheritedColor(0.55f, 0.55f, 0.55f, 1.0f);
// Work that is not over yet: a build that runs, an edit that no file has.
inline constexpr ImVec4 kPendingColor(0.45f, 0.75f, 1.0f, 1.0f);


// A sign in its colour.
struct AssetGlyph_D
{
	const char* Text = "";   // one character, UTF-8
	ImVec4 Color;
};


// ---- the states of an asset, the most important first ----
inline constexpr AssetGlyph_D kFailedGlyph { "\xE2\x9C\x96", kErrorColor };                      // U+2716 heavy multiplication x
inline constexpr AssetGlyph_D kCrashedGlyph { "\xE2\x9B\x94", kErrorColor };                     // U+26D4 no entry
inline constexpr AssetGlyph_D kImporterUnavailableGlyph { "\xF0\x9F\x94\xA7", kWarningColor };   // U+1F527 wrench
inline constexpr AssetGlyph_D kMetaMissingGlyph { "\xE2\x97\x8C", kErrorColor };                 // U+25CC dotted circle
// Problems of which the worst is a warning; an error has kErrorGlyph, and what is only said kInfoGlyph.
inline constexpr AssetGlyph_D kProblemsGlyph { "\xE2\x9A\xA0", kWarningColor };   // U+26A0 warning sign
inline constexpr AssetGlyph_D kBuildingGlyph { "\xE2\x8F\xB3", kPendingColor };   // U+23F3 hourglass
inline constexpr AssetGlyph_D kMetaPendingGlyph { "\xE2\x97\x8C", kInfoColor };   // U+25CC dotted circle
inline constexpr AssetGlyph_D kRedirectedGlyph { "\xE2\x86\xAA", kInfoColor };    // U+21AA rightwards arrow with hook
inline constexpr AssetGlyph_D kUnsavedGlyph { "\xE2\x97\x8F", kPendingColor };    // U+25CF black circle

// ---- severities, in every list ----
inline constexpr AssetGlyph_D kErrorGlyph { "\xE2\x9C\x96", kErrorColor };       // U+2716 heavy multiplication x
inline constexpr AssetGlyph_D kWarningGlyph { "\xE2\x9A\xA0", kWarningColor };   // U+26A0 warning sign
inline constexpr AssetGlyph_D kInfoGlyph { "\xE2\x84\xB9", kInfoColor };         // U+2139 information source

// What clears a value, removes a chip: a button, in the colour of the text around it.
inline constexpr const char* kClearText = "\xE2\x9C\x95";   // U+2715 multiplication x

// ---- sizes, in units of the font's size (ImGui::GetFontSize), so that they follow the scale of the screen and the zoom ----
inline constexpr float kMinTileSize = 4.0f;   // the width of a tile's picture; to the left of it, a list
inline constexpr float kMaxTileSize = 16.0f;
inline constexpr float kSmallTileSize = 7.0f;   // under it a tile has one line for its name and none for its type
inline constexpr float kDialogWidth = 40.0f;    // of a dialog, but at most kMaxDialogShare of the window's
inline constexpr float kMaxDialogShare = 0.9f;
inline constexpr uint32 kMaxDialogLines = 12u;   // a dialog's list scrolls when it is longer
}
