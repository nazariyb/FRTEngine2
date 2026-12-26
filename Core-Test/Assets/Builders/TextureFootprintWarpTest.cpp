// The texture layout against D3D12 itself (Assets/Types/TextureTypes.h; AssetManager-Design §7.13, §11.3, §15 I25; M8
// decisions 23 and 24; piece K8b). Invariant: for every range of mips the Texture builder plans - each chunk of
// PlanTextureChunks (a mip alone, the tail's range, and a band as a one-mip texture of its width and rows: the
// TEXTURE_REGION source layout) and the whole chain - over every width and height in 1, 2, 4 .. 4096, a set of odd sizes
// and the band and tail edges, with the full chain and with one mip (Mips: None; a MaxSize cut is the full chain of a
// smaller size, which the sweep holds), ComputeTextureFootprints' offsets, widths, heights, row pitches, row counts and row
// bytes and its TotalBytes equal ID3D12Device::GetCopyableFootprints' on WARP (GpuTestSupport's QueryCopyableFootprints,
// R8G8B8A8_TYPELESS, base offset 0), and each chunk's RawSize - what the builder writes and DirectStorage's UncompressedSize
// takes - is WARP's TotalBytes for its range. WarpBackendTest checks a sample; this is the sweep (194 sizes, about 1,300 queries,
// well under a second once the WARP device exists). WARP is the software adapter, not a hardware device: no GPU lock, the
// normal suite (decision 40). Dev and non-Headless builds only: GpuTestSupport is compiled out of Release and *-Headless.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)

#include <cstdio>
#include <optional>
#include <utility>
#include <vector>

#include "Assets/Types/TextureTypes.h"
#include "Containers/String.h"
#include "Graphics/Render/RHI/GpuTestSupport.h"

using namespace frt;
using namespace frt::assets;


namespace
{
// Compares one range: Width x Height of MipCount mips, subresources [First, First + Count), against WARP. Returns WARP's
// TotalBytes (0 after a failure).
uint64 ExpectRangeIsWarps (uint32 Width, uint32 Height, uint32 MipCount, uint32 First, uint32 Count, uint32& Queries)
{
	std::vector<STextureFootprint> warp(Count);
	const std::optional<uint64> warpTotal =
		graphics::rhi::gputest::QueryCopyableFootprints(Width, Height, MipCount, First, Count, warp);
	++Queries;
	if (!warpTotal.has_value())
	{
		ADD_FAILURE() << "WARP refused " << Width << "x" << Height << " of " << MipCount << " mips, " << First << "+"
			<< Count;
		return 0u;
	}
	std::vector<STextureFootprint> computed(Count);
	const uint64 total = ComputeTextureFootprints(Width, Height, First, Count, computed);
	EXPECT_EQ(total, *warpTotal) << Width << "x" << Height << " of " << MipCount << " mips, " << First << "+" << Count;
	for (uint32 i = 0u; i < Count; ++i)
	{
		const STextureFootprint& c = computed[i];
		const STextureFootprint& w = warp[i];
		EXPECT_TRUE(c == w) << Width << "x" << Height << " mip " << First + i << ": offset " << c.Offset << "/"
			<< w.Offset << ", size " << c.Width << "x" << c.Height << "/" << w.Width << "x" << w.Height
			<< ", pitch " << c.RowPitch << "/" << w.RowPitch << ", rows " << c.RowCount << "/"
			<< w.RowCount << ", row bytes " << c.RowBytes << "/" << w.RowBytes << " (computed/WARP)";
	}
	return *warpTotal;
}

// Every range the builder plans for Width x Height of MipCount mips: the whole chain, then each chunk.
void ExpectPlanIsWarps (uint32 Width, uint32 Height, uint32 MipCount, uint32& Queries, uint32& Bands, uint32& Tails)
{
	STexturePlan plan;
	FString error;
	ASSERT_TRUE(PlanTextureChunks(Width, Height, MipCount, plan, &error)) << error.CStr();
	EXPECT_EQ(plan.FootprintBytes, ExpectRangeIsWarps(Width, Height, MipCount, 0u, MipCount, Queries))
		<< Width << "x" << Height << " of " << MipCount << " mips: the header's FootprintBytes";
	for (const STextureChunk& chunk : plan.Chunks)
	{
		const FString name = GetTextureChunkName(chunk);
		if (chunk.Kind == ETextureChunkKind::Band)
		{
			// A band: a one-mip texture of the mip's width and the band's rows.
			++Bands;
			EXPECT_EQ(
				chunk.RawSize, ExpectRangeIsWarps(plan.Mips[chunk.Mip].Width, chunk.RowCount, 1u, 0u, 1u, Queries))
				<< Width << "x" << Height << " " << name.CStr();
			EXPECT_LE(chunk.RawSize, TextureChunkMaxBytes);
			continue;
		}
		Tails += chunk.Kind == ETextureChunkKind::Tail ? 1u : 0u;
		EXPECT_EQ(chunk.RawSize, ExpectRangeIsWarps(Width, Height, MipCount, chunk.Mip, chunk.MipCount, Queries))
			<< Width << "x" << Height << " " << name.CStr();
	}
}
}


TEST(TextureFootprintWarpTest, EveryRangeTheBuilderPlansHasWarpsFootprintsAndEveryChunkWarpsTotal)
{
	FString error;
	ASSERT_NE(graphics::rhi::gputest::GetWarpDevice(&error), nullptr) << error.CStr();

	std::vector<std::pair<uint32, uint32>> sizes;
	for (uint32 width = 1u; width <= 4096u; width *= 2u)
	{
		for (uint32 height = 1u; height <= 4096u; height *= 2u)
		{
			sizes.emplace_back(width, height);
		}
	}
	// Odd sizes, and the edges: the 64 KiB tail threshold (128x128 is its own chunk, 128x127 and 64x64 are not), the 16 MiB
	// chunk (2048x2048 exactly is one chunk; 2049 wide or high is banded), several bands (4096x4096, 16384x1024), a band
	// of one row's worth (16384x16384's 16 MiB rows: 256 to a band), and the largest side.
	const std::pair<uint32, uint32> odd[] = {
		{ 3u, 5u }, { 5u, 3u }, { 7u, 1u }, { 1u, 9u }, { 127u, 129u }, { 129u, 127u }, { 128u, 127u }, { 127u, 128u },
		{ 255u, 257u }, { 300u, 200u }, { 513u, 511u }, { 1000u, 1u }, { 1u, 1000u }, { 1023u, 1025u },
		{ 2049u, 2048u }, { 2048u, 2049u }, { 2049u, 2049u }, { 4095u, 4097u }, { 4097u, 4095u },
		{ 6000u, 3000u }, { 12345u, 6789u }, { 16384u, 1024u }, { 16384u, 1u }, { 1u, 16384u }, { 16384u, 16384u },
	};
	sizes.insert(sizes.end(), std::begin(odd), std::end(odd));

	uint32 queries = 0u;
	uint32 bands = 0u;
	uint32 tails = 0u;
	for (const auto& [width, height] : sizes)
	{
		SCOPED_TRACE(FString::Format("{}x{}", width, height).CStr());
		const uint32 chain = ComputeTextureMipCount(width, height);
		ExpectPlanIsWarps(width, height, chain, queries, bands, tails);   // the full chain (Mips: Box)
		if (chain > 1u)
		{
			ExpectPlanIsWarps(width, height, 1u, queries, bands, tails);   // Mips: None
		}
	}
	EXPECT_GT(bands, 0u) << "the sweep reached banded mips";
	EXPECT_GT(tails, 0u) << "and tails";
	std::printf(
		"[ warp     ] %u sizes, %u queries, %u bands, %u tails\n", static_cast<uint32>(sizes.size()), queries, bands,
		tails);
}

#endif
