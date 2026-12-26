#pragma once

#include "imgui.h"

#include "CoreTypes.h"


namespace frt::assets
{
struct SAssetId;
}


namespace frt::editor
{
struct EditorContext_H;


/**
 * The pictures of assets that the panels draw: a number of textures of the editor's own, which no streaming budget counts and
 * no capture waits for. A picture is asked of the build service once its asset was on the screen for a moment, so that
 * scrolling past thousands asks for none of them.
 */
class ThumbnailCache_T
{
public:
	// The picture of an asset that is drawn in this frame, square, for ImGui::Image. ImTextureID_Invalid: it is not there yet, or
	// the asset has none, and the icon of its type is drawn.
	[[nodiscard]] ImTextureID Find (const assets::SAssetId& Asset);
	// Once a frame, after the panels: uploads what is ready, and asks for what was on the screen long enough.
	void Draw (const EditorContext_H& Context);
	// Before the build service, the pool and the renderer go (CEditor::ShutDown).
	void ShutDown ();

	// A scripted run asks for no picture, so that none changes what it captures; a step that is about them sets this.
	bool bAskInScriptedRuns = false;
};
}
