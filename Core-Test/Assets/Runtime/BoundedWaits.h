#pragma once

#include <gtest/gtest.h>

#include <span>

#include "Assets/AssetId.h"
#include "Assets/AssetRef.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/Priorities.h"
#include "Assets/Runtime/StreamableManager.h"


/**
 * Bounded waits for tests (M7 decisions 39, 40; G6a's lesson): a test never waits for a load without its own deadline, so a
 * regression fails the test with a message instead of hanging the suite. Every wait of a new M7 test is PumpUntil with a
 * deadline, one of these, or a child process with CTestProcess::Wait and Kill.
 *
 * LoadNowWithin is LoadNow - a High request for one id, then a wait for it - with the wait bounded by Seconds. When the
 * request completes in time it returns what LoadNow returns: the slot (Ready, or Failed with its placeholder), which the
 * request no longer holds, so it stays loaded only until the next full Pump unless the caller takes a ref (the typed form
 * takes one); the request's own handle is released before it returns. When the wait times out or cannot progress it adds
 * a failure naming the id and the deadline and returns an invalid slot (an empty handle), so the test's next check fails
 * too. Unlike LoadNow it is not counted as one: SStreamingStats::LoadNowTotal and the sync-load accounting stay the
 * subject's own (a test of those counts calls LoadNow, or waits itself): the wait is the end of a loading phase. Main thread.
 */
namespace frt::test
{
inline assets::HAsset LoadNowWithin (assets::CStreamableManager& Manager, assets::SAssetId64 Id, double Seconds)
{
	if (!Id.IsValid())
	{
		return {};
	}
	assets::SLoadingPhaseScope phase = Manager.BeginLoadingPhase("LoadNowWithin");
	assets::CStreamableHandle request =
		Manager.Request(std::span<const assets::SAssetId64>(&Id, 1u), assets::ELoadPriority::High);
	if (!phase.End(Seconds))
	{
		ADD_FAILURE() << "the load of asset " << FString::Format("{:016x}", Id.Value).CStr()
			<< " did not complete within " << Seconds << " s (or its wait could not progress)";
		return {};
	}
	return request.GetSlot(0u);
}

template <typename T>
assets::TAssetPtr<T> LoadNowWithin (
	assets::CStreamableManager& Manager,
	const assets::TSoftAssetRef<T>& Ref,
	double Seconds)
{
	return assets::TAssetPtr<T>::FromSlot(LoadNowWithin(Manager, Ref.Id, Seconds));
}
}
