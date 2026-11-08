// Core-TestGame (Core-Test/TestGame/TestGame.h): a game module whose game builds nothing, and the hooks the module tests
// call by name so that the code they release and unload is this module's.
#include "TestGame/TestGame.h"

#include <chrono>
#include <optional>
#include <thread>
#include <vector>

#include "GameInstance.h"
#include "Assets/BuildScheduler.h"
#include "Engine/GameModule.h"
#include "Profiler/CpuProfiler.h"


using namespace frt;
using namespace frt::test_game;


namespace
{
FString Variant = "base";
uint32 RegisterCalls = 0u;

void WaitAtGate (SModuleGate& Gate)
{
	Gate.Entered.store(true, std::memory_order_release);
	while (!Gate.Release.load(std::memory_order_acquire))
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}

// A capture whose destructor is this module's code: destroying the callable after the unload would run freed code.
struct SCountedCapture
{
	SDestroyCounter* Counter = nullptr;

	explicit SCountedCapture (SDestroyCounter* InCounter) : Counter(InCounter) {}
	SCountedCapture (SCountedCapture&& Other) noexcept : Counter(Other.Counter) { Other.Counter = nullptr; }
	SCountedCapture& operator= (SCountedCapture&&) = delete;
	SCountedCapture (const SCountedCapture&) = delete;
	SCountedCapture& operator= (const SCountedCapture&) = delete;

	~SCountedCapture ()
	{
		if (Counter != nullptr)
		{
			Counter->Destroyed.fetch_add(1, std::memory_order_acq_rel);
		}
	}
};

// Records the last scope of the module's code while it unloads (its static destructors run at DLL_PROCESS_DETACH),
// named by this module's literal: the profiler must collect it without reading the name.
struct SDetachScope
{
	~SDetachScope ()
	{
		profiler::CCpuProfiler::RecordScope("TestGame.Detach", DetachScopeBeginTicks, DetachScopeEndTicks, 0u);
	}
};
SDetachScope DetachScope;

class CTestGame final : public GameInstance
{
public:
	static void RegisterTypes (SGameTypeRegistrar& /*Registrar*/)
	{
		++RegisterCalls;
		const std::optional<FString> variant = platform::GetEnvironmentValue("FRT_TEST_GAME_VARIANT");
		Variant = variant.has_value() && !variant->IsEmpty() ? *variant : FString("base");
		// The variants' reflected types arrive with the registry's port (M5 piece F5).
	}

	void BuildWorld (const SGameContext& /*Context*/) override {}
};
}


FRT_IMPLEMENT_GAME_MODULE(CTestGame)


extern "C" __declspec(dllexport) void FrtTestGame_BlockInModule (SModuleGate* Gate)
{
	WaitAtGate(*Gate);
	Gate->Returned.fetch_add(1, std::memory_order_acq_rel);
}

extern "C" __declspec(dllexport) void FrtTestGame_MakeCallback (TestCallback* Out, SDestroyCounter* Counter)
{
	*Out = TestCallback([capture = SCountedCapture(Counter)] (int& Total) { Total += 7; });
}

extern "C" __declspec(dllexport) void FrtTestGame_MakeBuildStep (void* OutStep, SModuleGate* Gate)
{
	*static_cast<assets::FBuildStepFunction*>(OutStep) = assets::FBuildStepFunction(
		[Gate] (assets::CBuildStepContext& /*Context*/)
		{
			WaitAtGate(*Gate);
			Gate->Returned.fetch_add(1, std::memory_order_acq_rel);
			return assets::SBuildStepResult::Success(std::vector<uint8> { 42u });
		});
}

extern "C" __declspec(dllexport) void FrtTestGame_Decode (SModuleGate* Gate, SDecodeSlot* Slot)
{
	WaitAtGate(*Gate);
	// A generated 16 x 8 RGBA image, "decoded": what a slot holds once the module's code has run to its end.
	constexpr uint32 width = 16u;
	constexpr uint32 height = 8u;
	uint32 checksum = 0u;
	for (uint32 y = 0u; y < height; ++y)
	{
		for (uint32 x = 0u; x < width; ++x)
		{
			checksum = checksum * 31u + (x * 7u + y * 13u) % 256u;
		}
	}
	Slot->Width = width;
	Slot->Height = height;
	Slot->Checksum = checksum;
	Slot->bFinished.store(true, std::memory_order_release);
	Gate->Returned.fetch_add(1, std::memory_order_acq_rel);
}

extern "C" __declspec(dllexport) void FrtTestGame_RecordScope ()
{
	FRT_CPU_SCOPE("TestGame.Scope");
}

extern "C" __declspec(dllexport) const char* FrtTestGame_GetVariant ()
{
	return Variant.CStr();
}

extern "C" __declspec(dllexport) uint32 FrtTestGame_GetRegisterCalls ()
{
	return RegisterCalls;
}
