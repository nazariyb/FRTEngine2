#pragma once

// A person at the Content Browser: what the mouse and the keyboard do to its tiles, rows, menus and buttons, whatever project
// and whatever commands stand behind it. Not for Headless builds, nor for Release (WidgetTestWorld.h).
#include "UI/Assets/WidgetTestWorld.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)

#include <functional>
#include <optional>
#include <vector>

#include "Assets/Browsing/EditorAssetState.h"
#include "Assets/Registry/RegistryView.h"
#include "UI/Assets/AssetBrowser.h"


namespace frt::test
{
using Names_T = std::vector<FString>;


struct BrowserHands_A : WidgetTestWorld_T
{
	explicit BrowserHands_A (jobs::CWorkerPool* Pool = nullptr)
		: Browser(nullptr, Pool)
	{}

	virtual void WithHost (const std::function<void(const ui::AssetBrowserHost_H&)>& Use) = 0;

	// A key of the browser's, between two frames as the editor gives it.
	void Do (assets::BrowserAction_E Action)
	{
		WithHost([&] (const ui::AssetBrowserHost_H& Host) { Browser.Do(Action, Host); });
		Run(3u);
	}

	void GoTo (FStringView Folder, FStringView Text = {})
	{
		WithHost([&] (const ui::AssetBrowserHost_H& Host) { Browser.GoTo(Folder, Text, Host); });
		Run(3u);
	}

	// ---- where things are ----
	[[nodiscard]] assets::SelectionEntry_D At (FStringView Path) const
	{
		return View().FindFolder(Path) ? assets::SelectionEntry_D { {}, FString(Path) } : EntryOf(Path);
	}

	[[nodiscard]] ImVec2 TileAt (FStringView Path) const
	{
		const std::optional<ImVec4> rect = Browser.GetPane().FindItem(At(Path));
		EXPECT_TRUE(rect) << FString(Path).CStr();
		return rect ? ImVec2(rect->x + 15.0f, rect->y + 15.0f) : ImVec2(kNowhere, kNowhere);
	}

	[[nodiscard]] ImVec2 RowAt (FStringView Folder) const
	{
		const std::optional<ImVec4> rect = Browser.GetTree().FindRow(Folder);
		EXPECT_TRUE(rect) << FString(Folder).CStr();
		return rect ? ImVec2(rect->z - 8.0f, (rect->y + rect->w) * 0.5f) : ImVec2(kNowhere, kNowhere);
	}

	void ClickOn (ImVec2 Point)
	{
		MoveTo(Point);
		Hold(true);
		Hold(false);
		Run();
		Wait();
	}

	void ClickRightOn (ImVec2 Point)
	{
		MoveTo(Point);
		for (const bool bDown : { true, false })
		{
			ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Right, bDown);
			Run();
		}
		Run(2u);
	}

	void DoubleClickOn (ImVec2 Point)
	{
		MoveTo(Point);
		for (uint32 i = 0u; i < 2u; ++i)
		{
			Hold(true);
			Hold(false);
		}
		Run(3u);
	}

	// What the keyboard does to an entry of the menu that was opened last. Under: what it is a part of (ImGui::PushID).
	void Choose (const char* Label, const char* Under = nullptr)
	{
		const ImVector<ImGuiPopupData>& menus = ImGui::GetCurrentContext()->OpenPopupStack;
		ASSERT_FALSE(menus.empty()) << Label;
		ASSERT_NE(menus.back().Window, nullptr) << Label;
		ImGuiWindow& menu = *menus.back().Window;
		const ImGuiID id = Under != nullptr ? ImHashStr(Label, 0u, menu.GetID(Under)) : menu.GetID(Label);
		ImGui::ActivateItemByID(ImHashStr("", 0u, id));
		Run(3u);
	}

	// Child: a part of the name of the child window that has the button; null: the browser's own.
	void PressButton (const char* Label, const char* Child = nullptr)
	{
		for (ImGuiWindow* const window : ImGui::GetCurrentContext()->Windows)
		{
			const FStringView name = window->Name;
			if (window->Active && (Child != nullptr ? name.Contains(Child) : name == "Панель"))
			{
				ImGui::ActivateItemByID(window->GetID(Label));
			}
		}
		Run(3u);
	}

	// In a window so wide.
	void MakeNarrow (float Width)
	{
		DrawContent = [this, Width]
		{
			if (ImGui::BeginChild("narrow", ImVec2(Width, 0.0f)))
			{
				WithHost([this] (const ui::AssetBrowserHost_H& Host) { Browser.Draw(Host); });
			}
			ImGui::EndChild();
		};
		Run(4u);
	}

	void ClickWith (ImGuiKey Modifier, ImVec2 Point)
	{
		ImGui::GetIO().AddKeyEvent(Modifier, true);
		ClickOn(Point);
		ImGui::GetIO().AddKeyEvent(Modifier, false);
		Run(2u);
	}

	// The button is down at the end, over To.
	void BeginDrag (ImVec2 From, ImVec2 To)
	{
		MoveTo(From);
		Hold(true);
		MoveTo(ImVec2(From.x + 12.0f, From.y + 8.0f));
		MoveTo(To);
	}

	void DragTo (ImVec2 From, ImVec2 To)
	{
		BeginDrag(From, To);
		Hold(false);
		Run(3u);
	}

	// What the pane lists, in order.
	[[nodiscard]] Names_T Listed () const
	{
		Names_T names;
		for (uint32 place = 0u; place < Browser.GetPane().GetCount(); ++place)
		{
			const assets::SelectionEntry_D entry = Browser.GetPane().GetEntry(place);
			names.push_back(entry.Asset.IsValid() ? NameOf(entry.Asset) : entry.Path);
		}
		return names;
	}

	[[nodiscard]] bool Says (const char* Text) { return Read().View().Contains(Text); }

	ui::AssetBrowser_T Browser;
	assets::EditorAssetState_D State;
};
}

#endif
