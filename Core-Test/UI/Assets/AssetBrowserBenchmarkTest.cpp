// What the Content Browser costs the main thread (UI/Assets/AssetBrowser.h) over a large project: the frame in which nothing
// changes, the ones after a commit, and a picker's way to its first lines. Without a device: what ImGui makes of a frame is
// made and dropped, so the figures are the browser's own part.
#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <vector>

#include "TestCommon.h"
#include "Assets/BenchmarkBudget.h"
#include "Assets/Query/QueryBenchmarkGenerator.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "UI/ImGuiTestUtils.h"

#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Browsing/EditorAssetState.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Registry/DataView.h"
#include "Jobs/WorkerPool.h"
#include "Platform/Timestamp.h"
#include "UI/Assets/AssetBrowser.h"
#include "UI/Assets/AssetPicker.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::bench;


namespace
{
constexpr const char* kPrefix = "[browser]";
constexpr ImVec2 kWindowSize(1100.0f, 760.0f);   // about 60 tiles beside the tree

[[nodiscard]] double GetMedian (std::vector<double> Values)
{
	std::ranges::sort(Values);
	return Values.empty() ? 0.0 : Values[Values.size() / 2u];
}


struct LargeProject_T
{
	explicit LargeProject_T (uint32 Assets)
	{
		query_bench::SGeneratorSpec spec;
		spec.Assets = Assets;
		(void)query_bench::Generate(Store, spec);
	}

	// What Draw costs in one frame.
	template <typename TDraw>
	double Measure (TDraw&& Draw)
	{
		(void)Selection.ApplyPending();
		double microseconds = 0.0;
		Frames.Run([&]
		{
			const uint64 start = platform::ReadTimestamp();
			ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
			ImGui::SetNextWindowSize(kWindowSize);
			ImGui::Begin("Browser", nullptr, ImGuiWindowFlags_NoSavedSettings);
			Draw();
			ImGui::End();
			microseconds = platform::TimestampToSeconds(platform::ReadTimestamp() - start) * 1e6;
		});
		return microseconds;
	}

	test::ImGuiFrames_T Frames;
	CRegistryStore Store;
	AssetSelection_T Selection;
	EditorAssetState_D State;
};


struct LargeBrowser_T : LargeProject_T
{
	explicit LargeBrowser_T (uint32 Assets)
		: LargeProject_T(Assets)
		, Pool({ .ThreadCount = 2u })
		, Browser(nullptr, &Pool)
	{
		ImGui::GetIO().DisplaySize = kWindowSize;
		State.TileSize = 6.0f;
		State.ExpandedFolders = { "/Project" };
	}

	~LargeBrowser_T () { Browser.ShutDown(); }

	double RunFrame (const char* GoTo = nullptr)
	{
		const std::shared_ptr<const CRegistryView> view = Store.Acquire();
		BrowserFacts_H facts { *view };
		facts.FindOwnerRoot = [] (MountId Mount) { return std::optional<uint32>(Mount); };
		facts.IsInspectable = [] (SRecordId) { return true; };
		const AssetTileSources_H sources;
		const ui::AssetBrowserHost_H host {
			.View = view,
			.Mounts = &Mounts,
			.Selection = Selection,
			.State = State,
			.Facts = facts,
			.Sources = sources,
			.Saved = Saved,
		};
		if (GoTo != nullptr)
		{
			Browser.GoTo("/Project", GoTo, host);
		}
		return Measure([&] { Browser.Draw(host); });
	}

	[[nodiscard]] bool IsCurrent () const
	{
		return Browser.GetPane().GetData().GetShownRevision() == Store.Live().GetRevision();
	}

	// How many tiles stand in the window.
	[[nodiscard]] uint32 CountTiles () const
	{
		const ui::AssetPane_T& pane = Browser.GetPane();
		uint32 count = 0u;
		while (count < pane.GetCount() && pane.FindItem(pane.GetEntry(count)))
		{
			++count;
		}
		return count;
	}

	jobs::CWorkerPool Pool;
	ui::AssetBrowser_T Browser;
	CMountTable Mounts = CMountTable::ForPackage("C:/Browser/Engine", "C:/Browser/Content");
	std::vector<SDataViewSettings> Saved;
};


void MeasureBrowser (uint32 Assets, double FrameTarget)
{
	constexpr uint32 frames = 200u;
	constexpr uint32 commits = 25u;
	LargeBrowser_T world(Assets);
	(void)world.RunFrame("type:Texture");
	for (uint32 i = 0u; i < 60u || !world.IsCurrent(); ++i)
	{
		ASSERT_LT(i, 1000u) << "the browser never showed the project";
		(void)world.RunFrame();
	}
	const FString note =
		FString::Format("{} records, {} tiles", world.Store.Live().GetRecordCount(), world.CountTiles());
	EXPECT_GE(world.CountTiles(), 60u);

	std::vector<double> still;
	for (uint32 i = 0u; i < frames; ++i)
	{
		still.push_back(world.RunFrame());
	}
	CheckBudget(kPrefix, "BrowserFrameUs", GetMedian(still), { .Spec = FrameTarget }, "us", note.CStr());

	// The frames until the browser shows the commit; the one that asks the registry again is the slowest.
	std::vector<double> after;
	for (uint32 i = 0u; i < commits; ++i)
	{
		SRegistryDelta delta;
		registry_test::AddTexture(delta, query_bench::GetTexturePath(i), 64 + i);
		world.Store.Commit(std::move(delta));
		double slowest = 0.0;
		for (uint32 frame = 0u; frame == 0u || !world.IsCurrent(); ++frame)
		{
			ASSERT_LT(frame, 1000u) << "the browser never showed the commit";
			slowest = std::max(slowest, world.RunFrame());
		}
		after.push_back(slowest);
		for (uint32 frame = 0u; frame < 20u; ++frame)
		{
			(void)world.RunFrame();
		}
	}
	const double query = world.Browser.GetPane().GetData().GetStats().QueryMilliseconds * 1000.0;
	const FString commitNote = FString::Format("{}; the last query took {:.0f} us of it", note, query);
	CheckBudget(kPrefix, "BrowserCommitUs", GetMedian(after), { .Spec = 2000.0 }, "us", commitNote.CStr());
}

void MeasurePicker (uint32 Assets)
{
	constexpr uint32 openings = 15u;
	LargeProject_T world(Assets);
	const ui::AssetPickerHost_H host { &world.Store.Live(), &world.State, {} };
	std::vector<double> times;
	for (uint32 i = 0u; i < openings; ++i)
	{
		ui::AssetPicker_T picker;
		ui::AssetPickerSetup_D setup;
		setup.Request.Target = reflect::core_types::Get().Texture;
		picker.Open(std::move(setup));
		double microseconds = 0.0;
		for (uint32 frame = 0u; !picker.GetMarked().IsValid(); ++frame)
		{
			ASSERT_LT(frame, 100u) << "the picker never had a line";
			microseconds += world.Measure([&] { (void)picker.Draw(host); });
		}
		times.push_back(microseconds / 1000.0);
		picker.Close();
		(void)world.Measure([&] { (void)picker.Draw(host); });
	}
	const FString note = FString::Format("{} records", world.Store.Live().GetRecordCount());
	CheckBudget(kPrefix, "PickerOpenMs", GetMedian(times), { .Spec = 50.0 }, "ms", note.CStr());
}
}


TEST(AssetBrowserBenchmark, TheBrowserAt10kRecords)
{
	FRT_TEST_MEMORY_POOL();
	MeasureBrowser(FixtureSize(10000u), 500.0);
}

TEST(AssetBrowserBenchmark, DISABLED_TheBrowserAt100kRecords)
{
	FRT_TEST_MEMORY_POOL();
	MeasureBrowser(100000u, 700.0);
}

TEST(AssetBrowserBenchmark, DISABLED_ThePickerAt100kRecords)
{
	FRT_TEST_MEMORY_POOL();
	MeasurePicker(100000u);
}
#endif
