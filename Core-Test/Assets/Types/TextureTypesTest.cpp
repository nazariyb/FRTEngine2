// A cooked texture's formats (Assets/Types/TextureTypes.h; AssetManager-Design §7.13, §11.3, §14.2; M8 decisions 21, 23,
// 24, 26; piece S0b). Invariants:
// - a mip's footprint is GetCopyableFootprints' for RGBA8: rows of width * 4 bytes padded to 256, the last row unpadded,
//   consecutive subresources of a range at 512-byte offsets from its start, the total ending at the last row's tight end
//   (hand-computed values for odd and power-of-two sizes; the general rule over 1x1 .. 4096x4096 and odd sizes);
// - the chunk plan puts a mip whose footprint is fewer than 65,536 bytes in the Tail and one above 16 MiB in bands of
//   whole rows, each at most 16 MiB (a 128x128 mip is its own chunk, a 64x64 one joins the tail, 2048x2048 is one chunk,
//   2049x2048 two bands), and every chunk's size is its range's footprint total;
// - the chunk writer and the mip reader are inverse: every texel back, every padding byte zero;
// - the Header payload round-trips through the container, and a reader refuses each malformed field once, saying which;
// - the Variants parser takes space-separated colour-space names and refuses an unknown, repeated or main-space name;
//   variant labels round-trip.
// Compiled into Release (the texture type and the pool read these), so every case runs in every configuration. The
// footprints' agreement with WARP is TextureFootprintWarpTest's (K8b).
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <vector>

#include "Assets/Types/TextureTypes.h"
#include "Hash/StableHash.h"

using namespace frt;
using namespace frt::assets;


namespace
{
uint64 AlignUp (uint64 Value, uint64 Alignment)
{
	return (Value + Alignment - 1u) / Alignment * Alignment;
}

// The sizes the rule is checked over: every power of two 1..4096 squared, and odd and lopsided ones.
std::vector<std::pair<uint32, uint32>> TestSizes ()
{
	std::vector<std::pair<uint32, uint32>> sizes;
	for (uint32 size = 1u; size <= 4096u; size *= 2u)
	{
		sizes.emplace_back(size, size);
	}
	const std::pair<uint32, uint32> odd[] = {
		{ 3u, 5u },
		{ 17u, 1u },
		{ 1u, 17u },
		{ 255u, 129u },
		{ 257u, 257u },
		{ 1000u, 750u },
		{ 4095u, 1u },
		{ 1u, 4095u },
		{ 333u, 4096u },
		{ 2049u, 2048u },
		{ 63u, 64u },
		{ 65u, 63u }
	};
	sizes.insert(sizes.end(), std::begin(odd), std::end(odd));
	return sizes;
}

// Deterministic texels of a mip: what the chunk round trip checks.
std::vector<uint8> MakeTight (uint32 Width, uint32 Height, uint32 Mip)
{
	std::vector<uint8> bytes(static_cast<size_t>(Width) * Height * 4u);
	for (size_t i = 0u; i < bytes.size(); ++i)
	{
		bytes[i] = static_cast<uint8>((i * 31u + Mip * 7u + (i >> 10u)) & 0xFFu);
	}
	return bytes;
}

std::vector<std::vector<uint8>> MakeMips (const STexturePlan& Plan)
{
	std::vector<std::vector<uint8>> mips;
	for (uint32 mip = 0u; mip < Plan.MipCount; ++mip)
	{
		mips.push_back(MakeTight(Plan.Mips[mip].Width, Plan.Mips[mip].Height, mip));
	}
	return mips;
}

STexturePlan Plan (uint32 Width, uint32 Height, uint32 MipCount = 0u)
{
	STexturePlan plan;
	FString error;
	EXPECT_TRUE(PlanTextureChunks(
		Width, Height, MipCount != 0u ? MipCount : ComputeTextureMipCount(Width, Height), plan, &error))
		<< error.CStr();
	return plan;
}

// A good texture header: 300x200, every mip, Linear, a mean colour.
std::vector<uint8> GoodHeader ()
{
	SCookedTexture texture = MakeCookedTexture(Plan(300u, 200u), ETextureColorSpace::Linear);
	const float mean[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
	texture.SetMeanColor(mean);
	std::vector<uint8> header;
	FString error;
	EXPECT_TRUE(WriteCookedTextureHeader(texture, header, &error)) << error.CStr();
	return header;
}

// The payload's offset in GoodHeader's bytes.
uint32 PayloadOffsetOf (const std::vector<uint8>& Header)
{
	return static_cast<uint32>(ReadCookedLe(Header, 44u, 4u));
}

void Poke (std::vector<uint8>& Bytes, uint64 Offset, uint64 Value, uint32 Size)
{
	for (uint32 i = 0u; i < Size; ++i)
	{
		Bytes[static_cast<size_t>(Offset) + i] = static_cast<uint8>(Value >> (8u * i));
	}
}
}


TEST(TextureTypesTest, TheMipChainIsFloorLog2OfTheLargerSidePlusOne)
{
	EXPECT_EQ(ComputeTextureMipCount(1u, 1u), 1u);
	EXPECT_EQ(ComputeTextureMipCount(2u, 1u), 2u);
	EXPECT_EQ(ComputeTextureMipCount(3u, 5u), 3u);
	EXPECT_EQ(ComputeTextureMipCount(256u, 256u), 9u);
	EXPECT_EQ(ComputeTextureMipCount(4095u, 1u), 12u);
	EXPECT_EQ(ComputeTextureMipCount(4096u, 1u), 13u);
	EXPECT_EQ(ComputeTextureMipCount(16384u, 16384u), 15u);
}

TEST(TextureTypesTest, HandComputedFootprintsOfAnOddAndAPowerOfTwoTexture)
{
	// 3x5: 3x5, 1x2, 1x1. Rows of 12, 4 and 4 bytes, each padded to 256; offsets 0, 1536 (1036 up to 512), 2048 (1796 up).
	STextureFootprint odd[3];
	EXPECT_EQ(ComputeTextureFootprints(3u, 5u, 0u, 3u, odd), 2052u);
	EXPECT_EQ(odd[0], (STextureFootprint { 0u, 3u, 5u, 256u, 5u, 12u }));
	EXPECT_EQ(odd[1], (STextureFootprint { 1536u, 1u, 2u, 256u, 2u, 4u }));
	EXPECT_EQ(odd[2], (STextureFootprint { 2048u, 1u, 1u, 256u, 1u, 4u }));

	// 256x256, nine mips: the last row of each unpadded, then the next offset rounded up to 512.
	STextureFootprint chain[9];
	EXPECT_EQ(ComputeTextureFootprints(256u, 256u, 0u, 9u, chain), 359940u);
	const uint64 offsets[9] = { 0u, 262144u, 327680u, 344064u, 352256u, 356352u, 358400u, 359424u, 359936u };
	const uint32 pitches[9] = { 1024u, 512u, 256u, 256u, 256u, 256u, 256u, 256u, 256u };
	for (uint32 mip = 0u; mip < 9u; ++mip)
	{
		EXPECT_EQ(chain[mip].Offset, offsets[mip]) << "mip " << mip;
		EXPECT_EQ(chain[mip].RowPitch, pitches[mip]) << "mip " << mip;
		EXPECT_EQ(chain[mip].Width, 256u >> mip);
		EXPECT_EQ(chain[mip].RowBytes, (256u >> mip) * 4u);
	}
	// A range from mip 4: offsets from the range's own start.
	STextureFootprint tail[5];
	EXPECT_EQ(ComputeTextureFootprints(256u, 256u, 4u, 5u, tail), 7684u);
	EXPECT_EQ(tail[0].Offset, 0u);
	EXPECT_EQ(tail[1].Offset, 4096u);
	EXPECT_EQ(tail[4].Offset, 7680u);

	EXPECT_EQ(ComputeTextureFootprints(256u, 256u, 0u, 9u, {}), 359940u) << "the total alone";
	EXPECT_EQ(ComputeTextureFootprints(256u, 256u, 9u, 1u, {}), 0u) << "past the chain";
	EXPECT_EQ(ComputeTextureFootprints(256u, 256u, 0u, 0u, {}), 0u);
	EXPECT_EQ(ComputeTextureFootprints(0u, 256u, 0u, 1u, {}), 0u);
}

TEST(TextureTypesTest, EveryFootprintIsItsRowsAtA256BytePitchWithTheLastUnpaddedAt512ByteOffsets)
{
	for (const auto& [width, height] : TestSizes())
	{
		SCOPED_TRACE(FString::Format("{}x{}", width, height).CStr());
		const uint32 mips = ComputeTextureMipCount(width, height);
		std::vector<STextureFootprint> footprints(mips);
		const uint64 total = ComputeTextureFootprints(width, height, 0u, mips, footprints);
		uint64 end = 0u;
		for (uint32 mip = 0u; mip < mips; ++mip)
		{
			const STextureFootprint& f = footprints[mip];
			EXPECT_EQ(f.Width, std::max(1u, width >> mip));
			EXPECT_EQ(f.Height, std::max(1u, height >> mip));
			EXPECT_EQ(f.RowBytes, f.Width * 4u);
			EXPECT_EQ(f.RowPitch % 256u, 0u);
			EXPECT_GE(f.RowPitch, f.RowBytes);
			EXPECT_LT(f.RowPitch - f.RowBytes, 256u) << "the smallest pitch that holds a row";
			EXPECT_EQ(f.RowCount, f.Height);
			EXPECT_EQ(f.Offset % 512u, 0u);
			EXPECT_EQ(f.Offset, mip == 0u ? 0u : AlignUp(end, 512u))
				<< "the next 512-byte boundary after the previous mip";
			end = f.Offset + static_cast<uint64>(f.RowPitch) * (f.RowCount - 1u) + f.RowBytes;
		}
		EXPECT_EQ(total, end) << "the total ends at the last row's tight end";
	}
}

TEST(TextureTypesTest, TheTailAndBandThresholdsSitAtTheirEdges)
{
	// A 128x128 mip's footprint is 65,536 bytes exactly: its own chunk; 64x64 and smaller join the Tail.
	{
		const STexturePlan plan = Plan(128u, 128u);
		ASSERT_EQ(plan.Chunks.size(), 2u);
		EXPECT_EQ(plan.Chunks[0], (STextureChunk { ETextureChunkKind::Mip, 0u, 1u, 0u, 0u, 128u, 65536u }));
		EXPECT_EQ(plan.Chunks[1].Kind, ETextureChunkKind::Tail);
		EXPECT_EQ(plan.Chunks[1].Mip, 1u);
		EXPECT_EQ(plan.Chunks[1].MipCount, 7u);
		EXPECT_EQ(plan.Chunks[1].RawSize, ComputeTextureFootprints(128u, 128u, 1u, 7u, {}));
		EXPECT_EQ(plan.Mips[1].FirstBulk, 1u);
		EXPECT_EQ(plan.Mips[1].OffsetInBulk, 0u);
		EXPECT_GT(plan.Mips[2].OffsetInBulk, 0u);
	}
	// 128x127: 512 * 126 + 512 = 65,024 bytes, fewer: the whole texture is the Tail.
	{
		const STexturePlan plan = Plan(128u, 127u);
		ASSERT_EQ(plan.Chunks.size(), 1u);
		EXPECT_EQ(plan.Chunks[0].Kind, ETextureChunkKind::Tail);
		EXPECT_EQ(plan.Chunks[0].Mip, 0u);
	}
	// 64x64: header plus Tail only.
	{
		const STexturePlan plan = Plan(64u, 64u);
		ASSERT_EQ(plan.Chunks.size(), 1u);
		EXPECT_EQ(plan.Chunks[0].Kind, ETextureChunkKind::Tail);
		EXPECT_EQ(plan.Chunks[0].MipCount, 7u);
	}
	// 2048x2048: 16 MiB exactly, one chunk (Demo's largest mip is not banded).
	{
		const STexturePlan plan = Plan(2048u, 2048u);
		EXPECT_EQ(plan.Chunks[0], (STextureChunk { ETextureChunkKind::Mip, 0u, 1u, 0u, 0u, 2048u, 16u << 20u }));
		EXPECT_EQ(plan.Mips[0].BulkCount, 1u);
	}
	// 2049x2048: rows of 8196 bytes at a pitch of 8448 make 17,301,252 bytes: two bands, the first the most rows that fit.
	{
		const STexturePlan plan = Plan(2049u, 2048u);
		ASSERT_GE(plan.Chunks.size(), 2u);
		EXPECT_EQ(plan.Mips[0].BulkCount, 2u);
		EXPECT_EQ(plan.Mips[0].RowsPerBand, 1985u);
		EXPECT_EQ(
			plan.Chunks[0],
			(STextureChunk { ETextureChunkKind::Band, 0u, 1u, 0u, 0u, 1985u, 8448ull * 1984u + 8196u }));
		EXPECT_EQ(
			plan.Chunks[1], (STextureChunk { ETextureChunkKind::Band, 0u, 1u, 1u, 1985u, 63u, 8448ull * 62u + 8196u }));
		EXPECT_LE(plan.Chunks[0].RawSize, 16u << 20u);
		EXPECT_GT(plan.Chunks[0].RawSize + 8448u, 16u << 20u) << "one more row would not fit";
		EXPECT_EQ(plan.Chunks[2].Kind, ETextureChunkKind::Mip) << "mip 1 (1024x1024, 4 MiB) is its own chunk";
		EXPECT_EQ(plan.Mips[1].FirstBulk, 2u);
	}
	// 4096x4096: 64 MiB in four bands of 1024 rows, each 16 MiB exactly.
	{
		const STexturePlan plan = Plan(4096u, 4096u);
		EXPECT_EQ(plan.Mips[0].BulkCount, 4u);
		for (uint32 band = 0u; band < 4u; ++band)
		{
			EXPECT_EQ(plan.Chunks[band].RowCount, 1024u);
			EXPECT_EQ(plan.Chunks[band].RawSize, 16u << 20u);
		}
	}
	EXPECT_EQ(GetTextureChunkName(STextureChunk { ETextureChunkKind::Mip, 3u }), "Mip3");
	EXPECT_EQ(GetTextureChunkName(STextureChunk { ETextureChunkKind::Band, 0u, 1u, 1u }), "Mip0Band1");
	EXPECT_EQ(GetTextureChunkName(STextureChunk { ETextureChunkKind::Tail, 5u, 4u }), "Tail");
}

TEST(TextureTypesTest, EveryPlanCoversEachMipOnceAndEachChunkIsItsRangesFootprint)
{
	for (const auto& [width, height] : TestSizes())
	{
		SCOPED_TRACE(FString::Format("{}x{}", width, height).CStr());
		const STexturePlan plan = Plan(width, height);
		uint64 tight = 0u;
		for (uint32 mip = 0u; mip < plan.MipCount; ++mip)
		{
			const SCookedTextureMip& entry = plan.Mips[mip];
			tight += static_cast<uint64>(entry.Width) * entry.Height * 4u;
			ASSERT_LT(entry.FirstBulk + entry.BulkCount - 1u, plan.Chunks.size());
			uint32 rows = 0u;
			for (uint32 band = 0u; band < entry.BulkCount; ++band)
			{
				const STextureChunk& chunk = plan.Chunks[entry.FirstBulk + band];
				EXPECT_LE(chunk.RawSize, 16u << 20u);
				if (chunk.Kind == ETextureChunkKind::Tail)
				{
					EXPECT_LT(ComputeTextureFootprints(width, height, mip, 1u, {}), 65536u);
					rows += entry.RowCount;
				}
				else
				{
					EXPECT_EQ(chunk.Mip, mip);
					EXPECT_EQ(chunk.FirstRow, rows);
					rows += chunk.RowCount;
				}
			}
			EXPECT_EQ(rows, entry.RowCount);
		}
		for (const STextureChunk& chunk : plan.Chunks)
		{
			if (chunk.Kind == ETextureChunkKind::Band)
			{
				EXPECT_EQ(
					chunk.RawSize,
					GetTextureRowsBytes(
						plan.Mips[chunk.Mip].RowPitch, plan.Mips[chunk.Mip].Width * 4u, chunk.RowCount));
			}
			else
			{
				EXPECT_EQ(chunk.RawSize, ComputeTextureFootprints(width, height, chunk.Mip, chunk.MipCount, {}));
			}
		}
		EXPECT_EQ(plan.TightBytes, tight);
		EXPECT_EQ(plan.FootprintBytes, ComputeTextureFootprints(width, height, 0u, plan.MipCount, {}));
	}
}

TEST(TextureTypesTest, APlanRefusesNoTexelsASideOver16384AndAMipCountOutsideTheChain)
{
	STexturePlan plan;
	FString error;
	EXPECT_FALSE(PlanTextureChunks(0u, 4u, 1u, plan, &error));
	EXPECT_FALSE(PlanTextureChunks(16385u, 4u, 1u, plan, &error));
	EXPECT_TRUE(error.Contains("16384")) << error.CStr();
	EXPECT_FALSE(PlanTextureChunks(4u, 4u, 0u, plan, &error));
	EXPECT_FALSE(PlanTextureChunks(4u, 4u, 4u, plan, &error)) << "a 4x4 chain has 3 mips";
	EXPECT_TRUE(PlanTextureChunks(4u, 4u, 3u, plan, &error));
	EXPECT_TRUE(PlanTextureChunks(1024u, 1024u, 1u, plan, &error)) << "Mips: None keeps mip 0 alone";
	EXPECT_EQ(plan.Chunks.size(), 1u);
}

TEST(TextureTypesTest, ChunksWrittenFromTightMipsReadBackToTheSameTexelsWithZeroPadding)
{
	const std::pair<uint32, uint32> sizes[] = { { 300u, 200u }, { 3u, 5u }, { 2049u, 2048u } };
	for (const auto& [width, height] : sizes)
	{
		SCOPED_TRACE(FString::Format("{}x{}", width, height).CStr());
		const STexturePlan plan = Plan(width, height);
		const std::vector<std::vector<uint8>> mips = MakeMips(plan);
		std::vector<std::vector<uint8>> chunks(plan.Chunks.size());
		for (size_t i = 0u; i < plan.Chunks.size(); ++i)
		{
			ASSERT_TRUE(WriteTextureChunk(plan, plan.Chunks[i], mips, chunks[i]));
			EXPECT_EQ(chunks[i].size(), plan.Chunks[i].RawSize);
		}
		std::vector<std::span<const uint8>> bulk(chunks.begin(), chunks.end());
		for (uint32 mip = 0u; mip < plan.MipCount; ++mip)
		{
			std::vector<uint8> tight;
			ASSERT_TRUE(ReadTextureMipTight(plan, mip, bulk, tight));
			EXPECT_TRUE(tight == mips[mip]) << "mip " << mip;
		}
		// Every byte no texel was copied to is zero: the bytes summed over the chunks equal the texels' sum.
		uint64 laid = 0u;
		uint64 texels = 0u;
		for (const std::vector<uint8>& chunk : chunks)
		{
			for (const uint8 byte : chunk)
			{
				laid += byte;
			}
		}
		for (const std::vector<uint8>& mip : mips)
		{
			for (const uint8 byte : mip)
			{
				texels += byte;
			}
		}
		EXPECT_EQ(laid, texels);
	}
	// A mip of the wrong size and a missing or short chunk are refused.
	const STexturePlan plan = Plan(300u, 200u);
	std::vector<std::vector<uint8>> mips = MakeMips(plan);
	mips[0].pop_back();
	std::vector<uint8> out;
	EXPECT_FALSE(WriteTextureChunk(plan, plan.Chunks[0], mips, out));
	std::vector<uint8> shortChunk(static_cast<size_t>(plan.Chunks[0].RawSize) - 1u);
	const std::span<const uint8> one[] = { shortChunk };
	EXPECT_FALSE(ReadTextureMipTight(plan, 0u, one, out));
	EXPECT_FALSE(ReadTextureMipTight(plan, plan.MipCount - 1u, one, out)) << "the tail's chunk is missing";
}

TEST(TextureTypesTest, TheHeaderPayloadRoundTripsThroughTheContainer)
{
	const std::vector<uint8> header = GoodHeader();
	SCookedContainerView view;
	FString error;
	ASSERT_TRUE(ReadCookedContainer(header, view, error)) << error.CStr();
	EXPECT_EQ(view.TypeId, hash::Xxh3_64(FStringView("frt.Texture")));
	EXPECT_EQ(view.TypeVersion, TextureTypeVersion);
	EXPECT_EQ(view.ImportCount, 0u);
	EXPECT_EQ(view.PayloadOffset % 16u, 0u) << "padded to CookedPayloadAlignment";
	const STexturePlan plan = Plan(300u, 200u);
	ASSERT_EQ(view.BulkCount, plan.Chunks.size());
	for (uint32 i = 0u; i < view.BulkCount; ++i)
	{
		EXPECT_EQ(
			view.GetBulk(i),
			(SCookedBulkEntry {
				static_cast<uint16>(i + 1u), CookedBulkKindBulk, CookedDestinationGpuTexture, 0u, plan.Chunks[i].RawSize
			}));
	}
	EXPECT_EQ(view.Payload.size(), CookedTexturePayloadBytes + plan.MipCount * CookedTextureMipBytes);

	SCookedTexture texture;
	ASSERT_TRUE(ReadCookedTexturePayload(view, texture, error)) << error.CStr();
	EXPECT_EQ(texture.Format, ETextureFormat::Rgba8Unorm);
	EXPECT_EQ(texture.ColorSpace, ETextureColorSpace::Linear);
	EXPECT_EQ(texture.Width, 300u);
	EXPECT_EQ(texture.Height, 200u);
	EXPECT_EQ(texture.ArraySize, 1u);
	EXPECT_EQ(texture.GetMeanColor(), (std::array<float, 4> { 0.25f, 0.5f, 0.75f, 1.0f }));
	EXPECT_EQ(texture.TightBytes, plan.TightBytes);
	EXPECT_EQ(texture.FootprintBytes, plan.FootprintBytes);
	EXPECT_EQ(texture.Mips, plan.Mips);

	std::vector<uint8> again;
	ASSERT_TRUE(WriteCookedTextureHeader(texture, again));
	EXPECT_EQ(again, header) << "written again, byte for byte";
	SCookedTexture direct;
	EXPECT_TRUE(ReadCookedTextureHeader(header, direct, error)) << error.CStr();
	EXPECT_EQ(direct.Mips, texture.Mips);

	// A texture whose mip table is not its plan's is not written.
	SCookedTexture wrong = texture;
	wrong.Mips[1].RowPitch += 256u;
	std::vector<uint8> refused;
	EXPECT_FALSE(WriteCookedTextureHeader(wrong, refused, &error));
	EXPECT_TRUE(refused.empty());
}

TEST(TextureTypesTest, AReaderRefusesEachMalformedFieldOnceNamingIt)
{
	const std::vector<uint8> good = GoodHeader();
	const uint32 payload = PayloadOffsetOf(good);
	const uint32 mip1 = payload + CookedTexturePayloadBytes + CookedTextureMipBytes;
	const uint32 bulk = CookedLayoutHeaderBytes;   // no import: the bulk table follows the header
	struct SCase
	{
		const char* Name;
		uint64 Offset;
		uint64 Value;
		uint32 Size;
		const char* Expected;
	};
	const SCase cases[] = {
		{ "type id", 16u, 1u, 8u, "another type" },
		{ "type version", 6u, 2u, 2u, "layout version 2" },
		{ "schema hash", 24u, 7u, 8u, "imports, a schema or a layout" },
		{ "layout hash", 32u, 7u, 8u, "imports, a schema or a layout" },
		{ "format", payload + 0u, 2u, 2u, "texture format 2" },
		{ "colour space", payload + 2u, 3u, 1u, "colour space 3" },
		{ "mip count 0", payload + 3u, 0u, 1u, "no texture" },
		{ "mip count past the chain", payload + 3u, 10u, 1u, "no texture" },
		{ "width 0", payload + 4u, 0u, 4u, "no texture" },
		{ "height", payload + 8u, 201u, 4u, "tight bytes" },
		{ "array size", payload + 12u, 2u, 2u, "array size 2" },
		{ "reserved", payload + 14u, 1u, 2u, "reserved bytes" },
		{ "tight bytes", payload + 32u, 1u, 8u, "tight bytes 1" },
		{ "footprint bytes", payload + 40u, 1u, 8u, "footprint bytes 1" },
		{ "a mip's row pitch", mip1 + 8u, 1024u, 4u, "mip 1's table entry" },
		{ "a mip's first chunk", mip1 + 16u, 0u, 2u, "mip 1's table entry" },
		{ "a mip's offset", mip1 + 24u, 512u, 8u, "mip 1's table entry" },
		{ "a bulk entry's kind", bulk + 2u, CookedBulkKindRaw, 1u, "bulk entry 0" },
		{ "a bulk entry's destination", bulk + 3u, CookedDestinationCpu, 1u, "bulk entry 0" },
		{ "a bulk entry's flags", bulk + 4u, 1u, 4u, "bulk entry 0" },
		{ "a bulk entry's size", bulk + 8u, 5u, 8u, "bulk entry 0" },
	};
	for (const SCase& malformed : cases)
	{
		SCOPED_TRACE(malformed.Name);
		std::vector<uint8> bytes = good;
		Poke(bytes, malformed.Offset, malformed.Value, malformed.Size);
		SCookedTexture texture;
		FString error;
		EXPECT_FALSE(ReadCookedTextureHeader(bytes, texture, error));
		EXPECT_TRUE(error.Contains(malformed.Expected)) << error.CStr();
		EXPECT_TRUE(texture.Mips.empty()) << "nothing half read";
	}
	// The payload one byte longer than its mips, and one bulk entry fewer than its chunks (the container moved to match).
	{
		SCookedContainerView view;
		FString error;
		ASSERT_TRUE(ReadCookedContainer(good, view, error));
		std::vector<uint8> longer(view.Payload.begin(), view.Payload.end());
		longer.push_back(0u);
		std::vector<SCookedBulkEntry> entries;
		for (uint32 i = 0u; i < view.BulkCount; ++i)
		{
			entries.push_back(view.GetBulk(i));
		}
		SCookedContainerDesc desc;
		desc.TypeVersion = TextureTypeVersion;
		desc.TypeId = GetTextureTypeId();
		desc.Bulk = entries;
		desc.Payload = longer;
		std::vector<uint8> bytes;
		WriteCookedContainer(desc, bytes);
		SCookedTexture texture;
		EXPECT_FALSE(ReadCookedTextureHeader(bytes, texture, error));
		EXPECT_TRUE(error.Contains("not the")) << error.CStr();

		desc.Payload = view.Payload;
		entries.pop_back();
		desc.Bulk = entries;
		bytes.clear();
		WriteCookedContainer(desc, bytes);
		EXPECT_FALSE(ReadCookedTextureHeader(bytes, texture, error));
		EXPECT_TRUE(error.Contains("bulk chunks")) << error.CStr();

		const SCookedImport import { SGuid {}, 1u };
		desc.Imports = std::span<const SCookedImport>(&import, 1u);
		desc.Bulk = {};
		bytes.clear();
		WriteCookedContainer(desc, bytes);
		EXPECT_FALSE(ReadCookedTextureHeader(bytes, texture, error));
		EXPECT_TRUE(error.Contains("imports")) << error.CStr();
	}
	SCookedTexture texture;
	FString error;
	EXPECT_TRUE(ReadCookedTextureHeader(good, texture, error)) << "the unchanged header reads: " << error.CStr();
}

TEST(TextureTypesTest, TheColourSpaceValuesAndNamesArePinned)
{
	EXPECT_EQ(static_cast<uint8>(ETextureColorSpace::Srgb), 0u);
	EXPECT_EQ(static_cast<uint8>(ETextureColorSpace::Linear), 1u);
	EXPECT_EQ(static_cast<uint8>(ETextureColorSpace::Normal), 2u);
	EXPECT_EQ(static_cast<uint16>(ETextureFormat::Rgba8Unorm), 1u);
	EXPECT_EQ(GetTextureColorSpaceName(ETextureColorSpace::Srgb), "Srgb");
	EXPECT_EQ(GetTextureColorSpaceName(ETextureColorSpace::Linear), "Linear");
	EXPECT_EQ(GetTextureColorSpaceName(ETextureColorSpace::Normal), "Normal");
	EXPECT_EQ(ParseTextureColorSpaceName("Normal"), ETextureColorSpace::Normal);
	EXPECT_FALSE(ParseTextureColorSpaceName("normal").has_value()) << "byte for byte, as enum settings";
	EXPECT_FALSE(ParseTextureColorSpaceName("").has_value());
}

TEST(TextureTypesTest, VariantsAreSpaceSeparatedOtherSpacesInEnumOrder)
{
	std::vector<ETextureColorSpace> variants;
	FString error;
	EXPECT_TRUE(ParseTextureVariants("", ETextureColorSpace::Srgb, variants, error));
	EXPECT_TRUE(variants.empty());
	EXPECT_TRUE(ParseTextureVariants("  \t ", ETextureColorSpace::Srgb, variants, error));
	EXPECT_TRUE(variants.empty());
	EXPECT_TRUE(ParseTextureVariants("Linear", ETextureColorSpace::Srgb, variants, error)) << error.CStr();
	EXPECT_EQ(variants, std::vector<ETextureColorSpace>({ ETextureColorSpace::Linear }));
	EXPECT_TRUE(ParseTextureVariants("Normal  Linear", ETextureColorSpace::Srgb, variants, error)) << error.CStr();
	EXPECT_EQ(variants, std::vector<ETextureColorSpace>({ ETextureColorSpace::Linear, ETextureColorSpace::Normal }))
		<< "in enum order";
	EXPECT_TRUE(ParseTextureVariants("\tSrgb Normal ", ETextureColorSpace::Linear, variants, error)) << error.CStr();
	EXPECT_EQ(variants, std::vector<ETextureColorSpace>({ ETextureColorSpace::Srgb, ETextureColorSpace::Normal }));

	EXPECT_FALSE(ParseTextureVariants("Linear Bogus", ETextureColorSpace::Srgb, variants, error));
	EXPECT_TRUE(error.Contains("'Bogus' is no colour space")) << error.CStr();
	EXPECT_TRUE(variants.empty());
	EXPECT_FALSE(ParseTextureVariants("linear", ETextureColorSpace::Srgb, variants, error))
		<< "names are matched byte for byte";
	EXPECT_FALSE(ParseTextureVariants("Linear Normal Linear", ETextureColorSpace::Srgb, variants, error));
	EXPECT_TRUE(error.Contains("'Linear' is listed twice")) << error.CStr();
	EXPECT_FALSE(ParseTextureVariants("Normal", ETextureColorSpace::Normal, variants, error));
	EXPECT_TRUE(error.Contains("'Normal' is the main ColorSpace")) << error.CStr();
	EXPECT_FALSE(ParseTextureVariants("Linear,Normal", ETextureColorSpace::Srgb, variants, error))
		<< "spaces separate, not commas";
}

TEST(TextureTypesTest, VariantLabelsRoundTrip)
{
	for (const ETextureColorSpace space :
		{ ETextureColorSpace::Srgb, ETextureColorSpace::Linear, ETextureColorSpace::Normal })
	{
		const FStringView label = TextureVariantLabel(space);
		EXPECT_EQ(FString(label), FString::Format("variant:{}", GetTextureColorSpaceName(space)));
		EXPECT_EQ(ParseTextureVariantLabel(label), space);
	}
	EXPECT_FALSE(ParseTextureVariantLabel("variant:linear").has_value());
	EXPECT_FALSE(ParseTextureVariantLabel("variant:").has_value());
	EXPECT_FALSE(ParseTextureVariantLabel("image:Linear").has_value());
	EXPECT_FALSE(ParseTextureVariantLabel("Linear").has_value());
}
