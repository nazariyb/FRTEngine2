// Placement on the hardware adapter under the D3D12 debug layer and GPU-based validation (AssetManager-Design §8.6; port
// brief §7.2 M9a, Q20; M9a decision 28's aliasing question; piece H9). Invariant: the reuse case (GpuPlacementWarpTest's
// RunReuseCase) - a placed texture and a placed buffer written through DirectStorage (the buffer once the tree's
// DirectStorage takes buffer destinations, which it must from D9 on), published (the direct queue's wait on the batch's
// fence and the transition from Common through CBarrierBatch), released, their ranges placed again after the release
// fence, written through DirectStorage, published and read back through a copy - reads back equal and raises no
// CORRUPTION, ERROR or WARNING message from the device's info queue: the debug layer asks for no aliasing barrier, discard
// or other operation on a reused range. That alone does not decide decision 28's aliasing question: the child's aliasing
// control (two resources live in one range, used back to back in one command list with no aliasing barrier) raises no
// message either, so the layer does not report a missing aliasing barrier. No barrier is needed because of the D3D12 rules
// the pools follow (RunAliasingControl): a range is placed again only after its previous resource's release fence, never
// within one ExecuteCommandLists with it, and its new resource is written whole before any read.
//
// A *GpuTest*: the hardware adapter, only with FRT_GPU_TESTS=1 (verify's "Core-Test GPU tests" step), under the GPU lock
// the caller holds (GpuRun.py). It runs in a child process that turns the debug layer and GPU-based validation on before it
// makes its device (the layer is process-wide, and turning it on late removes every device the process made), whatever
// FRT_D3D_DEBUG and FRT_GBV say. Dev, non-Headless builds only. Every wait is bounded (the child: 180 s).
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)

#include <optional>

#include "Containers/String.h"
#include "Platform/Platform.h"

using namespace frt;


namespace frt::test
{
// GpuPlacementWarpTest.cpp's: the reuse case's child on Adapter ("warp", "hardware"), its line checked.
void ExpectPlacementReuseWithoutDebugLayerMessages (FStringView Adapter);
}


namespace
{
bool AreGpuTestsOn ()
{
	const std::optional<FString> value = platform::GetEnvironmentValue("FRT_GPU_TESTS");
	return value && *value == "1";
}
}


TEST(GpuPlacementGpuTest, OnTheHardwareAdapterWithGpuBasedValidationAReusedRangeReadsBackEqualWithNoDebugLayerMessage)
{
	if (!AreGpuTestsOn())
	{
		GTEST_SKIP() << "the hardware adapter's tests run with FRT_GPU_TESTS=1, under the GPU lock (M8 decision 40)";
	}
	test::ExpectPlacementReuseWithoutDebugLayerMessages("hardware");
}

#endif
