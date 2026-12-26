// The texture kernel (Assets/Pipeline/Builders/TextureKernel.h; AssetManager-Design §7.7 rule 2, §14.2; M8 decisions 20,
// 22; piece K8a). Invariants, in every configuration (the kernel is compiled into Release, and packaged Release decodes
// through it until R8b's switch):
// - the committed sRGB tables are the runtime's std::pow formulas before M8: SrgbToLinear equals them for all 256 bytes,
//   and LinearToSrgb8, a search of 256 thresholds, gives what they give at each threshold, at the 64 floats on either side
//   of it and outside [0, 1]; DISABLED_LinearToSrgbTableEqualsPowForEveryFloat checks every float of [0, 1] (about
//   1.07e9, over the hardware threads: run by hand in each configuration, and by verify --nightly in Release);
// - the box chain is the runtime's: odd sizes clamp their last row and column, a normal that averages to zero becomes
//   (0, 0, 1), alpha is filtered linearly in every space, MaxTextureMips caps a longer chain and the mean colour is then
//   its last mip's first texel; MaxSize and Mips: None cut the chain after the mean, which stays the full chain's;
// - DecodeTextureImage counts every call (GetImagesDecodedCount), and decodes from memory exactly what stb's file API,
//   the runtime's decoder before M8, decodes from the file (four committed images, PNG and JPEG, read in place);
// - a PNG reaches stb only with its chunks inside the file: one that claims more bytes than are left is refused before
//   anything is allocated for it (the debug CRT's allocation hook counts), a critical chunk stb does not know is refused by
//   its name, and every PNG that decodes does so still, whatever follows its IEND and whatever a chunk's CRC says;
// - the kernel is pure: eight workers at once make the bytes one makes.
// The whole-Demo proof that the kernel reproduces the old runtime is TextureKernelGoldenTest.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <optional>
#include <thread>
#include <vector>

#include "TestCommon.h"

#include "Assets/DccFixtures.h"
#include "Assets/Pipeline/Builders/TextureKernel.h"
#include "Assets/Types/TextureTypes.h"
#include "Containers/String.h"
#include "EnginePaths.h"
#include "Platform/Platform.h"

#if FRT_BUILD_DEBUG
#include <crtdbg.h>
#endif

// stb_image compiled into this file alone, as the reference of the from-memory case: with its file API, which the engine's
// copy (in the texture kernel) compiles out, and the kernel's other options. STB_IMAGE_STATIC keeps every function
// internal to this file, so it never meets the engine's copy (Release links both into one executable). Core-Test has no
// include path to ThirdParty/Stb; third-party code, so no warnings.
#pragma warning(push, 0)
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#include "../../../ThirdParty/Stb/stb_image.h"
#pragma warning(pop)


namespace frt::assets
{
// TextureKernel.cpp's seams of the sRGB table, declared here until TextureKernel.h (an S0 header) declares them.
FRT_CORE_API uint8 LinearToSrgb8ForTest (float Linear) noexcept;
FRT_CORE_API float GetLinearToSrgbThresholdForTest (uint8 Byte) noexcept;
}


using namespace frt;
using namespace frt::assets;


namespace
{
constexpr ETextureColorSpace Spaces[] = {
	ETextureColorSpace::Srgb, ETextureColorSpace::Linear, ETextureColorSpace::Normal
};

// The runtime's formulas before M8 (Graphics/Render/Scene/TextureManager.cpp at 3d88f45), verbatim: what the committed
// tables must equal. Not inlined, so a loop around them is never vectorized into another pow.
__declspec(noinline) float PowToLinear (uint32 Byte)
{
	const float c = static_cast<float>(Byte) / 255.0f;
	return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

__declspec(noinline) uint8 PowLinearToSrgb8 (float Linear)
{
	Linear = std::clamp(Linear, 0.0f, 1.0f);
	const float s = Linear <= 0.0031308f ? Linear * 12.92f : 1.055f * std::pow(Linear, 1.0f / 2.4f) - 0.055f;
	return static_cast<uint8>(std::clamp(s * 255.0f + 0.5f, 0.0f, 255.0f));
}

FString Bits (float Value)
{
	return FString::Format("{:08x}", std::bit_cast<uint32>(Value));
}

// A committed Demo image, read in place.
std::filesystem::path DemoImage (FStringView RelativeToContent)
{
	return paths::GetEngineDir() / "Templates" / "Demo" / "Content" / RelativeToContent.ToPath();
}

std::vector<uint8> ReadBytes (const std::filesystem::path& File)
{
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(File);
	EXPECT_TRUE(bytes.has_value()) << FString::FromPath(File).CStr();
	return bytes ? std::move(*bytes) : std::vector<uint8>();
}

STextureImage MakeImage (uint32 Width, uint32 Height, uint8 (*Texel)(uint32 X, uint32 Y, uint32 Channel))
{
	STextureImage image;
	image.Width = Width;
	image.Height = Height;
	image.Texels.resize(static_cast<size_t>(Width) * Height * 4u);
	for (uint32 y = 0u; y < Height; ++y)
	{
		for (uint32 x = 0u; x < Width; ++x)
		{
			for (uint32 c = 0u; c < 4u; ++c)
			{
				image.Texels[(static_cast<size_t>(y) * Width + x) * 4u + c] = Texel(x, y, c);
			}
		}
	}
	return image;
}

const uint8* TexelOf (const std::vector<uint8>& Mip, uint32 Width, uint32 X, uint32 Y)
{
	return Mip.data() + (static_cast<size_t>(Y) * Width + X) * 4u;
}

// Linear's filter of four texels' channel, as the runtime computed it: the sum of byte / 255 in sample order, a quarter of
// it, back to a byte rounding half up.
uint8 LinearAverage (uint8 A, uint8 B, uint8 C, uint8 D)
{
	float acc = 0.0f;
	acc += A / 255.0f;
	acc += B / 255.0f;
	acc += C / 255.0f;
	acc += D / 255.0f;
	return static_cast<uint8>(std::clamp(acc * 0.25f * 255.0f + 0.5f, 0.0f, 255.0f));
}

void ExpectSameMips (const STextureMips& A, const STextureMips& B, FStringView What)
{
	EXPECT_EQ(A.Width, B.Width) << What;
	EXPECT_EQ(A.Height, B.Height) << What;
	EXPECT_TRUE(A.Mips == B.Mips) << What << ": the mips' bytes differ";
	for (uint32 c = 0u; c < 4u; ++c)
	{
		EXPECT_EQ(std::bit_cast<uint32>(A.MeanColor[c]), std::bit_cast<uint32>(B.MeanColor[c]))
			<< What << ": mean channel " << c;
	}
}

// stb's file API on the image opened by its UTF-16 name: the runtime's decode before M8 (_wfopen_s, then
// stbi_load_from_file with 4 channels).
std::optional<STextureImage> DecodeThroughStbsFileApi (const std::filesystem::path& File)
{
	const std::filesystem::path mode(u"rb");
	std::FILE* file = nullptr;
	if (_wfopen_s(&file, File.c_str(), mode.c_str()) != 0 || file == nullptr)
	{
		return std::nullopt;
	}
	int width = 0;
	int height = 0;
	int channels = 0;
	stbi_uc* pixels = stbi_load_from_file(file, &width, &height, &channels, 4);
	std::fclose(file);
	if (pixels == nullptr)
	{
		return std::nullopt;
	}
	STextureImage image;
	image.Width = static_cast<uint32>(width);
	image.Height = static_cast<uint32>(height);
	image.Texels.assign(pixels, pixels + static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
	stbi_image_free(pixels);
	return image;
}
}


TEST(TextureKernelTest, TheSrgbToLinearTableIsTheStdPowFormulaForEveryByte)
{
	// A 1x1 image's mean colour is its texel through the table (Srgb), so all 256 entries are reached through the kernel's
	// own API; alpha is byte / 255.
	for (uint32 byte = 0u; byte < 256u; ++byte)
	{
		STextureImage image;
		image.Width = 1u;
		image.Height = 1u;
		image.Texels = {
			static_cast<uint8>(byte), static_cast<uint8>(byte), static_cast<uint8>(byte), static_cast<uint8>(byte)
		};
		STextureMips mips;
		ASSERT_TRUE(BuildTextureMips(image, ETextureColorSpace::Srgb, STextureMipOptions {}, mips));
		ASSERT_EQ(mips.Mips.size(), 1u);
		const float expected = PowToLinear(byte);
		for (uint32 c = 0u; c < 3u; ++c)
		{
			EXPECT_EQ(Bits(mips.MeanColor[c]), Bits(expected)) << "byte " << byte << " channel " << c;
		}
		EXPECT_EQ(Bits(mips.MeanColor[3]), Bits(static_cast<float>(byte) / 255.0f))
			<< "byte " << byte << ": alpha is linear";
	}
}

TEST(TextureKernelTest, EachLinearToSrgbThresholdAndTheSixtyFourFloatsOnEitherSideMapAsStdPowDoes)
{
	uint32 checked = 0u;
	for (uint32 byte = 0u; byte < 256u; ++byte)
	{
		const float threshold = GetLinearToSrgbThresholdForTest(static_cast<uint8>(byte));
		EXPECT_EQ(PowLinearToSrgb8(threshold), byte)
			<< "the threshold of " << byte << " (" << Bits(threshold).CStr() << ") is that byte's";
		if (byte > 0u)
		{
			const float below = std::nextafter(threshold, -std::numeric_limits<float>::infinity());
			EXPECT_EQ(PowLinearToSrgb8(below), byte - 1u) << "the float below the threshold of " << byte
				<< " is the byte below's: "
					"the threshold is the smallest float of its byte";
		}
		float down = threshold;
		float up = threshold;
		for (uint32 step = 0u; step <= 64u; ++step)
		{
			EXPECT_EQ(LinearToSrgb8ForTest(down), PowLinearToSrgb8(down))
				<< "at " << Bits(down).CStr() << ", " << step << " floats below the threshold of " << byte;
			EXPECT_EQ(LinearToSrgb8ForTest(up), PowLinearToSrgb8(up))
				<< "at " << Bits(up).CStr() << ", " << step << " floats above the threshold of " << byte;
			down = std::nextafter(down, -std::numeric_limits<float>::infinity());
			up = std::nextafter(up, std::numeric_limits<float>::infinity());
			checked += 2u;
		}
	}
	EXPECT_EQ(checked, 256u * 65u * 2u);

	// Outside [0, 1] the table gives what the clamp gave: 0 below and for NaN, 255 above.
	constexpr float infinity = std::numeric_limits<float>::infinity();
	for (const float value : {
		-0.0f, -1e-30f, -0.5f, -infinity, 1.0f, 1.0000001f, 2.0f, 1e30f, infinity,
		std::numeric_limits<float>::quiet_NaN()
	})
	{
		EXPECT_EQ(LinearToSrgb8ForTest(value), PowLinearToSrgb8(value)) << "at " << Bits(value).CStr();
	}
}

TEST(TextureKernelTest, OddSizesClampTheirLastRowAndColumn)
{
	// 5x3 -> 2x1 -> 1x1: each 2x2 block of the larger mip (the fifth column and the third row are left out, as the runtime
	// left them), then the 2x1 mip's single row read twice.
	const STextureImage image = MakeImage(5u, 3u, [] (uint32 X, uint32 Y, uint32 C) -> uint8
	{
		return static_cast<uint8>(C == 3u ? 255u - (X * 40u + Y * 30u) : (X * 40u + Y * 30u + C * 7u));
	});
	STextureMips mips;
	ASSERT_TRUE(BuildTextureMips(image, ETextureColorSpace::Linear, STextureMipOptions {}, mips));
	ASSERT_EQ(mips.Mips.size(), 3u) << "5x3, 2x1, 1x1";
	EXPECT_EQ(mips.Width, 5u);
	EXPECT_EQ(mips.Height, 3u);
	ASSERT_EQ(mips.Mips[1].size(), 2u * 1u * 4u);
	ASSERT_EQ(mips.Mips[2].size(), 4u);
	const auto& source = image.Texels;
	for (uint32 x = 0u; x < 2u; ++x)
	{
		for (uint32 c = 0u; c < 4u; ++c)
		{
			const uint8 expected = LinearAverage(
				TexelOf(source, 5u, 2u * x, 0u)[c], TexelOf(source, 5u, 2u * x + 1u, 0u)[c],
				TexelOf(source, 5u, 2u * x, 1u)[c], TexelOf(source, 5u, 2u * x + 1u, 1u)[c]);
			EXPECT_EQ(TexelOf(mips.Mips[1], 2u, x, 0u)[c], expected) << "mip 1 texel " << x << " channel " << c;
		}
	}
	for (uint32 c = 0u; c < 4u; ++c)
	{
		const uint8* row = mips.Mips[1].data();
		EXPECT_EQ(mips.Mips[2][c], LinearAverage(row[c], row[4u + c], row[c], row[4u + c]))
			<< "mip 2 channel " << c << ": the one row twice";
	}

	// 1x4 -> 1x2 -> 1x1: the single column read twice.
	const STextureImage column =
		MakeImage(1u, 4u, [] (uint32, uint32 Y, uint32 C) -> uint8 { return static_cast<uint8>(Y * 60u + C); });
	ASSERT_TRUE(BuildTextureMips(column, ETextureColorSpace::Linear, STextureMipOptions {}, mips));
	ASSERT_EQ(mips.Mips.size(), 3u);
	ASSERT_EQ(mips.Mips[1].size(), 8u);
	for (uint32 y = 0u; y < 2u; ++y)
	{
		for (uint32 c = 0u; c < 4u; ++c)
		{
			const uint8 a = column.Texels[(2u * y) * 4u + c];
			const uint8 b = column.Texels[(2u * y + 1u) * 4u + c];
			EXPECT_EQ(mips.Mips[1][y * 4u + c], LinearAverage(a, a, b, b)) << "mip 1 texel " << y << " channel " << c;
		}
	}
}

TEST(TextureKernelTest, ANormalThatAveragesToZeroBecomesStraightUp)
{
	// (0, 0, 0) is (-1, -1, -1) and (255, 255, 255) is (1, 1, 1), exactly: their average is the zero vector.
	const STextureImage image = MakeImage(
		2u, 1u,
		[] (uint32 X, uint32, uint32 C) -> uint8 { return static_cast<uint8>(C == 3u || X != 0u ? 255u : 0u); });
	STextureMips mips;
	ASSERT_TRUE(BuildTextureMips(image, ETextureColorSpace::Normal, STextureMipOptions {}, mips));
	ASSERT_EQ(mips.Mips.size(), 2u);
	const std::vector<uint8> up = { 128u, 128u, 255u, 255u };
	EXPECT_EQ(mips.Mips[1], up) << "(0, 0, 1), encoded";

	// A normal that does not average to zero is renormalised: (255, 128, 128) twice stays +X, length 1.
	const STextureImage plusX = MakeImage(
		2u, 2u,
		[] (uint32, uint32, uint32 C) -> uint8 { return static_cast<uint8>(C == 0u || C == 3u ? 255u : 128u); });
	ASSERT_TRUE(BuildTextureMips(plusX, ETextureColorSpace::Normal, STextureMipOptions {}, mips));
	EXPECT_EQ(mips.Mips[1][0], 255u);
	EXPECT_NEAR(mips.Mips[1][1], 128.0, 1.0);
	EXPECT_NEAR(mips.Mips[1][2], 128.0, 1.0);
}

TEST(TextureKernelTest, AlphaIsFilteredLinearlyInEveryColourSpace)
{
	// Black transparent beside white opaque: alpha averages to 128 in every space, while Srgb's colour averages in linear
	// light (0.5 linear is sRGB byte 188) and Linear's in its bytes (128).
	const STextureImage image =
		MakeImage(2u, 1u, [] (uint32 X, uint32, uint32) -> uint8 { return static_cast<uint8>(X == 0u ? 0u : 255u); });
	for (const ETextureColorSpace space : Spaces)
	{
		STextureMips mips;
		ASSERT_TRUE(BuildTextureMips(image, space, STextureMipOptions {}, mips));
		ASSERT_EQ(mips.Mips.size(), 2u);
		EXPECT_EQ(mips.Mips[1][3], 128u) << GetTextureColorSpaceName(space);
		EXPECT_EQ(Bits(mips.MeanColor[3]), Bits(128u / 255.0f))
			<< GetTextureColorSpaceName(space) << ": the mean's alpha is the 1x1 mip's";
	}
	STextureMips srgb;
	ASSERT_TRUE(BuildTextureMips(image, ETextureColorSpace::Srgb, STextureMipOptions {}, srgb));
	EXPECT_EQ(srgb.Mips[1][0], PowLinearToSrgb8(0.5f));
	EXPECT_EQ(srgb.Mips[1][0], 188u);
	STextureMips linear;
	ASSERT_TRUE(BuildTextureMips(image, ETextureColorSpace::Linear, STextureMipOptions {}, linear));
	EXPECT_EQ(linear.Mips[1][0], 128u);
}

TEST(TextureKernelTest, MaxTextureMipsCapsALongerChainAndTheMeanIsItsLastMipsFirstTexel)
{
	// 65536x1 has a chain of 17 mips; the kernel keeps 16, the last one 2x1.
	const STextureImage wide = MakeImage(65536u, 1u, [] (uint32 X, uint32, uint32 C) -> uint8
	{
		return static_cast<uint8>(C == 3u ? 255u : (X < 32768u ? 40u : 200u));
	});
	ASSERT_EQ(ComputeTextureMipCount(wide.Width, wide.Height), 17u);
	STextureMips mips;
	ASSERT_TRUE(BuildTextureMips(wide, ETextureColorSpace::Linear, STextureMipOptions {}, mips));
	ASSERT_EQ(mips.Mips.size(), MaxTextureMips);
	for (uint32 mip = 0u; mip < MaxTextureMips; ++mip)
	{
		EXPECT_EQ(mips.Mips[mip].size(), static_cast<size_t>(65536u >> mip) * 4u) << "mip " << mip;
	}
	const std::vector<uint8>& last = mips.Mips.back();
	ASSERT_EQ(last.size(), 8u) << "2x1";
	EXPECT_EQ(last[0], 40u);
	EXPECT_EQ(last[4], 200u);
	EXPECT_EQ(Bits(mips.MeanColor[0]), Bits(40u / 255.0f)) << "the last mip's first texel, as the runtime read it";

	// 32768x1 has exactly 16: uncut, down to 1x1, whose texel is the mean.
	const STextureImage half = MakeImage(
		32768u, 1u, [] (uint32, uint32, uint32 C) -> uint8 { return static_cast<uint8>(C == 3u ? 255u : 100u); });
	ASSERT_TRUE(BuildTextureMips(half, ETextureColorSpace::Linear, STextureMipOptions {}, mips));
	ASSERT_EQ(mips.Mips.size(), 16u);
	EXPECT_EQ(mips.Mips.back().size(), 4u);
	EXPECT_EQ(Bits(mips.MeanColor[0]), Bits(100u / 255.0f));
}

TEST(TextureKernelTest, MaxSizeAndMipsNoneCutTheChainAfterTheFullChainsMean)
{
	const STextureImage image = MakeImage(16u, 8u, [] (uint32 X, uint32 Y, uint32 C) -> uint8
	{
		return static_cast<uint8>((X * 13u + Y * 29u + C * 71u) & 0xFFu);
	});
	for (const ETextureColorSpace space : Spaces)
	{
		const FStringView name = GetTextureColorSpaceName(space);
		STextureMips full;
		ASSERT_TRUE(BuildTextureMips(image, space, STextureMipOptions {}, full));
		ASSERT_EQ(full.Mips.size(), 5u) << "16x8, 8x4, 4x2, 2x1, 1x1";

		// MaxSize 4: the chain from its 4x2 mip, the full chain's mean.
		STextureMips cut;
		ASSERT_TRUE(BuildTextureMips(image, space, STextureMipOptions { 4u, true }, cut));
		EXPECT_EQ(cut.Width, 4u) << name;
		EXPECT_EQ(cut.Height, 2u) << name;
		ASSERT_EQ(cut.Mips.size(), 3u) << name;
		for (uint32 mip = 0u; mip < 3u; ++mip)
		{
			EXPECT_EQ(cut.Mips[mip], full.Mips[mip + 2u])
				<< name << " mip " << mip << " is the full chain's mip " << mip + 2u;
		}
		// MaxSize 8: the 16x8 mip goes, 8x4 fits on both axes.
		STextureMips eight;
		ASSERT_TRUE(BuildTextureMips(image, space, STextureMipOptions { 8u, true }, eight));
		EXPECT_EQ(eight.Width, 8u) << name;
		EXPECT_EQ(eight.Mips.size(), 4u) << name;
		// Mips: None keeps mip 0 alone; with MaxSize, the first kept mip alone.
		STextureMips none;
		ASSERT_TRUE(BuildTextureMips(image, space, STextureMipOptions { 0u, false }, none));
		ASSERT_EQ(none.Mips.size(), 1u) << name;
		EXPECT_EQ(none.Mips[0], full.Mips[0]) << name;
		EXPECT_EQ(none.Width, 16u) << name;
		STextureMips both;
		ASSERT_TRUE(BuildTextureMips(image, space, STextureMipOptions { 4u, false }, both));
		ASSERT_EQ(both.Mips.size(), 1u) << name;
		EXPECT_EQ(both.Mips[0], full.Mips[2]) << name;
		// MaxSize 1 keeps the 1x1 mip; a MaxSize past the image cuts nothing.
		STextureMips one;
		ASSERT_TRUE(BuildTextureMips(image, space, STextureMipOptions { 1u, true }, one));
		ASSERT_EQ(one.Mips.size(), 1u) << name;
		EXPECT_EQ(one.Mips[0], full.Mips[4]) << name;
		STextureMips large;
		ASSERT_TRUE(BuildTextureMips(image, space, STextureMipOptions { 4096u, true }, large));
		EXPECT_EQ(large.Mips, full.Mips) << name;
		for (const STextureMips* other : { &cut, &eight, &none, &both, &one, &large })
		{
			for (uint32 c = 0u; c < 4u; ++c)
			{
				EXPECT_EQ(Bits(other->MeanColor[c]), Bits(full.MeanColor[c]))
					<< name << ": the mean is always the full chain's";
			}
		}
	}

	// No image, no mips: an empty one, and texels that do not match the size.
	STextureMips mips;
	EXPECT_FALSE(BuildTextureMips(STextureImage {}, ETextureColorSpace::Srgb, STextureMipOptions {}, mips));
	STextureImage truncated = MakeImage(2u, 2u, [] (uint32, uint32, uint32) -> uint8 { return 0; });
	truncated.Texels.pop_back();
	EXPECT_FALSE(BuildTextureMips(truncated, ETextureColorSpace::Srgb, STextureMipOptions {}, mips));
	EXPECT_TRUE(mips.Mips.empty());
}

TEST(TextureKernelTest, TheDecodeCounterCountsEveryCall)
{
	const std::vector<uint8> bytes = ReadBytes(DemoImage("Models/Sponza/white.png"));
	ASSERT_FALSE(bytes.empty());
	const uint64 before = GetImagesDecodedCount();
	STextureImage image;
	FString error;
	ASSERT_TRUE(DecodeTextureImage(bytes, image, error)) << error.CStr();
	EXPECT_EQ(image.Width, 4u);
	EXPECT_EQ(image.Height, 4u);
	EXPECT_EQ(image.Texels.size(), 4u * 4u * 4u);
	EXPECT_EQ(GetImagesDecodedCount(), before + 1u);

	// A failed decode counts too, and says why.
	const std::vector<uint8> notAnImage = { 'n', 'o', 't', ' ', 'a', 'n', ' ', 'i', 'm', 'a', 'g', 'e' };
	EXPECT_FALSE(DecodeTextureImage(notAnImage, image, error));
	EXPECT_TRUE(error.StartsWith("stb_image cannot decode the image: ")) << error.CStr();
	EXPECT_TRUE(image.Texels.empty());
	EXPECT_FALSE(DecodeTextureImage(std::span<const uint8>(), image, error));
	EXPECT_EQ(GetImagesDecodedCount(), before + 3u);
}

TEST(TextureKernelTest, DecodingFromMemoryEqualsStbsFileApiOnFourCommittedImages)
{
	// Two PNGs (RGBA; a 1-bit palette) and two JPEGs, as the runtime decoded them before M8.
	static constexpr FStringLiteral Images[] = {
		"Models/Cube/Cube_BaseColor.png", "Models/Cube/Cube_MetallicRoughness.png",
		"Models/Sponza/16885566240357350108.jpg", "Models/Sponza/10381718147657362067.jpg"
	};
	for (const FStringLiteral relative : Images)
	{
		const std::filesystem::path file = DemoImage(relative);
		const std::optional<STextureImage> fromFile = DecodeThroughStbsFileApi(file);
		ASSERT_TRUE(fromFile.has_value()) << relative.CStr();
		STextureImage fromMemory;
		FString error;
		ASSERT_TRUE(DecodeTextureImage(ReadBytes(file), fromMemory, error)) << relative.CStr() << ": " << error.CStr();
		EXPECT_EQ(fromMemory.Width, fromFile->Width) << relative.CStr();
		EXPECT_EQ(fromMemory.Height, fromFile->Height) << relative.CStr();
		EXPECT_TRUE(fromMemory.Texels == fromFile->Texels) << relative.CStr() << ": the decoded texels differ";
		EXPECT_FALSE(fromMemory.Texels.empty()) << relative.CStr();
	}
}


namespace
{
// A PNG chunk's header alone: a length and a name of the test's choosing, whatever follows.
void AppendPngChunkHeader (std::vector<uint8>& Out, uint32 Length, FStringView Name)
{
	for (int shift = 24; shift >= 0; shift -= 8)
	{
		Out.push_back(static_cast<uint8>(Length >> shift));
	}
	for (uint32 i = 0u; i < Name.Len(); ++i)
	{
		Out.push_back(static_cast<uint8>(Name[i]));
	}
}

// Png with a whole chunk (its CRC zero, which is wrong) put in at At.
std::vector<uint8> WithPngChunk (std::vector<uint8> Png, size_t At, FStringView Name, uint32 DataBytes)
{
	std::vector<uint8> chunk;
	AppendPngChunkHeader(chunk, DataBytes, Name);
	chunk.insert(chunk.end(), DataBytes + 4u, uint8 { 0u });
	Png.insert(Png.begin() + static_cast<ptrdiff_t>(At), chunk.begin(), chunk.end());
	return Png;
}

constexpr size_t AfterIhdr = 8u + 8u + 13u + 4u;   // the signature and the IHDR chunk

std::vector<uint8> MakeSmallPng ()
{
	return test::MakePng(5u, 3u, test::MakeNoiseRgba(5u, 3u, 7u));
}

#if FRT_BUILD_DEBUG
// The bytes this thread asks the debug CRT for while armed: what stb's malloc would show up in.
struct SAllocationCount
{
	std::atomic<bool> bArmed { false };
	std::thread::id Thread;
	uint64 Bytes = 0u;
	_CRT_ALLOC_HOOK Previous = nullptr;
};


SAllocationCount GAllocationCount;

int __cdecl CountAllocationsHook (
	int AllocType,
	void* UserData,
	size_t Size,
	int BlockType,
	long Request,
	const unsigned char* File,
	int Line)
{
	SAllocationCount& count = GAllocationCount;
	if (AllocType != _HOOK_FREE && count.bArmed.load() && std::this_thread::get_id() == count.Thread)
	{
		count.Bytes += Size;
	}
	return count.Previous != nullptr ? count.Previous(AllocType, UserData, Size, BlockType, Request, File, Line) : TRUE;
}
#endif
}


TEST(TextureKernelTest, APngChunkThatClaimsMoreThanTheFileHoldsIsRefusedBeforeAnythingIsAllocatedForIt)
{
	// 100 bytes: the signature, an IHDR, and an IDAT that claims 1 GiB, the most stb takes for one.
	std::vector<uint8> png = MakeSmallPng();
	png.resize(AfterIhdr);
	AppendPngChunkHeader(png, 1u << 30u, "IDAT");
	png.resize(100u, 0x5Au);
	STextureImage image;
	FString error;
#if FRT_BUILD_DEBUG
	SAllocationCount& count = GAllocationCount;
	count.Thread = std::this_thread::get_id();
	count.Bytes = 0u;
	count.Previous = _CrtSetAllocHook(&CountAllocationsHook);
	count.bArmed.store(true);
#endif
	const bool bDecoded = DecodeTextureImage(png, image, error);
#if FRT_BUILD_DEBUG
	count.bArmed.store(false);
	_CrtSetAllocHook(count.Previous);
	EXPECT_LT(count.Bytes, uint64 { 1u << 20u }) << "what the chunk claims is never allocated";
#endif
	EXPECT_FALSE(bDecoded);
	EXPECT_EQ(error, FString("PNG chunk `IDAT` at byte 33 says 1073741824 bytes, 59 are left"));
	EXPECT_TRUE(image.Texels.empty());

	// Any chunk before IEND: an ancillary one, which stb would step past the end for, and the IHDR itself. One byte more than
	// is left is too many.
	png = MakeSmallPng();
	png.resize(AfterIhdr);
	AppendPngChunkHeader(png, 0xFFFFFFFFu, "tEXt");
	EXPECT_FALSE(DecodeTextureImage(png, image, error));
	EXPECT_EQ(error, FString("PNG chunk `tEXt` at byte 33 says 4294967295 bytes, 0 are left"));
	png = MakeSmallPng();
	png.resize(AfterIhdr - 5u);
	EXPECT_FALSE(DecodeTextureImage(png, image, error));
	EXPECT_EQ(error, FString("PNG chunk `IHDR` at byte 8 says 13 bytes, 12 are left"));

	// Cut between two chunks, and inside a chunk's header: there is no IEND to come.
	png = MakeSmallPng();
	png.resize(AfterIhdr);
	EXPECT_FALSE(DecodeTextureImage(png, image, error));
	EXPECT_EQ(error, FString("the PNG ends after 33 bytes, before its IEND chunk"));
	png.resize(AfterIhdr + 7u, 0u);
	EXPECT_FALSE(DecodeTextureImage(png, image, error));
	EXPECT_EQ(error, FString("the PNG ends after 40 bytes, before its IEND chunk"));
}

TEST(TextureKernelTest, AnUnknownCriticalPngChunkIsRefusedByItsName)
{
	STextureImage image;
	FString error;
	EXPECT_FALSE(DecodeTextureImage(WithPngChunk(MakeSmallPng(), AfterIhdr, "QuIZ", 6u), image, error));
	EXPECT_EQ(error, FString("PNG chunk `QuIZ` at byte 33 is critical and unknown, so the image cannot be decoded"));
	// A name of no letters: a damaged file, whose message shows the bytes.
	EXPECT_FALSE(
		DecodeTextureImage(WithPngChunk(MakeSmallPng(), AfterIhdr, FStringView("\x01Q\0\xFF", 4u), 0u), image, error));
	EXPECT_EQ(
		error,
		FString("PNG chunk `\\x01Q\\x00\\xff` at byte 33 is critical and unknown, so the image cannot be decoded"));
	EXPECT_TRUE(image.Texels.empty());
}

TEST(TextureKernelTest, EveryPngThatStbDecodesStillDecodes)
{
	const std::vector<uint8> png = MakeSmallPng();
	STextureImage plain;
	FString error;
	ASSERT_TRUE(DecodeTextureImage(png, plain, error)) << error.CStr();
	ASSERT_EQ(plain.Texels, test::MakeNoiseRgba(5u, 3u, 7u));

	struct SCase
	{
		const char* Name;
		std::vector<uint8> Bytes;
	};
	std::vector<SCase> cases;
	cases.push_back({ "garbage after IEND", png });
	cases.back().Bytes.insert(cases.back().Bytes.end(), { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 'Q', 'u', 'I', 'Z', 1u, 2u, 3u });
	cases.push_back({ "an ancillary chunk with a bad CRC", WithPngChunk(png, AfterIhdr, "tEXt", 9u) });
	cases.push_back({ "an unknown ancillary chunk", WithPngChunk(png, AfterIhdr, "quIZ", 1u) });
	cases.push_back({ "a bad CRC of the image data", png });
	cases.back().Bytes[png.size() - 12u - 1u] ^= 0xFFu;   // IDAT's CRC ends where the 12-byte IEND chunk starts
	cases.push_back({ "no CRC after IEND", png });
	cases.back().Bytes.resize(png.size() - 4u);
	cases.push_back({ "an IEND that claims data", png });
	cases.back().Bytes[png.size() - 12u] = 0x7Fu;
	for (const SCase& decodes : cases)
	{
		STextureImage image;
		ASSERT_TRUE(DecodeTextureImage(decodes.Bytes, image, error)) << decodes.Name << ": " << error.CStr();
		EXPECT_EQ(image.Width, plain.Width) << decodes.Name;
		EXPECT_EQ(image.Height, plain.Height) << decodes.Name;
		EXPECT_TRUE(image.Texels == plain.Texels) << decodes.Name << ": the decoded texels differ";
	}
}

TEST(TextureKernelTest, EightWorkersAtOnceMakeTheBytesOneMakes)
{
	const std::vector<uint8> bytes = ReadBytes(DemoImage("Models/Cube/Cube_BaseColor.png"));
	ASSERT_FALSE(bytes.empty());
	STextureImage image;
	FString error;
	ASSERT_TRUE(DecodeTextureImage(bytes, image, error)) << error.CStr();
	std::vector<STextureMips> expected(std::size(Spaces));
	for (const ETextureColorSpace space : Spaces)
	{
		ASSERT_TRUE(BuildTextureMips(image, space, STextureMipOptions {}, expected[static_cast<uint8>(space)]));
	}

	constexpr uint32 Workers = 8u;
	struct SResult
	{
		STextureImage Image;
		std::vector<STextureMips> Mips;
		bool bDecoded = false;
	};
	std::vector<SResult> results(Workers);
	std::atomic<uint32> ready = 0u;
	std::vector<std::thread> threads;
	for (uint32 w = 0u; w < Workers; ++w)
	{
		threads.emplace_back([&, w]
		{
			// Start together, so the decodes and the filters overlap.
			ready.fetch_add(1u);
			while (ready.load() < Workers)
			{
				std::this_thread::yield();
			}
			SResult& result = results[w];
			FString workerError;
			result.bDecoded = DecodeTextureImage(bytes, result.Image, workerError);
			result.Mips.resize(std::size(Spaces));
			for (const ETextureColorSpace space : Spaces)
			{
				(void)BuildTextureMips(
					result.Image, space, STextureMipOptions {}, result.Mips[static_cast<uint8>(space)]);
			}
		});
	}
	for (std::thread& thread : threads)
	{
		thread.join();
	}
	for (uint32 w = 0u; w < Workers; ++w)
	{
		ASSERT_TRUE(results[w].bDecoded) << "worker " << w;
		EXPECT_TRUE(results[w].Image.Texels == image.Texels) << "worker " << w;
		for (const ETextureColorSpace space : Spaces)
		{
			ExpectSameMips(
				results[w].Mips[static_cast<uint8>(space)], expected[static_cast<uint8>(space)],
				FString::Format("worker {} {}", w, GetTextureColorSpaceName(space)).View());
		}
	}
}

TEST(TextureKernelTest, DISABLED_LinearToSrgbTableEqualsPowForEveryFloat)
{
	// Every float of [0, 1] (0x00000000 .. 0x3f800000), split over the hardware threads: the table's byte equals std::pow's.
	const auto start = std::chrono::steady_clock::now();
	constexpr uint64 Count = uint64(0x3f800000u) + 1u;
	const uint32 threadCount = (std::max)(1u, std::thread::hardware_concurrency());
	std::atomic<uint64> mismatches = 0u;
	std::atomic<uint32> firstMismatch = 0xFFFFFFFFu;
	std::vector<std::thread> threads;
	for (uint32 t = 0u; t < threadCount; ++t)
	{
		threads.emplace_back([&, t]
		{
			const uint64 begin = Count * t / threadCount;
			const uint64 end = Count * (t + 1u) / threadCount;
			uint64 local = 0u;
			uint32 first = 0xFFFFFFFFu;
			for (uint64 bits = begin; bits < end; ++bits)
			{
				const float value = std::bit_cast<float>(static_cast<uint32>(bits));
				if (LinearToSrgb8ForTest(value) != PowLinearToSrgb8(value))
				{
					first = (std::min)(first, static_cast<uint32>(bits));
					++local;
				}
			}
			mismatches.fetch_add(local);
			uint32 seen = firstMismatch.load();
			while (first < seen && !firstMismatch.compare_exchange_weak(seen, first))
			{}
		});
	}
	for (std::thread& thread : threads)
	{
		thread.join();
	}
	const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	std::printf(
		"[ sweep    ] %llu floats of [0, 1] on %u threads: %llu mismatches; %.1f s\n",
		static_cast<unsigned long long>(Count), threadCount, static_cast<unsigned long long>(mismatches.load()),
		seconds);
	EXPECT_EQ(mismatches.load(), 0u)
		<< "the first at " << FString::Format("{:08x}", firstMismatch.load()).CStr() << ": table "
		<< static_cast<uint32>(LinearToSrgb8ForTest(std::bit_cast<float>(firstMismatch.load()))) << ", std::pow "
		<< static_cast<uint32>(PowLinearToSrgb8(std::bit_cast<float>(firstMismatch.load())));
}
