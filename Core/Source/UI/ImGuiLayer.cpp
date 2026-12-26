#include "UI/ImGuiLayer.h"

#if !defined(FRT_HEADLESS)

#include <cmath>
#include <optional>

#include "imgui.h"
#include "backends/imgui_impl_win32.h"

#include "Window.h"
#include "Assets/BuiltinAssets.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Containers/String.h"
#include "Graphics/Render/Renderer.h"
#include "Input/InputSystem.h"
#include "Math/MathUtility.h"
#include "Platform/Platform.h"


namespace frt
{
namespace
{
constexpr float ZoomMin = 0.4f;
constexpr float ZoomMax = 3.0f;
constexpr float ZoomStepPerNotch = 1.1f;
}


struct CImGuiLayer::SImpl
{
	ImGuiStyle UnscaledStyle;   // reference style at scale 1.0, untinted
};


void CImGuiLayer::StartUp (
	CWindow& InWindow,
	graphics::CRenderer& InRenderer,
	assets::CAssetManager& Assets,
	const std::filesystem::path& InIniPath)
{
	frt_assert(!bStarted);
	Window = &InWindow;
	Impl = new SImpl();

	IMGUI_CHECKVERSION();
	ImGui::CreateContext();

	ImGuiIO& io = ImGui::GetIO();
	io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
	io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
	io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
	IniPath = InIniPath;
	bIniLoaded = false;
	if (!IniPath.empty())
	{
		// Read and written by this layer (BeginFrame, SaveIniFile).
		io.IniFilename = nullptr;
	}

	// UI font, CJK, emoji and symbols included (ui::CFontSet). The size given here becomes
	// style.FontSizeBase; the scale factors set by ApplyStyle() are applied on top of it, and 1.92
	// re-rasterises per size, so zoomed text stays sharp. The fonts are assets read through ReadRaw
	// (design 14.6) in the UI's start-up loading phase (§8.11): each LoadNow waits for its own record
	// while a cold registry's initial scan still runs (M6 decision 52), so the default font is never
	// taken for timing.
	{
		assets::SLoadingPhaseScope phase = Assets.GetStreamableManager().BeginLoadingPhase("UI start-up");
		Fonts.AddTo(*io.Fonts, Assets, assets::builtin::UiFonts, 16.0f);
	}

	Impl->UnscaledStyle = ImGui::GetStyle();

	ImGui_ImplWin32_Init(Window->GetHandle());

	// The renderer draws the UI (CRenderer::InitUi): before the first NewFrame, which must see that it renders ImGui's
	// textures (RendererHasTextures).
	Renderer = &InRenderer;
	InRenderer.InitUi();
	bStarted = true;
}

void CImGuiLayer::ShutDown ()
{
	if (!bStarted)
	{
		return;
	}
	// The layout as it is now, as DestroyContext writes it when ImGui owns the file: a change
	// made in the last seconds has not been saved yet.
	if (bIniLoaded)
	{
		SaveIniFile();
	}
	// The engine has flushed first. The renderer's releases of the UI's textures and buffers, slots included, are
	// deferred to the renderer's own flush, as the renderer goes after this layer; ImGui's textures are left destroyed.
	Renderer->ShutdownUi();
	Renderer = nullptr;
	ImGui_ImplWin32_Shutdown();
	ImGui::DestroyContext();
	Fonts.Release();
	delete Impl;
	Impl = nullptr;
	bStarted = false;
}

void CImGuiLayer::DisableIniFile ()
{
	IniPath.clear();
	ImGui::GetIO().IniFilename = nullptr;
}

void CImGuiLayer::SaveIniFile ()
{
	ImGui::GetIO().WantSaveIniSettings = false;
	if (IniPath.empty())
	{
		return;
	}
	size_t size = 0u;
	const char* text = ImGui::SaveIniSettingsToMemory(&size);
	platform::WriteFileText(IniPath, FStringView(text, size));
}

void CImGuiLayer::ApplyStyle (float DpiScale)
{
	const float wantedScale = ScaleOverride > 0.0f ? ScaleOverride : Zoom * DpiScale;
	const bool bTintChanged = Tint[0] != TintApplied[0] || Tint[1] != TintApplied[1] || Tint[2] != TintApplied[2];
	if (wantedScale == ScaleApplied && !bTintChanged)
	{
		return;
	}

	ImGuiStyle& style = ImGui::GetStyle();
	style = Impl->UnscaledStyle;
	if (Tint[0] != 1.0f || Tint[1] != 1.0f || Tint[2] != 1.0f)
	{
		for (const ImGuiCol col : {
			ImGuiCol_WindowBg, ImGuiCol_ChildBg, ImGuiCol_PopupBg, ImGuiCol_MenuBarBg, ImGuiCol_TitleBg,
			ImGuiCol_TitleBgActive, ImGuiCol_TitleBgCollapsed, ImGuiCol_Tab, ImGuiCol_TabHovered,
			ImGuiCol_TabSelected, ImGuiCol_TabDimmed, ImGuiCol_TabDimmedSelected, ImGuiCol_DockingEmptyBg
		})
		{
			ImVec4& c = style.Colors[col];
			c.x *= Tint[0];
			c.y *= Tint[1];
			c.z *= Tint[2];
		}
	}
	style.ScaleAllSizes(wantedScale);
	style.FontScaleMain = wantedScale;

	ScaleApplied = wantedScale;
	TintApplied[0] = Tint[0];
	TintApplied[1] = Tint[1];
	TintApplied[2] = Tint[2];
}

void CImGuiLayer::BeginFrame (const input::CInputSystem& Input)
{
	// Ctrl+Wheel zooms the whole UI. ImGui ignores the wheel while Ctrl is held (UpdateMouseWheel
	// bails unless io.FontAllowUserScaling), so no window scrolls underneath.
	const bool bCtrlDown = Input.IsKeyDown(input::KeyCode::LeftCtrl) || Input.IsKeyDown(input::KeyCode::RightCtrl);
	if (bCtrlDown)
	{
		const float wheel = Input.GetMouseWheelDelta();
		if (wheel != 0.0f)
		{
			Zoom = math::Clamp(Zoom * std::pow(ZoomStepPerNotch, wheel), ZoomMin, ZoomMax);
		}
	}

	// The monitor scale is re-queried every frame, so moving the window to a differently scaled
	// monitor needs no extra plumbing. Before NewFrame, which resolves font size and metrics.
	ApplyStyle(ImGui_ImplWin32_GetDpiScaleForHwnd(Window->GetHandle()));

	// The layout is read before the first frame, as ImGui reads its own file: until then the
	// file can still be turned off (DisableIniFile).
	if (!bIniLoaded)
	{
		if (!IniPath.empty())
		{
			if (const std::optional<FString> text = platform::ReadFileText(IniPath))
			{
				ImGui::LoadIniSettingsFromMemory(text->GetData(), text->Len());
			}
		}
		bIniLoaded = true;
	}

	ImGui_ImplWin32_NewFrame();
	ImGui::NewFrame();

	// NewFrame asks for a save a few seconds after the layout last changed (io.IniSavingRate).
	if (ImGui::GetIO().WantSaveIniSettings)
	{
		SaveIniFile();
	}
}

void CImGuiLayer::Render (graphics::CRenderer& InRenderer)
{
	frt_assert(&InRenderer == Renderer);
	ImGui::Render();
	// After BeginUiPass (Engine.cpp's order), into the current back buffer.
	InRenderer.RenderUi(*ImGui::GetDrawData());
}

void CImGuiLayer::EndFrameWithoutRender ()
{
	ImGui::EndFrame();
}

void CImGuiLayer::SetTint (float R, float G, float B)
{
	Tint[0] = R;
	Tint[1] = G;
	Tint[2] = B;
}
}

#endif   // !FRT_HEADLESS
