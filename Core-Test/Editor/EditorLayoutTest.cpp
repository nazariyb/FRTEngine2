// Which tab is in front as the editor starts (Editor/Source/EditorLayout.h). Invariants:
// - a saved layout comes back with the tab in front that it was saved with, in every node, whichever panels are open;
// - a fresh one, and one that was reset, has the Scene view and the Content Browser in front.
// And of a panel that a command brings to the front: a key too many presses nothing in it.
#include <gtest/gtest.h>

#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include <utility>
#include <vector>

#include "TestCommon.h"

#include "Containers/String.h"
#include "UI/ImGuiTestUtils.h"

#include "AssetProblemsPanel.h"
#include "ContentBrowserPanel.h"
#include "EditorLayout.h"
#include "InspectorPanel.h"
#include "ReferenceViewerPanel.h"

using namespace frt;


namespace
{
constexpr const char* kProblems = editor::CAssetProblemsPanel::Name;
constexpr const char* kBrowser = editor::ContentBrowserPanel_T::kName;
constexpr const char* kReferences = editor::ReferenceViewerPanel_T::kName;
constexpr const char* kInspector = editor::CInspectorPanel::Name;
constexpr const char* kStats = "Stats";


// A run of the editor: its layout, and in the place of its panels empty windows of their names, in the order of the editor.
class LayoutWorld_T
{
public:
	explicit LayoutWorld_T (bool bInspector, const FString& Saved = {})
		: Panels { "Scene", "Game", "Renderer", "Sky / Sun", "Editor", kStats, kBrowser, kProblems, kReferences }
	{
		ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
		if (bInspector)
		{
			Panels.push_back(kInspector);
		}
		ImGui::LoadIniSettingsFromMemory(Saved.GetData(), Saved.Len());
		Run(6u);
	}

	void Run (uint32 Count)
	{
		Frames.Run([this]
		{
			(void)Layout.Draw();
			for (const char* const panel : Panels)
			{
				ImGui::Begin(panel);
				ImGui::Button("first");
				ImGui::End();
			}
			Layout.SettleFocus();
		}, Count);
	}

	[[nodiscard]] static bool IsInFront (const char* Panel)
	{
		const ImGuiWindow* const window = ImGui::FindWindowByName(Panel);
		return window != nullptr && window->DockTabIsVisible;
	}

	[[nodiscard]] static FString Save ()
	{
		size_t size = 0u;
		const char* const text = ImGui::SaveIniSettingsToMemory(&size);
		return FString(FStringView(text, static_cast<uint32>(size)));
	}

	std::vector<const char*> Panels;
	test::ImGuiFrames_T Frames;
	editor::CEditorLayout Layout;
};
}


TEST(EditorLayoutTest, ASavedLayoutComesBackWithTheTabInFrontThatItWasSavedWith)
{
	FRT_TEST_MEMORY_POOL();
	for (const bool bInspector : { false, true })
	{
		for (const char* const bottom : { kBrowser, kProblems, kReferences, kStats })
		{
			for (const char* const right : { "Renderer", kInspector })
			{
				if (right == kInspector && !bInspector)
				{
					continue;
				}
				FString saved;
				{
					LayoutWorld_T before(bInspector);
					for (const char* const panel : { right, bottom, "Game" })
					{
						ImGui::SetWindowFocus(panel);
						before.Run(3u);
					}
					ASSERT_TRUE(LayoutWorld_T::IsInFront(bottom) && LayoutWorld_T::IsInFront(right)) << bottom << right;
					saved = LayoutWorld_T::Save();
				}
				const LayoutWorld_T after(bInspector, saved);
				for (const char* const panel : { bottom, right, "Game" })
				{
					EXPECT_TRUE(LayoutWorld_T::IsInFront(panel)) << panel << ", saved with " << bottom << ", " << right
						<< (bInspector ? ", inspector open" : "");
				}
			}
		}
	}
}

TEST(EditorLayoutTest, AFreshLayoutHasTheSceneAndTheContentBrowserInFront)
{
	FRT_TEST_MEMORY_POOL();
	for (const bool bInspector : { false, true })
	{
		LayoutWorld_T world(bInspector);
		EXPECT_TRUE(LayoutWorld_T::IsInFront("Scene"));
		EXPECT_TRUE(LayoutWorld_T::IsInFront(kBrowser)) << (bInspector ? "with the inspector" : "");
		for (const char* const panel : { "Game", kProblems })
		{
			ImGui::SetWindowFocus(panel);
			world.Run(3u);
			EXPECT_TRUE(LayoutWorld_T::IsInFront(panel));
		}
		world.Layout.RequestReset();
		world.Run(6u);
		EXPECT_TRUE(LayoutWorld_T::IsInFront(kBrowser)) << "after a reset";
	}
}

TEST(EditorLayoutTest, WhatWasUsedLastInAPanelIsNotPressedAsItComesBack)
{
	FRT_TEST_MEMORY_POOL();
	test::ImGuiFrames_T frames;
	ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
	uint32 undone = 0u;
	uint32 changed = 0u;
	bool bComes = false;
	ImGuiID undo = 0u;
	const auto draw = [&]
	{
		const ImGuiID space = ImGui::DockSpaceOverViewport();
		for (const char* const panel : { kInspector, "Renderer" })
		{
			ImGui::SetNextWindowDockID(space, ImGuiCond_FirstUseEver);
			const bool bInspector = panel == kInspector;
			if (bInspector && std::exchange(bComes, false))
			{
				editor::ForgetLastUsedItem(panel);
				ImGui::SetNextWindowFocus();
			}
			ImGui::Begin(panel);
			if (bInspector)
			{
				undone += ImGui::Button("Undo") ? 1u : 0u;
				undo = ImGui::GetItemID();
				changed += ImGui::Button("a field") ? 1u : 0u;
			}
			else
			{
				ImGui::Button("first");
				ImGui::Button("second");
			}
			ImGui::End();
		}
	};
	frames.Run(draw, 5u);
	ImGui::SetWindowFocus(kInspector);
	frames.Run(draw, 3u);
	ImGui::SetFocusID(undo, ImGui::FindWindowByName(kInspector));   // as a click on it does
	frames.Run(draw, 2u);
	ImGui::SetWindowFocus("Renderer");
	frames.Run(draw, 3u);
	ASSERT_FALSE(LayoutWorld_T::IsInFront(kInspector));
	frames.Press(ImGuiKey_DownArrow, draw);   // the keys are used from here on
	ASSERT_TRUE(ImGui::GetCurrentContext()->NavCursorVisible);

	bComes = true;
	frames.Run(draw, 3u);
	ASSERT_TRUE(LayoutWorld_T::IsInFront(kInspector));
	frames.Press(ImGuiKey_Enter, draw);
	EXPECT_EQ(undone, 0u);
	// The keyboard still finds its way into the panel.
	frames.Press(ImGuiKey_DownArrow, draw);
	frames.Press(ImGuiKey_DownArrow, draw);
	frames.Press(ImGuiKey_Enter, draw);
	EXPECT_EQ(undone, 0u);
	EXPECT_EQ(changed, 1u);
}
#endif
