#pragma once

// Dear ImGui in a test without a device: a context of the test's own, frames of it, and a person's hands. Not for Headless
// builds, which have no ImGui.
#if !defined(FRT_HEADLESS)

#include <string_view>

#include "imgui.h"
#include "imgui_internal.h"

#include "CoreTypes.h"


namespace frt::test
{
// An ImGui context with its font atlas built (no renderer: draw data is made and dropped), current while it lives. The
// keyboard moves the focus, as in the engine.
class ImGuiFrames_T
{
public:
	ImGuiFrames_T ()
		: Previous(ImGui::GetCurrentContext())
		, Context(ImGui::CreateContext())
	{
		ImGui::SetCurrentContext(Context);
		ImGuiIO& io = ImGui::GetIO();
		io.DisplaySize = ImVec2(1280.0f, 900.0f);
		io.DeltaTime = 1.0f / 60.0f;
		io.IniFilename = nullptr;
		io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
		unsigned char* pixels = nullptr;
		int width = 0;
		int height = 0;
		io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
	}

	~ImGuiFrames_T ()
	{
		ImGui::DestroyContext(Context);
		ImGui::SetCurrentContext(Previous);
	}

	ImGuiFrames_T (const ImGuiFrames_T&) = delete;
	ImGuiFrames_T& operator= (const ImGuiFrames_T&) = delete;

	// Count frames of what DrawFrame draws.
	template <typename TDraw>
	void Run (TDraw&& DrawFrame, uint32 Count = 1u)
	{
		for (uint32 i = 0u; i < Count; ++i)
		{
			ImGui::NewFrame();
			DrawFrame();
			ImGui::Render();
		}
	}

	// Presses Key and lets it go, over two frames, and lets a third one pass.
	template <typename TDraw>
	void Press (ImGuiKey Key, TDraw&& DrawFrame)
	{
		ImGui::GetIO().AddKeyEvent(Key, true);
		Run(DrawFrame);
		ImGui::GetIO().AddKeyEvent(Key, false);
		Run(DrawFrame, 2u);
	}

	// Types Text into whatever takes it.
	template <typename TDraw>
	void Type (const char* Text, TDraw&& DrawFrame)
	{
		ImGui::GetIO().AddInputCharactersUTF8(Text);
		Run(DrawFrame, 2u);
	}

	// Presses the item of this id as the keyboard would, wherever the focus is.
	template <typename TDraw>
	void Activate (ImGuiID Id, TDraw&& DrawFrame)
	{
		ImGui::ActivateItemByID(Id);
		Run(DrawFrame, 3u);
	}

private:
	ImGuiContext* Previous = nullptr;
	ImGuiContext* Context = nullptr;
};
}

#endif
