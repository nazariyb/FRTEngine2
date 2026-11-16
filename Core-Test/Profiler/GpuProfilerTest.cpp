// The GPU profiler's duration rule (brief 4.10): nvrhi gives a timer query's time as float seconds from an unsigned
// tick difference, which wraps to about 1.8e19 ticks when the end timestamp comes before the begin one. ToDurationMs
// keeps a time from 0 to 1 s as its milliseconds, within float rounding, and reads the wrap, anything not finite, a
// negative time and one above 1 s as 0, as the end-before-begin clamp read the wrap before nvrhi. No device: the rule
// is a static of the profiler, and the [profile] lines and the Stats panel read what it gives.
//
// The ray counters (brief 4.10, checkpoint 2), statics of CRayCounters as well: the descriptions CDevice::CreateBuffer
// makes their three buffers from, field by field, and the totals read from a readback buffer's bytes as the shaders'
// atomics leave them.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <limits>

#include "Profiler/GpuProfiler.h"
#include "Profiler/RayCounters.h"

using namespace frt;
using namespace frt::profiler;

// RC_Count 64-bit slots: the size of each buffer, of the counter buffer's view and of both copies.
static_assert(CRayCounters::GetBufferBytes() == RC_Count * 8u && RC_Count * 8u == 104u);


TEST(GpuProfiler, ToDurationMsKeepsATimeUpToOneSecondAsItsMilliseconds)
{
	// A float carries 24 significant bits: 0.0038f is 3.8 ms within 2^-24 relative, inside the float epsilon (2^-23)
	// allowed here.
	EXPECT_NEAR(CGpuProfiler::ToDurationMs(0.0038f), 3.8, 3.8 * std::numeric_limits<float>::epsilon());
	EXPECT_DOUBLE_EQ(CGpuProfiler::ToDurationMs(1.0f), 1000.0);
	// Equal timestamps.
	EXPECT_EQ(CGpuProfiler::ToDurationMs(0.0f), 0.0);
}

TEST(GpuProfiler, ToDurationMsReadsAWrapAnythingNotFiniteANegativeTimeAndOneAboveOneSecondAsZero)
{
	EXPECT_EQ(CGpuProfiler::ToDurationMs(1.0001f), 0.0);
	EXPECT_EQ(CGpuProfiler::ToDurationMs(std::numeric_limits<float>::quiet_NaN()), 0.0);
	EXPECT_EQ(CGpuProfiler::ToDurationMs(std::numeric_limits<float>::infinity()), 0.0);
	EXPECT_EQ(CGpuProfiler::ToDurationMs(-std::numeric_limits<float>::infinity()), 0.0);
	EXPECT_EQ(CGpuProfiler::ToDurationMs(-0.001f), 0.0);
	// The wrap as nvrhi converts it at a 1 GHz timestamp frequency: float(double(end - begin) / frequency), the
	// unsigned difference 2^64 - 1 for an end one tick before its begin.
	const float wrap = static_cast<float>(static_cast<double>(std::numeric_limits<uint64>::max()) / 1e9);
	EXPECT_EQ(CGpuProfiler::ToDurationMs(wrap), 0.0);
}


namespace
{
// A 32-bit word in memory as the GPU leaves it: its low byte first.
void PutWord (uint8* At, uint32 Word)
{
	for (uint32 i = 0; i < 4u; ++i)
	{
		At[i] = static_cast<uint8>(Word >> (8u * i));
	}
}
}

// The three buffers CDevice::CreateBuffer makes (it allocates AlignUp(104, 16) = 112 bytes, and views and copies cover
// 104): a raw UAV on the counter buffer alone, which the shaders' atomics reach through bindless slot 0; no CPU access
// to it, write access to the zero buffer (the upload heap) and read access to the readbacks (the readback heap, created
// in CopyDest); none keeping an initial state, as the engine owns the states; each named as the barrier log, the debug
// layer and the live-object guard show it.
TEST(RayCounters, TheThreeBuffersHaveTheirSizeAccessViewStateAndName)
{
	struct SBuffer
	{
		nvrhi::BufferDesc Desc;
		nvrhi::CpuAccessMode CpuAccess;
		bool bRawUav;
		const char* Name;
	};
	const SBuffer expected[] = {
		{ CRayCounters::MakeCounterBufferDesc(), nvrhi::CpuAccessMode::None, true, "RayCounters" },
		{ CRayCounters::MakeZeroBufferDesc(), nvrhi::CpuAccessMode::Write, false, "RayCountersZero" },
		{ CRayCounters::MakeReadbackBufferDesc(), nvrhi::CpuAccessMode::Read, false, "RayCountersReadback" },
	};
	for (const SBuffer& buffer : expected)
	{
		const nvrhi::BufferDesc& desc = buffer.Desc;
		EXPECT_EQ(desc.byteSize, 104u) << buffer.Name;
		EXPECT_EQ(desc.cpuAccess, buffer.CpuAccess) << buffer.Name;
		EXPECT_EQ(desc.canHaveUAVs, buffer.bRawUav) << buffer.Name;
		EXPECT_EQ(desc.canHaveRawViews, buffer.bRawUav) << buffer.Name;
		EXPECT_FALSE(desc.keepInitialState) << buffer.Name;
		EXPECT_EQ(FStringView(desc.debugName.c_str(), desc.debugName.size()), FStringView(buffer.Name));
		// Nothing else: no structured or typed view, no other usage.
		EXPECT_EQ(desc.structStride, 0u) << buffer.Name;
		EXPECT_FALSE(desc.canHaveTypedViews || desc.isVertexBuffer || desc.isIndexBuffer || desc.isConstantBuffer ||
			desc.isDrawIndirectArgs || desc.isAccelStructBuildInput || desc.isAccelStructStorage ||
			desc.isShaderBindingTable || desc.isVolatile || desc.isVirtual) << buffer.Name;
	}
	EXPECT_EQ(CRayCounters::MakeReadbackBufferDesc().initialState, nvrhi::ResourceStates::CopyDest);
}

// The totals in a readback buffer's 104 bytes: each slot's 64 bits at slot x 8, the low word the shaders add to first,
// then the high word they carry into when it wraps (CounterAdd in Common/RayTracing.hlsli).
TEST(RayCounters, ReadTotalsReadsEachSlotAtItsOffsetTheLowWordFirst)
{
	uint8 bytes[CRayCounters::GetBufferBytes()] = {};
	for (uint32 slot = 0; slot < RC_Count; ++slot)
	{
		PutWord(bytes + slot * 8u, 0x10000u * (slot + 1u) + slot);
		PutWord(bytes + slot * 8u + 4u, slot);
	}
	// A low word of 0xFFFFFFFF and a carry of 1 in the high word.
	PutWord(bytes + RC_RussianRoulette * 8u, 0xFFFFFFFFu);
	PutWord(bytes + RC_RussianRoulette * 8u + 4u, 1u);

	const SRayCounters totals = CRayCounters::ReadTotals(bytes);
	for (uint32 slot = 0; slot < RC_Count; ++slot)
	{
		if (slot != RC_RussianRoulette)
		{
			const uint64 expectedValue = (static_cast<uint64>(slot) << 32u) | (0x10000u * (slot + 1u) + slot);
			EXPECT_EQ(totals.Values[slot], expectedValue) << "slot " << slot;
		}
	}
	EXPECT_EQ(totals.Values[RC_RussianRoulette], 0x1FFFFFFFFull);
}
