// The module-release barrier's listener list (Platform/ModuleRelease.h, design §6.1, §6.7): RunModuleRelease runs every
// phase across every listener in registration order, with the engine's pool drain between Gate and Discard and the
// unload between Verify and AfterUnload; Verify runs in Debug only; a full list refuses a listener instead of dropping
// one silently; removal keeps the others' order and works outside a release and during one (the removed listener gets
// no further phase, the others still get every phase); a listener added during a release takes part from the next.
//
// The list is process-wide, so every test counts only its own listeners and removes them before it ends.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <functional>
#include <memory>
#include <vector>

#include "Containers/String.h"
#include "Platform/ModuleRelease.h"

using namespace frt;
using namespace frt::platform;


namespace
{
// One recorded event: who saw it (an index, or a step name's negative code) and which phase.
struct SEvent
{
	int32 Who = 0;
	EModuleReleasePhase Phase = EModuleReleasePhase::Gate;

	bool operator== (const SEvent&) const = default;
};

constexpr int32 DrainStep = -1;
constexpr int32 UnloadStep = -2;

class CRecordingListener final : public IModuleReleaseListener
{
public:
	CRecordingListener (int32 InWho, std::vector<SEvent>& InEvents)
		: Who(InWho)
		, Events(InEvents)
	{}

	~CRecordingListener () override
	{
		RemoveModuleReleaseListener(*this);
	}

	void OnModuleRelease (EModuleReleasePhase Phase, const SModuleImage& Image) override
	{
		LastImage = Image;
		Events.push_back({ Who, Phase });
		if (OnPhase)
		{
			OnPhase(Phase);
		}
	}

	void OnModuleLoaded (const SModuleLoadInfo& Info) override
	{
		LoadedTypes.assign(Info.ChangedTypes.begin(), Info.ChangedTypes.end());
	}

	int32 Who = 0;
	std::vector<SEvent>& Events;
	SModuleImage LastImage;
	std::vector<uint16> LoadedTypes;
	std::function<void (EModuleReleasePhase)> OnPhase;
};

std::vector<EModuleReleasePhase> GetExpectedPhases ()
{
	std::vector<EModuleReleasePhase> phases = {
		EModuleReleasePhase::Gate, EModuleReleasePhase::Discard, EModuleReleasePhase::Callbacks,
		EModuleReleasePhase::ReleaseImage, EModuleReleasePhase::ReleaseTypes, EModuleReleasePhase::ReleaseModule,
	};
#if FRT_BUILD_DEBUG
	phases.push_back(EModuleReleasePhase::Verify);
#endif
	phases.push_back(EModuleReleasePhase::AfterUnload);
	return phases;
}

const char gImageBytes[64] = {};

SModuleImage MakeFakeImage ()
{
	return SModuleImage { gImageBytes, gImageBytes + sizeof(gImageBytes) };
}

SModuleReleaseSteps MakeRecordingSteps (std::vector<SEvent>& Events)
{
	SModuleReleaseSteps steps;
	// The phase recorded with a step is the one it follows.
	steps.DrainPool = [&Events] { Events.push_back({ DrainStep, EModuleReleasePhase::Gate }); };
	steps.Unload = [&Events] { Events.push_back({ UnloadStep, EModuleReleasePhase::Verify }); };
	return steps;
}
}


TEST(ModuleReleaseTest, EveryPhaseRunsAcrossEveryListenerInRegistrationOrderWithTheStepsBetween)
{
	std::vector<SEvent> events;
	CRecordingListener first(1, events);
	CRecordingListener second(2, events);
	ASSERT_TRUE(AddModuleReleaseListener(first));
	ASSERT_TRUE(AddModuleReleaseListener(second));

	const SModuleImage image = MakeFakeImage();
	RunModuleRelease(image, MakeRecordingSteps(events));

	std::vector<SEvent> expected;
	for (const EModuleReleasePhase phase : GetExpectedPhases())
	{
		if (phase == EModuleReleasePhase::AfterUnload)
		{
			expected.push_back({ UnloadStep, EModuleReleasePhase::Verify });
		}
		expected.push_back({ 1, phase });
		expected.push_back({ 2, phase });
		if (phase == EModuleReleasePhase::Gate)
		{
			expected.push_back({ DrainStep, EModuleReleasePhase::Gate });
		}
	}
	EXPECT_EQ(events, expected);
	EXPECT_EQ(first.LastImage.Begin, image.Begin);
	EXPECT_EQ(first.LastImage.End, image.End);

	EXPECT_TRUE(RemoveModuleReleaseListener(first));
	EXPECT_TRUE(RemoveModuleReleaseListener(second));
	EXPECT_FALSE(IsModuleReleaseListener(first));
}

TEST(ModuleReleaseTest, VerifyRunsInDebugOnly)
{
	std::vector<SEvent> events;
	CRecordingListener listener(1, events);
	ASSERT_TRUE(AddModuleReleaseListener(listener));
	RunModuleRelease(MakeFakeImage(), SModuleReleaseSteps {});

	bool bSawVerify = false;
	for (const SEvent& event : events)
	{
		bSawVerify = bSawVerify || event.Phase == EModuleReleasePhase::Verify;
	}
	EXPECT_EQ(bSawVerify, FRT_BUILD_DEBUG != 0);
	// Empty steps are skipped: only the listener's phases were recorded.
	EXPECT_EQ(events.size(), GetExpectedPhases().size());
}

TEST(ModuleReleaseTest, AFullListRefusesAListenerAndKeepsTheOthers)
{
	std::vector<SEvent> events;
	const uint32 before = GetModuleReleaseListenerCount();
	ASSERT_LT(before, MaxModuleReleaseListeners);

	std::vector<std::unique_ptr<CRecordingListener>> listeners;
	for (uint32 i = before; i < MaxModuleReleaseListeners; ++i)
	{
		listeners.push_back(std::make_unique<CRecordingListener>(static_cast<int32>(i), events));
		ASSERT_TRUE(AddModuleReleaseListener(*listeners.back()));
	}
	EXPECT_EQ(GetModuleReleaseListenerCount(), MaxModuleReleaseListeners);

	CRecordingListener refused(99, events);
	EXPECT_FALSE(AddModuleReleaseListener(refused));
	EXPECT_FALSE(IsModuleReleaseListener(refused));
	// Adding one that is registered already is no new entry, even on a full list.
	EXPECT_TRUE(AddModuleReleaseListener(*listeners.front()));
	EXPECT_EQ(GetModuleReleaseListenerCount(), MaxModuleReleaseListeners);

	// One leaves, and there is room again.
	EXPECT_TRUE(RemoveModuleReleaseListener(*listeners.back()));
	EXPECT_TRUE(AddModuleReleaseListener(refused));
	EXPECT_TRUE(RemoveModuleReleaseListener(refused));

	listeners.clear();
	EXPECT_EQ(GetModuleReleaseListenerCount(), before);
}

TEST(ModuleReleaseTest, RemovalOutsideAReleaseKeepsTheOthersInOrder)
{
	std::vector<SEvent> events;
	CRecordingListener first(1, events);
	CRecordingListener second(2, events);
	CRecordingListener third(3, events);
	ASSERT_TRUE(AddModuleReleaseListener(first));
	ASSERT_TRUE(AddModuleReleaseListener(second));
	ASSERT_TRUE(AddModuleReleaseListener(third));

	EXPECT_TRUE(RemoveModuleReleaseListener(second));
	EXPECT_FALSE(RemoveModuleReleaseListener(second));   // once only
	RunModuleRelease(MakeFakeImage(), SModuleReleaseSteps {});

	std::vector<int32> gateOrder;
	for (const SEvent& event : events)
	{
		if (event.Phase == EModuleReleasePhase::Gate)
		{
			gateOrder.push_back(event.Who);
		}
	}
	EXPECT_EQ(gateOrder, (std::vector<int32> { 1, 3 }));
	EXPECT_TRUE(RemoveModuleReleaseListener(first));
	EXPECT_TRUE(RemoveModuleReleaseListener(third));
}

TEST(ModuleReleaseTest, RemovalDuringAReleaseStopsOnlyTheRemovedListener)
{
	std::vector<SEvent> events;
	CRecordingListener first(1, events);
	CRecordingListener second(2, events);
	CRecordingListener third(3, events);
	ASSERT_TRUE(AddModuleReleaseListener(first));
	ASSERT_TRUE(AddModuleReleaseListener(second));
	ASSERT_TRUE(AddModuleReleaseListener(third));

	// The first listener removes the second while handling Discard, and itself while handling ReleaseTypes; an object
	// listener destroyed by the release itself does the same.
	first.OnPhase = [&] (EModuleReleasePhase Phase)
	{
		if (Phase == EModuleReleasePhase::Discard)
		{
			EXPECT_TRUE(RemoveModuleReleaseListener(second));
		}
		if (Phase == EModuleReleasePhase::ReleaseTypes)
		{
			EXPECT_TRUE(RemoveModuleReleaseListener(first));
		}
	};
	RunModuleRelease(MakeFakeImage(), SModuleReleaseSteps {});

	const auto phasesOf = [&] (int32 Who)
	{
		std::vector<EModuleReleasePhase> phases;
		for (const SEvent& event : events)
		{
			if (event.Who == Who)
			{
				phases.push_back(event.Phase);
			}
		}
		return phases;
	};
	EXPECT_EQ(phasesOf(2), (std::vector<EModuleReleasePhase> { EModuleReleasePhase::Gate }));
	const std::vector<EModuleReleasePhase> firstPhases = phasesOf(1);
	ASSERT_FALSE(firstPhases.empty());
	EXPECT_EQ(firstPhases.back(), EModuleReleasePhase::ReleaseTypes);
	// The third, after the removed ones, missed nothing.
	EXPECT_EQ(phasesOf(3), GetExpectedPhases());

	EXPECT_FALSE(IsModuleReleaseListener(first));
	EXPECT_FALSE(IsModuleReleaseListener(second));
	EXPECT_TRUE(IsModuleReleaseListener(third));
	EXPECT_TRUE(RemoveModuleReleaseListener(third));
}

TEST(ModuleReleaseTest, AListenerAddedDuringAReleaseTakesPartFromTheNextOne)
{
	std::vector<SEvent> events;
	CRecordingListener first(1, events);
	CRecordingListener late(2, events);
	ASSERT_TRUE(AddModuleReleaseListener(first));
	first.OnPhase = [&] (EModuleReleasePhase Phase)
	{
		if (Phase == EModuleReleasePhase::Callbacks)
		{
			EXPECT_TRUE(AddModuleReleaseListener(late));
		}
	};
	RunModuleRelease(MakeFakeImage(), SModuleReleaseSteps {});
	for (const SEvent& event : events)
	{
		EXPECT_NE(event.Who, 2);
	}
	EXPECT_TRUE(IsModuleReleaseListener(late));

	events.clear();
	first.OnPhase = nullptr;
	RunModuleRelease(MakeFakeImage(), SModuleReleaseSteps {});
	EXPECT_EQ(events.size(), 2u * GetExpectedPhases().size());

	EXPECT_TRUE(RemoveModuleReleaseListener(first));
	EXPECT_TRUE(RemoveModuleReleaseListener(late));
}

TEST(ModuleReleaseTest, ALoadedModuleIsAnnouncedToEveryListenerWithTheTypesThatChanged)
{
	std::vector<SEvent> events;
	CRecordingListener first(1, events);
	CRecordingListener second(2, events);
	ASSERT_TRUE(AddModuleReleaseListener(first));
	ASSERT_TRUE(AddModuleReleaseListener(second));

	const uint16 changed[] = { 7u, 42u };
	NotifyModuleLoaded(SModuleLoadInfo { MakeFakeImage(), changed });
	EXPECT_EQ(first.LoadedTypes, (std::vector<uint16> { 7u, 42u }));
	EXPECT_EQ(second.LoadedTypes, (std::vector<uint16> { 7u, 42u }));
	EXPECT_TRUE(events.empty());

	EXPECT_TRUE(RemoveModuleReleaseListener(first));
	EXPECT_TRUE(RemoveModuleReleaseListener(second));
}
