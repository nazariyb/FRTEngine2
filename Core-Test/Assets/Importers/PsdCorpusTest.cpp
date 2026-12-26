// The PSD composite reader over real Photoshop files (M9c decisions 9 and 10, [61]): a one-off run, DISABLED_ so a normal
// Core-Test run never reads a machine's own files. FRT_PSD_CORPUS_LIST names a UTF-8 text file with one absolute path a line;
// the test prints counts only, never a path. Invariants, per file:
// - its header sections read (ReadPsdInfo) and the reader takes its composite (CheckPsdSupported), or it is counted IMP011;
// - every composite stb_image 2.30 decodes correctly - 8-bit RGB, 3 channels or 4 with a negative layer count, raw or RLE - is
//   decoded by DecodePsdComposite and by this file's own stb (its PSD path, STB_IMAGE_STATIC), byte-equal: any difference is
//   a defect of the reader;
// - every other composite it takes (16 bits, a saved alpha channel, five channels, Grayscale) decodes without error to the
//   header's dimensions.
//
//   set FRT_PSD_CORPUS_LIST=<list file>
//   Binaries\Win64\Development\Core-Test.exe --gtest_also_run_disabled_tests --gtest_filter=PsdCorpusTest.*
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <vector>

#include "Assets/Pipeline/Builders/PsdKernel.h"
#include "Assets/Pipeline/Builders/TextureKernel.h"
#include "Containers/String.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

// stb_image with its PSD path, internal to this file (as PsdKernelTest.cpp has it).
#pragma warning(push, 0)
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#include "../../../ThirdParty/Stb/stb_image.h"
#pragma warning(pop)

using namespace frt;
using namespace frt::assets;


TEST(PsdCorpusTest, DISABLED_EveryPsdOfTheListReadsAndStbsCasesDecodeToStbsBytes)
{
	const std::filesystem::path list = platform::GetEnvironmentPath("FRT_PSD_CORPUS_LIST");
	if (list.empty())
	{
		GTEST_SKIP() << "FRT_PSD_CORPUS_LIST names no list file";
	}
	const std::optional<FString> text = platform::ReadFileText(list);
	ASSERT_TRUE(text.has_value()) << "the list file cannot be read";
	struct SCounts
	{
		uint32 Files = 0u, Unreadable = 0u, HeaderFailed = 0u, Imp011 = 0u;
		uint32 StbCases = 0u, StbEqual = 0u, StbDifferent = 0u, StbRefused = 0u, StbCaseDecodeFailed = 0u;
		uint32 Others = 0u, OthersDecoded = 0u, OthersFailed = 0u;
		uint32 Rgb = 0u, Gray = 0u, Bits16 = 0u, Rle = 0u, Raw = 0u, MergedAlpha = 0u, SavedAlpha = 0u,
			MoreChannels = 0u, NoVersionInfo = 0u;
	} counts;
	for (FStringView line : text->View().Lines())
	{
		line.TrimStartAndEndInline();
		if (line.IsEmpty())
		{
			continue;
		}
		++counts.Files;
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(line.ToPath());
		if (!bytes.has_value())
		{
			++counts.Unreadable;
			continue;
		}
		SPsdInfo info;
		FString error;
		if (!ReadPsdInfo(*bytes, bytes->size(), info, error))
		{
			++counts.HeaderFailed;
			ADD_FAILURE() << "file " << counts.Files << ": the header does not read: " << error.CStr();
			continue;
		}
		if (!CheckPsdSupported(info, error))
		{
			++counts.Imp011;
			continue;
		}
		counts.Rgb += info.ColorMode == 3u ? 1u : 0u;
		counts.Gray += info.ColorMode == 1u ? 1u : 0u;
		counts.Bits16 += info.Depth == 16u ? 1u : 0u;
		counts.Rle += *info.Compression == 1u ? 1u : 0u;
		counts.Raw += *info.Compression == 0u ? 1u : 0u;
		counts.MergedAlpha += info.HasMergedAlpha() ? 1u : 0u;
		counts.SavedAlpha += !info.HasMergedAlpha() && info.Channels > info.GetColorChannels() ? 1u : 0u;
		counts.MoreChannels += info.Channels > info.GetColorChannels() + 1u ? 1u : 0u;
		counts.NoVersionInfo += info.bVersionInfo ? 0u : 1u;

		STextureImage image;
		const bool bDecoded = DecodePsdComposite(*bytes, image, error);
		const bool bStbCase = info.ColorMode == 3u && info.Depth == 8u
			&& (info.Channels == 3u || (info.Channels == 4u && info.LayerCount < 0));
		if (bStbCase)
		{
			++counts.StbCases;
			if (!bDecoded)
			{
				++counts.StbCaseDecodeFailed;
				ADD_FAILURE() << "file " << counts.Files << ": does not decode: " << error.CStr();
				continue;
			}
			int width = 0;
			int height = 0;
			int channels = 0;
			stbi_uc* const pixels =
				stbi_load_from_memory(bytes->data(), static_cast<int>(bytes->size()), &width, &height, &channels, 4);
			if (pixels == nullptr)
			{
				++counts.StbRefused;
				continue;
			}
			const bool bEqual = static_cast<uint32>(width) == image.Width && static_cast<uint32>(height) == image.Height
				&& std::equal(image.Texels.begin(), image.Texels.end(), pixels);
			stbi_image_free(pixels);
			if (bEqual)
			{
				++counts.StbEqual;
			}
			else
			{
				++counts.StbDifferent;
				ADD_FAILURE() << "file " << counts.Files << ": not stb's bytes";
			}
			continue;
		}
		++counts.Others;
		if (bDecoded && image.Width == info.Width && image.Height == info.Height)
		{
			++counts.OthersDecoded;
		}
		else
		{
			++counts.OthersFailed;
			ADD_FAILURE() << "file " << counts.Files << ": does not decode to its header's size: " << error.CStr();
		}
	}
	std::printf(
		"[psd corpus] files %u, unreadable %u, header failed %u, IMP011 %u\n", counts.Files, counts.Unreadable,
		counts.HeaderFailed, counts.Imp011);
	std::printf(
		"[psd corpus] stb cases %u: equal %u, different %u, stb refused %u, our decode failed %u\n", counts.StbCases,
		counts.StbEqual, counts.StbDifferent, counts.StbRefused, counts.StbCaseDecodeFailed);
	std::printf(
		"[psd corpus] others %u: decoded %u, failed %u\n", counts.Others, counts.OthersDecoded, counts.OthersFailed);
	std::printf(
		"[psd corpus] RGB %u, Grayscale %u, 16-bit %u, RLE %u, raw %u, merged alpha %u, saved alpha %u, more channels %u, no 0x0421 %u\n",
		counts.Rgb, counts.Gray, counts.Bits16, counts.Rle, counts.Raw, counts.MergedAlpha, counts.SavedAlpha,
		counts.MoreChannels, counts.NoVersionInfo);
	EXPECT_GT(counts.Files, 0u);
}
