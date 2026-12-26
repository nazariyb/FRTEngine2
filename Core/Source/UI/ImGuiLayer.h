#pragma once

#include <filesystem>

#include "Core.h"
#include "CoreTypes.h"
#include "UI/ImGuiFonts.h"


namespace frt
{
class CWindow;
}


namespace frt::assets
{
class CAssetManager;
}


namespace frt::graphics
{
class CRenderer;
}


namespace frt::input
{
class CInputSystem;
}


namespace frt
{
/**
 * The Dear ImGui context and its Win32 backend: the engine's immediate-mode UI layer. The renderer
 * draws it (CRenderer::InitUi, RenderUi and ShutdownUi, through ui::CImGuiRenderer on nvrhi).
 *
 * UI scale is user zoom (Ctrl+Wheel) times the monitor DPI scale, applied to fonts
 * (style.FontScaleMain - 1.92 rasterises on demand, so it stays crisp) and to metrics
 * (ScaleAllSizes). ScaleAllSizes is not idempotent, so every change rebuilds the live style from
 * an unscaled copy - which is also where a tint (the editor's play-mode cue) is applied.
 * Font atlas and user textures live in the renderer's bindless table, so view textures are
 * sampled straight from their bindless SRVs: an ImGui texture id is a bindless slot + 1.
 */
class FRT_CORE_API CImGuiLayer
{
public:
	CImGuiLayer () = default;
	CImGuiLayer (const CImGuiLayer&) = delete;
	CImGuiLayer& operator= (const CImGuiLayer&) = delete;

	// IniPath: where the layout is kept; empty = imgui.ini in the working directory. InRenderer draws the UI from
	// here to ShutDown. The fonts come from Assets (ui::CFontSet: the engine's font assets through ReadRaw, in the UI's
	// start-up loading phase, design 14.6, M6 decision 52), which keeps no reference to them.
	void StartUp (
		CWindow& Window,
		graphics::CRenderer& InRenderer,
		assets::CAssetManager& Assets,
		const std::filesystem::path& IniPath);
	void ShutDown ();

	// No layout file from now on: none is written, and none is read if the first frame has not
	// begun yet (the file is read then, as ImGui does). For scripted runs and screens without a
	// layout: they start from the default and leave the user's alone.
	void DisableIniFile ();

	// Ctrl+Wheel zoom from this frame's input, then NewFrame.
	void BeginFrame (const input::CInputSystem& Input);
	// Draws the frame's UI into the current back buffer (CRenderer::RenderUi). InRenderer: StartUp's.
	void Render (graphics::CRenderer& InRenderer);
	// Closes a frame that will not be rendered (nothing to present to).
	void EndFrameWithoutRender ();

	// Multiplies the window, title, menu and tab colours (1,1,1 = none). Applied from the next
	// frame on.
	void SetTint (float R, float G, float B);

	// From the next frame on this scale (1 = 100 %) instead of the zoom times the monitor's; 0: as they say. For pictures of a
	// scale that no monitor here has.
	void SetScaleOverride (float Scale) { ScaleOverride = Scale; }

	float GetScale () const { return ScaleApplied; }

private:
	void ApplyStyle (float DpiScale);
	void SaveIniFile ();

	CWindow* Window = nullptr;
	graphics::CRenderer* Renderer = nullptr;   // StartUp's, which draws the UI and releases its renderer at ShutDown
	// The layout goes through memory (LoadIniSettingsFromMemory / SaveIniSettingsToMemory), not
	// ImGui's own file functions: they take the path as UTF-8 text, which cannot spell every name
	// Windows allows (an unpaired surrogate becomes U+FFFD).
	std::filesystem::path IniPath;
	bool bIniLoaded = false;   // the first frame has read the layout (or there was none)
	ui::CFontSet Fonts;        // the atlas reads the fonts' bytes from here until ShutDown
	float Zoom = 1.0f;
	float ScaleOverride = 0.0f;
	float ScaleApplied = 0.0f;
	float Tint[3] = { 1.0f, 1.0f, 1.0f };
	float TintApplied[3] = { 1.0f, 1.0f, 1.0f };
	bool bStarted = false;
	struct SImpl;
	SImpl* Impl = nullptr;   // the unscaled style (keeps imgui.h out of this header)
};
}
