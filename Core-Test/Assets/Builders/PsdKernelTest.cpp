// The PSD composite reader (Assets/Pipeline/Builders/PsdKernel.h; M9c decisions 9 and 10), over files the test writes
// (DccFixtures.h's MakePsd). Invariants:
// - every composite the reader takes decodes to the RGBA8 the test computes from the samples it wrote: RGB 8 raw and RLE;
//   RGBA 8 RLE with merged transparency (a negative layer count), un-matted as stb does; RGB 8 plus a saved alpha channel with a
//   layer count of 0 or 1 (alpha 255, the channel ignored); RGB 16 raw and RLE (the high byte); Grayscale 8 and 16 (expanded to
//   RGB) and Grayscale with merged transparency; five channels (the spot channel ignored); a 16-bit file whose layer count is in
//   an Lr16 block after another tagged block; a file without the version info resource (a real composite);
// - IMP011 (CheckPsdSupported, through ReadPsdInfo, DecodePsdComposite and DecodeTextureImage alike, with the unsupported flag
//   set): CMYK, Lab, Indexed and Bitmap ("convert to RGB"), 32 bits ("convert to 8 or 16 bits per channel"), hasRealMergedData
//   0 and a ZIP composite ("re-save with Maximize Compatibility"), version 2 ("save as PSD");
// - an RGB header with fewer channels than its colour ones is damaged: ReadPsdInfo refuses it, so Analyze and the build say
//   the same, not IMP011 (a CMYK one with too few stays IMP011);
// - image resources past 64 KiB (an ICC profile) make ReadPsdInfo ask for the prefix it needs, which then reads; its ranged
//   overload walks them block header by block header, so a 20 MiB block's data is never asked for (a few hundred bytes in all,
//   none past a header), a named block's size is read after its name, and a source's failure fails the call;
// - a file cut short in every section fails with the offset where it ends, also in a channel the reader does not use (a
//   saved alpha channel, a spot channel);
// - a length in the layer section passing its end (the Lr16 block's, a tagged block's before it, the global layer mask
//   info's) is damage, never a count read from it or a count silently missed;
// - stb_image's PSD path, compiled into this file alone (STB_IMAGE_STATIC; the engine's copy has STBI_NO_PSD): the 8-bit RGB
//   composites (raw, RLE) and the 8-bit RGBA ones with merged transparency (raw, RLE) decode byte-equal to stb's - texels of
//   low colour and middling alpha included, where the un-matting formula goes below zero - while stb decodes 16-bit RLE wrongly,
//   un-mattes a saved alpha channel and refuses Grayscale (the reasons for decision 9);
// - DecodeTextureImage sends `8BPS` to the reader (the same bytes, counted);
// - the sweep: every prefix length and every single-byte flip of one small PSD gives success with a whole image or a failure,
//   never a crash or a read past the file (Debug's checked spans).
#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <span>
#include <vector>

#include "../DccFixtures.h"

#include "Assets/Pipeline/Builders/PsdKernel.h"
#include "Assets/Pipeline/Builders/TextureKernel.h"

// stb_image compiled into this file alone, with its PSD path, as the reference decoder (TextureKernelTest.cpp does the same
// for its file API). STB_IMAGE_STATIC keeps every function internal to this file, so it never meets the engine's copy
// (Release links both into one executable). Third-party code, so no warnings.
#pragma warning(push, 0)
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#include "../../../ThirdParty/Stb/stb_image.h"
#pragma warning(pop)

using namespace frt;
using namespace frt::assets;


namespace
{
test::SPsdSpec Spec (uint16 Mode, uint16 Depth, uint16 Channels, int32 LayerCount, uint16 Compression)
{
	test::SPsdSpec spec;
	spec.ColorMode = Mode;
	spec.Depth = Depth;
	spec.Channels = Channels;
	spec.LayerCount = LayerCount;
	spec.Compression = Compression;
	return spec;
}

// The RGBA8 the reader must give for Spec's samples: the colour channels' high bytes (Grayscale expanded), alpha from the
// first channel past them when bMergedAlpha (then un-matted against white as stb does), else 255.
std::vector<uint8> Expected (const test::SPsdSpec& Spec, bool bMergedAlpha)
{
	const uint32 colors = Spec.ColorMode == 1u ? 1u : 3u;
	const auto byteOf = [&] (uint32 Channel, uint32 X, uint32 Y)
	{
		const uint32 sample = test::PsdSample(Spec, Channel, X, Y);
		return static_cast<uint8>(Spec.Depth == 16u ? sample >> 8u : sample);
	};
	std::vector<uint8> texels(static_cast<size_t>(Spec.Width) * Spec.Height * 4u);
	for (uint32 y = 0u; y < Spec.Height; ++y)
	{
		for (uint32 x = 0u; x < Spec.Width; ++x)
		{
			uint8* texel = texels.data() + (static_cast<size_t>(y) * Spec.Width + x) * 4u;
			for (uint32 c = 0u; c < 3u; ++c)
			{
				texel[c] = byteOf(colors == 1u ? 0u : c, x, y);
			}
			texel[3] = bMergedAlpha ? byteOf(colors, x, y) : uint8 { 255u };
			if (texel[3] != 0u && texel[3] != 255u)
			{
				const float a = texel[3] / 255.0f;
				const float ra = 1.0f / a;
				const float invA = 255.0f * (1 - ra);
				for (uint32 c = 0u; c < 3u; ++c)
				{
					texel[c] = static_cast<uint8>(static_cast<int32>(texel[c] * ra + invA));
				}
			}
		}
	}
	return texels;
}

STextureImage Decode (std::span<const uint8> File)
{
	STextureImage image;
	FString error;
	bool bUnsupported = true;
	EXPECT_TRUE(DecodePsdComposite(File, image, error, &bUnsupported)) << error.CStr();
	EXPECT_FALSE(bUnsupported);
	return image;
}

// stb's decode of File (its PSD path), 4 channels; empty when it refuses.
std::vector<uint8> StbDecode (std::span<const uint8> File, int& OutWidth, int& OutHeight)
{
	int channels = 0;
	stbi_uc* pixels =
		stbi_load_from_memory(File.data(), static_cast<int>(File.size()), &OutWidth, &OutHeight, &channels, 4);
	if (pixels == nullptr)
	{
		return {};
	}
	std::vector<uint8> out(pixels, pixels + static_cast<size_t>(OutWidth) * OutHeight * 4u);
	stbi_image_free(pixels);
	return out;
}
}


TEST(PsdKernelTest, EveryCompositeTheReaderTakesDecodesToTheSamplesWritten)
{
	struct SCase
	{
		const char* Name;
		test::SPsdSpec Spec;
		bool bMergedAlpha;
	};
	test::SPsdSpec lr16 = Spec(3u, 16u, 4u, -2, 1u);
	lr16.bCountInLr16 = true;
	test::SPsdSpec noVersionInfo = Spec(3u, 8u, 3u, 0, 1u);
	noVersionInfo.RealMergedData.reset();
	test::SPsdSpec odd = Spec(3u, 8u, 4u, -1, 1u);
	odd.Width = 33u;
	odd.Height = 7u;
	const SCase cases[] = {
		{ "RGB 8 raw", Spec(3u, 8u, 3u, 0, 0u), false },
		{ "RGB 8 RLE", Spec(3u, 8u, 3u, 0, 1u), false },
		{ "RGBA 8 RLE, merged transparency", Spec(3u, 8u, 4u, -1, 1u), true },
		{ "RGBA 8 raw, merged transparency", Spec(3u, 8u, 4u, -3, 0u), true },
		{ "RGB 8 and a saved alpha channel, no layers", Spec(3u, 8u, 4u, 0, 1u), false },
		{ "RGB 8 and a saved alpha channel, one layer", Spec(3u, 8u, 4u, 1, 1u), false },
		{ "RGB 16 raw", Spec(3u, 16u, 3u, 0, 0u), false },
		{ "RGB 16 RLE", Spec(3u, 16u, 3u, 0, 1u), false },
		{ "Grayscale 8", Spec(1u, 8u, 1u, 0, 1u), false },
		{ "Grayscale 16 raw", Spec(1u, 16u, 1u, 0, 0u), false },
		{ "Grayscale 8, merged transparency", Spec(1u, 8u, 2u, -1, 1u), true },
		{ "five channels, merged transparency and a spot channel", Spec(3u, 8u, 5u, -2, 1u), true },
		{ "RGBA 16 RLE, the count in an Lr16 block", lr16, true },
		{ "no version info resource", noVersionInfo, false },
		{ "33x7 RGBA", odd, true },
	};
	for (const SCase& c : cases)
	{
		SCOPED_TRACE(c.Name);
		const std::vector<uint8> psd = test::MakePsd(c.Spec);
		SPsdInfo info;
		FString error;
		ASSERT_TRUE(ReadPsdInfo(psd, psd.size(), info, error)) << error.CStr();
		EXPECT_EQ(info.HasMergedAlpha(), c.bMergedAlpha);
		EXPECT_EQ(info.Width, c.Spec.Width);
		EXPECT_EQ(info.Height, c.Spec.Height);
		ASSERT_TRUE(info.Compression.has_value());
		EXPECT_EQ(*info.Compression, c.Spec.Compression);
		EXPECT_TRUE(CheckPsdSupported(info, error)) << error.CStr();
		const STextureImage image = Decode(psd);
		EXPECT_EQ(image.Width, c.Spec.Width);
		EXPECT_EQ(image.Height, c.Spec.Height);
		EXPECT_TRUE(image.Texels == Expected(c.Spec, c.bMergedAlpha)) << "not the samples written";
	}
}

TEST(PsdKernelTest, ACompositeTheReaderRefusesIsImp011WithItsFix)
{
	struct SCase
	{
		const char* Name;
		test::SPsdSpec Spec;
		const char* Fix;
	};
	test::SPsdSpec indexed = Spec(2u, 8u, 1u, 0, 1u);
	indexed.ColorModeDataBytes = 768u;
	test::SPsdSpec blank = Spec(3u, 8u, 3u, 0, 1u);
	blank.RealMergedData = uint8 { 0u };
	test::SPsdSpec large = Spec(3u, 8u, 3u, 0, 1u);
	large.Version = 2u;
	const SCase cases[] = {
		{ "CMYK", Spec(4u, 8u, 4u, 0, 1u), "convert to RGB" },
		{ "Lab", Spec(9u, 8u, 3u, 0, 1u), "convert to RGB" },
		{ "Indexed", indexed, "convert to RGB" },
		{ "Bitmap", Spec(0u, 1u, 1u, 0, 1u), "convert to RGB" },
		{ "32-bit", Spec(3u, 32u, 3u, 0, 0u), "convert to 8 or 16 bits per channel" },
		{ "saved without Maximize Compatibility", blank, "re-save with Maximize Compatibility" },
		{ "a ZIP composite", Spec(3u, 8u, 3u, 0, 2u), "re-save with Maximize Compatibility" },
		{ "a ZIP composite with prediction", Spec(3u, 8u, 3u, 0, 3u), "re-save with Maximize Compatibility" },
		{ "version 2", large, "save as PSD" },
	};
	for (const SCase& c : cases)
	{
		SCOPED_TRACE(c.Name);
		const std::vector<uint8> psd = test::MakePsd(c.Spec);
		SPsdInfo info;
		FString message;
		ASSERT_TRUE(ReadPsdInfo(psd, psd.size(), info, message)) << message.CStr();
		EXPECT_FALSE(CheckPsdSupported(info, message));
		EXPECT_TRUE(message.Contains(c.Fix)) << message.CStr();

		STextureImage image;
		FString error;
		bool bUnsupported = false;
		EXPECT_FALSE(DecodePsdComposite(psd, image, error, &bUnsupported));
		EXPECT_TRUE(bUnsupported);
		EXPECT_EQ(error, message) << "the build says what Analyze says";
		EXPECT_TRUE(image.Texels.empty());
		bUnsupported = false;
		EXPECT_FALSE(DecodeTextureImage(psd, image, error, &bUnsupported));
		EXPECT_TRUE(bUnsupported);
		EXPECT_TRUE(error.Contains(c.Fix)) << error.CStr();
	}
}

// An RGB or Grayscale header with fewer channels than its colour ones is damaged - refused by ReadPsdInfo, so Analyze fails
// it as the build does, with the same text - while another mode with too few stays IMP011.
TEST(PsdKernelTest, AHeaderWithFewerChannelsThanItsColoursIsDamagedAtAnalyzeAsAtTheBuild)
{
	for (const uint16 channels : { uint16 { 1u }, uint16 { 2u } })
	{
		SCOPED_TRACE(channels);
		const std::vector<uint8> psd = test::MakePsd(Spec(3u, 8u, channels, 0, 1u));
		SPsdInfo info;
		FString error;
		EXPECT_FALSE(ReadPsdInfo(psd, psd.size(), info, error));
		EXPECT_EQ(info.PrefixBytesNeeded, 0u);
		EXPECT_TRUE(error.Contains(FString::Format("its header says {} channels, and a RGB composite has 3", channels)))
			<< error.CStr();
		STextureImage image;
		FString buildError;
		bool bUnsupported = true;
		EXPECT_FALSE(DecodePsdComposite(psd, image, buildError, &bUnsupported));
		EXPECT_FALSE(bUnsupported) << "damaged, not IMP011";
		EXPECT_EQ(buildError, error) << "the build says what Analyze says";
	}
	const std::vector<uint8> cmyk = test::MakePsd(Spec(4u, 8u, 3u, 0, 1u));
	SPsdInfo info;
	FString message;
	ASSERT_TRUE(ReadPsdInfo(cmyk, cmyk.size(), info, message)) << message.CStr();
	EXPECT_FALSE(CheckPsdSupported(info, message));
	EXPECT_TRUE(message.Contains("convert to RGB")) << message.CStr();
}

TEST(PsdKernelTest, ResourcesPast64KiBAskForThePrefixTheyNeed)
{
	test::SPsdSpec spec = Spec(3u, 8u, 4u, -1, 1u);
	spec.IccBytes = 100u * 1024u;
	const std::vector<uint8> psd = test::MakePsd(spec);
	const std::span<const uint8> file(psd);
	SPsdInfo info;
	FString error;
	EXPECT_FALSE(ReadPsdInfo(file.first(64u * 1024u), psd.size(), info, error));
	ASSERT_GT(info.PrefixBytesNeeded, 100u * 1024u) << error.CStr();
	// Each call asks for the next field past its prefix (the next resource block's header, the version info's flag, the layer
	// section's length and count), never past the composite.
	uint32 calls = 1u;
	while (!ReadPsdInfo(file.first(static_cast<size_t>(info.PrefixBytesNeeded)), psd.size(), info, error))
	{
		ASSERT_GT(info.PrefixBytesNeeded, 0u) << error.CStr();
		ASSERT_LT(info.PrefixBytesNeeded, psd.size());
		ASSERT_LT(++calls, 10u);
	}
	EXPECT_TRUE(info.bVersionInfo) << "0x0421 after the profile";
	EXPECT_TRUE(info.HasMergedAlpha());
	EXPECT_FALSE(info.Compression.has_value()) << "past the prefix: the caller reads it";
	EXPECT_TRUE(Decode(psd).Texels == Expected(spec, true));
}

// The ranged overload, Texture.Psd's Analyze's: the image resources are walked block header by block header, so a block of
// any size - Photoshop's XMP with its document ancestors reaches tens of MB - is passed over, never asked for; a named block's
// size is read after its name; a source that fails fails the call, naming the field.
TEST(PsdKernelTest, TheResourcesAreWalkedBlockHeaderByBlockHeaderWhateverTheirSize)
{
	test::SPsdSpec spec = Spec(3u, 8u, 4u, -1, 1u);
	spec.Width = 8u;
	spec.Height = 8u;
	spec.IccBytes = 20u * 1024u * 1024u;
	spec.ResolutionName = "Resolution";
	const std::vector<uint8> psd = test::MakePsd(spec);
	const std::span<const uint8> file(psd);
	uint64 asked = 0u;
	uint64 largest = 0u;
	const auto bytes = [&] (uint64 Offset, uint64 Length, FString& /*Error*/) -> std::optional<std::span<const uint8>>
	{
		asked += Length;
		largest = (std::max)(largest, Length);
		return file.subspan(static_cast<size_t>(Offset), static_cast<size_t>(Length));
	};
	SPsdInfo info;
	FString error;
	ASSERT_TRUE(ReadPsdInfo(bytes, psd.size(), info, error)) << error.CStr();
	EXPECT_TRUE(info.bVersionInfo) << "0x0421 after the 20 MiB block";
	EXPECT_TRUE(info.HasMergedAlpha());
	ASSERT_TRUE(info.Compression.has_value()) << "the ranged overload reads the compression field too";
	EXPECT_EQ(*info.Compression, 1u);
	EXPECT_LE(largest, uint64 { PsdHeaderBytes });
	EXPECT_LT(asked, 256u) << "the fields alone, never a block's data";

	SPsdInfo whole;
	ASSERT_TRUE(ReadPsdInfo(file, psd.size(), whole, error)) << error.CStr();
	EXPECT_EQ(whole.CompositeOffset, info.CompositeOffset);
	EXPECT_EQ(whole.LayerCount, info.LayerCount);
	EXPECT_EQ(whole.Compression, info.Compression);
	EXPECT_TRUE(Decode(psd).Texels == Expected(spec, true));

	const auto failing = [&] (uint64 Offset, uint64 Length, FString& Error) -> std::optional<std::span<const uint8>>
	{
		if (Offset > 1024u * 1024u)
		{
			Error = FString("the test's source refuses it");
			return std::nullopt;
		}
		return file.subspan(static_cast<size_t>(Offset), static_cast<size_t>(Length));
	};
	EXPECT_FALSE(ReadPsdInfo(failing, psd.size(), info, error));
	EXPECT_TRUE(error.Contains("the test's source refuses it")) << error.CStr();
	EXPECT_TRUE(error.Contains("image resource block")) << error.CStr();
	EXPECT_EQ(info.PrefixBytesNeeded, 0u);
}

TEST(PsdKernelTest, AFileCutShortInEverySectionFailsWithItsOffset)
{
	for (const uint16 compression : { uint16 { 0u }, uint16 { 1u } })
	{
		test::SPsdSpec spec = Spec(3u, 8u, 4u, -1, compression);
		spec.ColorModeDataBytes = 10u;
		const std::vector<uint8> psd = test::MakePsd(spec);
		SPsdInfo info;
		FString error;
		ASSERT_TRUE(ReadPsdInfo(psd, psd.size(), info, error));
		const size_t cuts[] = {
			10u,                                                    // the header
			28u,                                                    // the colour mode data's length
			40u,                                                    // the image resources' length
			static_cast<size_t>(info.LayerSectionOffset) - 30u,    // inside the resources
			static_cast<size_t>(info.LayerSectionOffset) + 3u,     // the layer section
			static_cast<size_t>(info.CompositeOffset) + 1u,        // the compression
			static_cast<size_t>(info.CompositeOffset) + 40u,       // the row counts, or the first plane
			psd.size() - 1u,                                        // the last plane
		};
		for (const size_t cut : cuts)
		{
			SCOPED_TRACE(::testing::Message() << "compression " << compression << ", cut at " << cut);
			STextureImage image;
			bool bUnsupported = true;
			EXPECT_FALSE(DecodePsdComposite(std::span<const uint8>(psd).first(cut), image, error, &bUnsupported));
			EXPECT_FALSE(bUnsupported);
			EXPECT_TRUE(error.Contains(FString::Format("{}", cut))) << "names where the file ends: " << error.CStr();
			EXPECT_TRUE(image.Texels.empty());
		}
	}
	STextureImage image;
	FString error;
	const std::vector<uint8> notPsd = { 'P', 'K', 3, 4, 0, 0 };
	EXPECT_FALSE(DecodePsdComposite(notPsd, image, error));
	EXPECT_TRUE(error.Contains("8BPS")) << error.CStr();
}

// A length in the layer section that passes the section's end is damage, as the layer info's is: an Lr16 block claiming
// 0xFFFFFFFF bytes around its negative count, a tagged block before it running past the end (which would hide the count and
// drop the composite's transparency unsaid), and a global layer mask info running past it (the same) all fail ReadPsdInfo,
// so Analyze and the build say the same.
TEST(PsdKernelTest, ALayerSectionBlockPassingTheSectionsEndIsDamaged)
{
	test::SPsdSpec spec = Spec(3u, 16u, 4u, -1, 0u);
	spec.bCountInLr16 = true;
	const std::vector<uint8> psd = test::MakePsd(spec);
	SPsdInfo info;
	FString error;
	ASSERT_TRUE(ReadPsdInfo(psd, psd.size(), info, error)) << error.CStr();
	ASSERT_TRUE(info.HasMergedAlpha()) << "the count is in the Lr16 block";
	// Where MakePsd put each length: the global layer mask info's after the empty layer info's, each tagged block's after its key.
	const auto keyAt = [&] (const char* Key)
	{
		const auto at =
			std::search(psd.begin() + static_cast<ptrdiff_t>(info.LayerSectionOffset), psd.end(), Key, Key + 4);
		EXPECT_NE(at, psd.end()) << Key;
		return static_cast<size_t>(at - psd.begin());
	};
	const struct
	{
		const char* Name;
		size_t LengthAt;
		uint32 Length;
		const char* Damage;
	} cases[] = {
		{ "the Lr16 block", keyAt("Lr16") + 4u, 0xFFFFFFFFu, "'Lr16'" },
		{ "a tagged block before it", keyAt("FMsk") + 4u, 0x00100000u, "'FMsk'" },
		{
			"the global layer mask info", static_cast<size_t>(info.LayerSectionOffset) + 4u, 0x00100000u,
			"the global layer mask info"
		},
	};
	for (const auto& c : cases)
	{
		SCOPED_TRACE(c.Name);
		std::vector<uint8> damaged = psd;
		for (uint32 i = 0u; i < 4u; ++i)
		{
			damaged[c.LengthAt + i] = static_cast<uint8>(c.Length >> (24u - 8u * i));
		}
		EXPECT_FALSE(ReadPsdInfo(damaged, damaged.size(), info, error));
		EXPECT_TRUE(error.Contains("passes the layer section's end")) << error.CStr();
		EXPECT_TRUE(error.Contains(c.Damage)) << error.CStr();
		STextureImage image;
		bool bUnsupported = true;
		EXPECT_FALSE(DecodePsdComposite(damaged, image, error, &bUnsupported));
		EXPECT_FALSE(bUnsupported) << "damaged, not IMP011";
	}
}

// Decision 9: a truncated file is a failure, also when what the cut takes is a channel the reader does not use - a saved
// alpha channel, a spot channel past the merged transparency - which a file cut short loses first. The whole files decode.
TEST(PsdKernelTest, AFileCutShortInAChannelTheReaderIgnoresFailsToo)
{
	for (const uint16 compression : { uint16 { 0u }, uint16 { 1u } })
	{
		for (const test::SPsdSpec& spec : { Spec(3u, 8u, 4u, 0, compression), Spec(3u, 8u, 5u, -1, compression) })
		{
			SCOPED_TRACE(::testing::Message() << "compression " << compression << ", " << spec.Channels << " channels");
			const std::vector<uint8> psd = test::MakePsd(spec);
			EXPECT_TRUE(Decode(psd).Texels == Expected(spec, spec.LayerCount < 0)) << "the whole file";
			// The last byte; ten bytes; and (raw) the whole last channel, so every plane the reader uses is still there.
			std::vector<size_t> cuts = { psd.size() - 1u, psd.size() - 10u };
			if (compression == 0u)
			{
				cuts.push_back(psd.size() - static_cast<size_t>(spec.Width) * spec.Height);
			}
			for (const size_t cut : cuts)
			{
				SCOPED_TRACE(cut);
				STextureImage image;
				FString error;
				bool bUnsupported = true;
				EXPECT_FALSE(DecodePsdComposite(std::span<const uint8>(psd).first(cut), image, error, &bUnsupported));
				EXPECT_FALSE(bUnsupported);
				EXPECT_TRUE(error.Contains("the composite is cut short")) << error.CStr();
				EXPECT_TRUE(error.Contains(FString::Format("the file ends at {}", cut))) << error.CStr();
				EXPECT_TRUE(image.Texels.empty());
			}
		}
	}
}

// The reason for decision 9, and the proof that no template-visible decode changes: where stb 2.30 reads a PSD right (8-bit
// RGB, and RGBA with merged transparency), the reader gives its bytes; where it does not, it does not.
TEST(PsdKernelTest, StbsPsdPathGivesTheSameBytesWhereItIsRightAndWrongOnesElsewhere)
{
	const test::SPsdSpec same[] = {
		Spec(3u, 8u, 3u, 0, 0u), Spec(3u, 8u, 3u, 0, 1u), Spec(3u, 8u, 4u, -1, 0u), Spec(3u, 8u, 4u, -1, 1u),
		Spec(3u, 16u, 3u, 0, 0u), Spec(3u, 16u, 4u, -1, 0u)
	};
	for (const test::SPsdSpec& spec : same)
	{
		SCOPED_TRACE(
			::testing::Message() << spec.Channels << " channels, " << spec.Depth << " bits, compression "
				<< spec.Compression);
		const std::vector<uint8> psd = test::MakePsd(spec);
		int width = 0;
		int height = 0;
		const std::vector<uint8> stb = StbDecode(psd, width, height);
		ASSERT_FALSE(stb.empty()) << stbi_failure_reason();
		const STextureImage image = Decode(psd);
		EXPECT_EQ(static_cast<uint32>(width), image.Width);
		EXPECT_EQ(static_cast<uint32>(height), image.Height);
		EXPECT_TRUE(image.Texels == stb) << "not stb's bytes";
	}

	// Texels of low colour and middling alpha (the un-matting formula below zero) through both: the cast is stb's.
	{
		test::SPsdSpec spec = Spec(3u, 8u, 4u, -1, 0u);
		std::vector<uint8> psd = test::MakePsd(spec);
		const size_t planes = static_cast<size_t>(psd.size()) - 4u * 64u * 64u;
		for (size_t i = 0u; i < 64u * 64u; ++i)
		{
			psd[planes + i] = static_cast<uint8>(i % 7u);                           // red: near zero
			psd[planes + 3u * 64u * 64u + i] = static_cast<uint8>(1u + i % 254u);   // alpha: every middling value
		}
		int width = 0;
		int height = 0;
		const std::vector<uint8> stb = StbDecode(psd, width, height);
		ASSERT_FALSE(stb.empty());
		EXPECT_TRUE(Decode(psd).Texels == stb) << "the un-matting of negative values is not stb's";
	}

	// 16-bit RLE: stb unpacks w bytes of each 2w-byte row, so its bytes are wrong (or it gives up).
	{
		const test::SPsdSpec spec = Spec(3u, 16u, 3u, 0, 1u);
		const std::vector<uint8> psd = test::MakePsd(spec);
		int width = 0;
		int height = 0;
		const std::vector<uint8> stb = StbDecode(psd, width, height);
		const std::vector<uint8> right = Expected(spec, false);
		EXPECT_TRUE(stb.empty() || stb != right) << "stb decoded 16-bit RLE right";
		EXPECT_TRUE(Decode(psd).Texels == right);
	}
	// A saved alpha channel (layer count 0): stb un-mattes it as transparency.
	{
		const test::SPsdSpec spec = Spec(3u, 8u, 4u, 0, 1u);
		const std::vector<uint8> psd = test::MakePsd(spec);
		int width = 0;
		int height = 0;
		const std::vector<uint8> stb = StbDecode(psd, width, height);
		ASSERT_FALSE(stb.empty());
		EXPECT_NE(stb, Expected(spec, false)) << "stb took the saved channel for transparency";
		EXPECT_TRUE(Decode(psd).Texels == Expected(spec, false));
	}
	// Grayscale: stb refuses it.
	{
		const std::vector<uint8> psd = test::MakePsd(Spec(1u, 8u, 1u, 0, 1u));
		int width = 0;
		int height = 0;
		EXPECT_TRUE(StbDecode(psd, width, height).empty());
	}
}

TEST(PsdKernelTest, DecodeTextureImageSendsPsdBytesToTheReader)
{
	const test::SPsdSpec spec = Spec(1u, 16u, 2u, -1, 1u);
	const std::vector<uint8> psd = test::MakePsd(spec);
	const uint64 before = GetImagesDecodedCount();
	STextureImage image;
	FString error;
	bool bUnsupported = true;
	ASSERT_TRUE(DecodeTextureImage(psd, image, error, &bUnsupported)) << error.CStr();
	EXPECT_FALSE(bUnsupported);
	EXPECT_EQ(GetImagesDecodedCount(), before + 1u);
	EXPECT_TRUE(image.Texels == Expected(spec, true)) << "a Grayscale 16-bit RLE file stb cannot read";
	std::vector<uint8> broken = psd;
	broken.resize(broken.size() - 5u);
	EXPECT_FALSE(DecodeTextureImage(broken, image, error, &bUnsupported));
	EXPECT_FALSE(bUnsupported);
	EXPECT_TRUE(error.StartsWith("the PSD's composite cannot be read: ")) << error.CStr();
	EXPECT_EQ(GetImagesDecodedCount(), before + 2u);
}

// Decision 54's sweep: every prefix length and every single-byte flip of one small PSD gives a defined result.
TEST(PsdKernelTest, EveryPrefixAndEverySingleByteFlipOfASmallPsdGivesADefinedResult)
{
	test::SPsdSpec spec = Spec(3u, 8u, 4u, -1, 1u);
	spec.Width = 6u;
	spec.Height = 5u;
	const std::vector<uint8> psd = test::MakePsd(spec);
	const auto decode = [] (std::span<const uint8> File)
	{
		STextureImage image;
		FString error;
		if (DecodePsdComposite(File, image, error))
		{
			EXPECT_EQ(image.Texels.size(), static_cast<size_t>(image.Width) * image.Height * 4u);
			return true;
		}
		EXPECT_FALSE(error.IsEmpty());
		EXPECT_TRUE(image.Texels.empty());
		return false;
	};
	EXPECT_TRUE(decode(psd));
	for (size_t length = 0u; length < psd.size(); ++length)
	{
		EXPECT_FALSE(decode(std::span<const uint8>(psd).first(length))) << "a prefix of " << length << " bytes decoded";
	}
	std::vector<uint8> flipped = psd;
	for (size_t at = 0u; at < psd.size(); ++at)
	{
		for (const uint8 mask : { uint8 { 0x01u }, uint8 { 0xFFu } })
		{
			flipped[at] = static_cast<uint8>(psd[at] ^ mask);
			(void)decode(flipped);
			flipped[at] = psd[at];
		}
	}
}
