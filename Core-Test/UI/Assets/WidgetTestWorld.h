#pragma once

// The small project of BrowsingTestWorld.h, and in front of it a window with widgets, a person's mouse, and a clipboard that
// is not the machine's. Not for Headless builds, which have no ImGui, nor for Release, which has no such widgets.
#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)

#include <gtest/gtest.h>

#include <functional>
#include <unordered_map>
#include <utility>

#include "Assets/Browsing/BrowsingTestWorld.h"
#include "UI/ImGuiTestUtils.h"

#include "Assets/Browsing/AssetSelection.h"
#include "Containers/String.h"


namespace frt::test
{
struct WidgetTestWorld_T : browsing::BrowsingWorld_T
{
	WidgetTestWorld_T ()
	{
		CountFramesApart();
		ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
		platform.Platform_ClipboardUserData = this;
		platform.Platform_SetClipboardTextFn = [] (ImGuiContext* Context, const char* Text)
		{
			static_cast<WidgetTestWorld_T*>(Context->PlatformIO.Platform_ClipboardUserData)->Clipboard = FString(Text);
		};
		platform.Platform_GetClipboardTextFn = [] (ImGuiContext* Context)
		{
			return static_cast<WidgetTestWorld_T*>(Context->PlatformIO.Platform_ClipboardUserData)->Clipboard.CStr();
		};
		ImGui::GetIO().AddMousePosEvent(kNowhere, kNowhere);
	}

	// The tiles keep the number of the frame in which a drag ended, for Esc then clears no selection. A later test has a
	// frame of the same number, with another Esc in it: so the frames of these tests have numbers of their own.
	static void CountFramesApart ()
	{
		static int gWorlds = 0;
		ImGuiContext& context = *ImGui::GetCurrentContext();
		context.FrameCount = ++gWorlds * 100'000;
		context.FrameCountEnded = context.FrameCount;
		context.FrameCountPlatformEnded = context.FrameCount;
		context.FrameCountRendered = context.FrameCount;
	}

	// Frames as the editor has them: first what was selected, then what is drawn.
	void Run (uint32 Count = 1u)
	{
		for (uint32 i = 0u; i < Count; ++i)
		{
			(void)Selection.ApplyPending();
			Frames.Run([this]
			{
				Places.clear();
				ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
				ImGui::SetNextWindowSize(ImVec2(1000.0f, 850.0f));
				ImGui::Begin("Панель", nullptr, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoTitleBar);
				DrawContent();
				ImGui::End();
			});
		}
	}

	// ---- for what is drawn: where the last item stands ----
	void Note (FStringView Name) { Places[FString(Name)] = GImGui->LastItemData.Rect; }

	[[nodiscard]] ImRect PlaceOf (FStringView Name) const
	{
		const auto found = Places.find(FString(Name));
		EXPECT_NE(found, Places.end()) << FString(Name).CStr();
		return found != Places.end() ? found->second : ImRect();
	}

	// ---- a person's hands ----
	void MoveTo (ImVec2 Place)
	{
		ImGui::GetIO().AddMousePosEvent(Place.x, Place.y);
		Run(3u);   // ImGui takes one event after the other, and an item with others over it a frame to notice the mouse
	}

	// Near the left end, where a line has its name and no button.
	void MoveTo (FStringView Name)
	{
		const ImRect place = PlaceOf(Name);
		MoveTo(ImVec2(place.Min.x + 12.0f, place.GetCenter().y));
	}

	void Hold (bool bDown)
	{
		ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, bDown);
		Run();
	}

	void Click (FStringView Name)
	{
		MoveTo(Name);
		Hold(true);
		Hold(false);
		Run();
	}

	void ClickRight (FStringView Name)
	{
		MoveTo(Name);
		ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Right, true);
		Run();
		ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Right, false);
		Run(2u);
	}

	void Click (ImVec2 Place)
	{
		MoveTo(Place);
		Hold(true);
		Hold(false);
		Run();
	}

	// So that the next click is not the second one of a double click.
	void Wait () { Run(30u); }

	void Drag (FStringView From, FStringView To)
	{
		MoveTo(From);
		Hold(true);
		const ImVec2 at = ImGui::GetIO().MousePos;
		MoveTo(ImVec2(at.x + 20.0f, at.y + 5.0f));
		MoveTo(To);
		Run();
	}

	void Press (ImGuiKey Key, ImGuiKey Modifier = ImGuiKey_None)
	{
		if (Modifier != ImGuiKey_None)
		{
			ImGui::GetIO().AddKeyEvent(Modifier, true);
		}
		ImGui::GetIO().AddKeyEvent(Key, true);
		Run(2u);
		ImGui::GetIO().AddKeyEvent(Key, false);
		if (Modifier != ImGuiKey_None)
		{
			ImGui::GetIO().AddKeyEvent(Modifier, false);
		}
		Run(2u);
	}

	void Type (const char* Text)
	{
		ImGui::GetIO().AddInputCharactersUTF8(Text);
		Run(2u);
	}

	[[nodiscard]] std::vector<FString> SelectedNames () const
	{
		std::vector<FString> names;
		for (const assets::SelectionEntry_D& entry : Selection.GetEntries())
		{
			names.push_back(entry.Asset.IsValid() ? NameOf(entry.Asset) : entry.Path);
		}
		return names;
	}

	// The text of a frame, as it is drawn.
	[[nodiscard]] FString Read ()
	{
		FString text;
		const std::function<void()> content = std::exchange(DrawContent, [] {});
		DrawContent = [&]
		{
			ImGui::LogToBuffer();
			content();
			text = FString(GImGui->LogBuffer.c_str());
			ImGui::LogFinish();
		};
		Run();
		DrawContent = content;
		return text;
	}

	static constexpr float kNowhere = -4000.0f;

	ImGuiFrames_T Frames;
	assets::AssetSelection_T Selection;
	std::function<void()> DrawContent = [] {};
	FString Clipboard;


	struct NameHasher_T
	{
		[[nodiscard]] size_t operator() (const FString& Name) const noexcept { return Name.GetHash(); }
	};


	std::unordered_map<FString, ImRect, NameHasher_T> Places;
};
}

#endif
