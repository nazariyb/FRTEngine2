#pragma once

// A worker pool whose every worker is busy with a test's own task: what else is handed to the pool waits there, and no worker
// starts it, until the test lets them go.

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

#include "TestProcess.h"

#include "Jobs/WorkerPool.h"


namespace frt::test
{
class CBusyWorkers
{
public:
	explicit CBusyWorkers (jobs::CWorkerPool& Pool)
		: ThreadCount(Pool.GetThreadCount())
	{
		for (uint32 i = 0u; i < ThreadCount; ++i)
		{
			(void)Pool.Submit(jobs::EWorkPriority::High, jobs::NoCancelGroup, [state = State]
			{
				state->Entered.fetch_add(1u);
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
				while (!state->bLetGo.load() && std::chrono::steady_clock::now() < deadline)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
			});
		}
	}

	~CBusyWorkers () { LetGo(); }

	CBusyWorkers (const CBusyWorkers&) = delete;
	CBusyWorkers& operator= (const CBusyWorkers&) = delete;

	[[nodiscard]] bool WaitUntilBusy () const
	{
		return WaitUntil([this] { return State->Entered.load() == ThreadCount; }, std::chrono::seconds(30));
	}

	void LetGo () { State->bLetGo.store(true); }

	// Runs Call, which should not need a worker, and lets the workers go after Seconds when it does wait for one: whether Call
	// had returned before that.
	template <typename TCall>
	[[nodiscard]] bool IsStillBusyAfter (TCall&& Call, double Seconds = 5.0)
	{
		std::atomic<bool> bReturned = false;
		std::atomic<bool> bWaited = false;
		{
			std::jthread rescue([&]
			{
				if (!WaitUntil(
					[&bReturned] { return bReturned.load(); },
					std::chrono::milliseconds(static_cast<int64>(Seconds * 1000.0))))
				{
					bWaited.store(true);
					LetGo();
				}
			});
			Call();
			bReturned.store(true);
		}
		return !bWaited.load();
	}

private:
	struct SState
	{
		std::atomic<uint32> Entered = 0u;
		std::atomic<bool> bLetGo = false;
	};


	std::shared_ptr<SState> State = std::make_shared<SState>();
	uint32 ThreadCount = 0u;
};
}
