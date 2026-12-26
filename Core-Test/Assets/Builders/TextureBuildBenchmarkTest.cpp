// The Texture builder's rate (Assets/Pipeline/Builders/TextureBuilder.h; M8 decisions 41 and 42; piece K8b): four
// synthetic images of Demo's committed sizes - 2048x2048, 1024x1024, 512x512 and the 4x4 - built in-process through
// the builder (decode, the kernel's box mips, the chunk layout and the header; no DDC, no zstd), one untimed warm-up pass,
// then the median of 5 passes. Figure: DecodeMipsMsPerMiB, a pass's milliseconds per MiB of mip 0 (21 MiB of texels a
// pass). The images are noise PNGs of stored deflate blocks (so stb's inflate copies rather than decodes: the figure
// tracks the kernel and the layout, which every image pays, more than a format's entropy decoder). No design target: §5.11
// has no texture row. Dev only (Release registers no builder and skips); Debug prints the figure from one pass and judges
// nothing; it never joins the nightly and RelativePerf never judges it (decision 41).
//
// Guard (Development): provisional, from K8b's own readings on 2026-11-30 (unpinned, other worktrees idle): six runs alone
// 2.52-2.85 ms/MiB, one whole Development Core-Test run 2.71, one filtered run beside other work 4.48. 10 ms/MiB is about
// 2x the largest alone reading on CCD1 (memory-bound code runs about 1.7x slower there); the orchestrator re-derives it by
// decision 42's rule on the merged tip (three whole Development Core-Test runs, ten runs of the test alone) and names it in
// that commit.
//
// M9c (decision 35 of the orchestrator's log; piece V): DISABLED_TheDccSourcesOfTwoKBuildBesideAPng, X's third figure - the
// Texture build of a 2048x2048 Photoshop file (DccFixtures' MakePsd: RGB 8-bit, PackBits RLE, through PsdKernel) and of a
// 2048x2048 Krita file's merged PNG (MakeKra over MakeNoiseRgba's PNG: the record's translated image, read through
// GetIntermediate as the build service hands it over) against the same noise as a plain 2048x2048 PNG, each the median of 5
// passes after a warm-up, printed; the Krita file's Translate step (TranslateKritaImage: the zip reader and the CRC) is timed
// apart. Figures only, no guard: the orchestrator measures it alone at the stage-2 gate (--gtest_also_run_disabled_tests).
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <span>
#include <vector>

#include "TestCommon.h"
#include "../DccFixtures.h"
#include "Assets/BenchmarkBudget.h"

#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/TextureBuilder.h"
#include "Assets/Pipeline/Builders/TranslatedImage.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/KritaTranslate.h"
#include "BuildConfig.h"
#include "Hash/StableHash.h"

using namespace frt;
using namespace frt::assets;
using bench::CheckBudget;
using bench::SBudget;


namespace
{
constexpr const char* Prefix = "[textures]";

std::vector<uint8> MakeNoise (uint32 Width, uint32 Height, uint32 Seed)
{
	std::vector<uint8> texels(static_cast<size_t>(Width) * Height * 4u);
	uint32 state = Seed * 2654435761u + 1u;
	for (uint8& byte : texels)
	{
		state = state * 1664525u + 1013904223u;
		byte = static_cast<uint8>(state >> 24u);
	}
	return texels;
}

void AppendBe32 (std::vector<uint8>& Out, uint32 Value)
{
	Out.insert(Out.end(), { uint8(Value >> 24u), uint8(Value >> 16u), uint8(Value >> 8u), uint8(Value) });
}

// An RGBA PNG of Texels: one IDAT of stored deflate blocks, CRCs and the Adler-32 written.
std::vector<uint8> MakePng (uint32 Width, uint32 Height, std::span<const uint8> Texels)
{
	std::vector<uint8> raw;
	raw.reserve(static_cast<size_t>(Height) * (Width * 4u + 1u));
	for (uint32 y = 0u; y < Height; ++y)
	{
		raw.push_back(0u);
		const uint8* row = Texels.data() + static_cast<size_t>(y) * Width * 4u;
		raw.insert(raw.end(), row, row + static_cast<size_t>(Width) * 4u);
	}
	uint32 a = 1u;
	uint32 b = 0u;
	for (const uint8 byte : raw)
	{
		a = (a + byte) % 65521u;
		b = (b + a) % 65521u;
	}
	std::vector<uint8> zlib = { 0x78, 0x01 };
	for (size_t at = 0u; at < raw.size();)
	{
		const uint32 length = static_cast<uint32>((std::min)(raw.size() - at, size_t { 65535u }));
		zlib.insert(
			zlib.end(),
			{
				uint8(at + length == raw.size() ? 1u : 0u), uint8(length), uint8(length >> 8u), uint8(~length),
				uint8(~length >> 8u)
			});
		zlib.insert(
			zlib.end(), raw.begin() + static_cast<ptrdiff_t>(at), raw.begin() + static_cast<ptrdiff_t>(at + length));
		at += length;
	}
	AppendBe32(zlib, (b << 16u) | a);
	std::vector<uint8> png = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	const auto chunk = [&] (const char* Type, std::span<const uint8> Data)
	{
		AppendBe32(png, static_cast<uint32>(Data.size()));
		const size_t typeAt = png.size();
		png.insert(png.end(), Type, Type + 4);
		png.insert(png.end(), Data.begin(), Data.end());
		uint32 crc = 0xFFFFFFFFu;
		for (size_t i = typeAt; i < png.size(); ++i)
		{
			crc ^= png[i];
			for (uint32 bit = 0u; bit < 8u; ++bit)
			{
				crc = (crc >> 1u) ^ (0xEDB88320u & (0u - (crc & 1u)));
			}
		}
		AppendBe32(png, ~crc);
	};
	std::vector<uint8> header;
	AppendBe32(header, Width);
	AppendBe32(header, Height);
	header.insert(header.end(), { 8u, 6u, 0u, 0u, 0u });
	chunk("IHDR", header);
	chunk("IDAT", zlib);
	chunk("IEND", {});
	return png;
}


// The builder's view of a source: the bytes, and nothing else answered. With a Translated value (M9c's Krita case, decision
// 35), the record has a Translate step (HasTranslate) whose `Image` value GetIntermediate answers, as the build service does.
class CBenchmarkContext final : public IBuildContext
{
public:
	explicit CBenchmarkContext (
		std::span<const uint8> InSource,
		FStringView MountPath = "/Project/Benchmark.png",
		std::span<const uint8> InTranslated = {})
		: Source(InSource)
		, Translated(InTranslated)
	{
		Asset.MountPath = MountPath;
		Asset.AssetType = EAssetTypeIndex::Texture;
	}

	virtual std::span<const uint8> ReadSource () override { return Source; }
	virtual EInputResult ReadInputFile (FStringView, std::vector<uint8>&) override { return EInputResult::Missing; }

	virtual EInputResult GetUpstream (const SAssetId&, FStringView, SBlobView&) override
	{
		return EInputResult::Missing;
	}

	virtual EInputResult GetConfig (FStringView, FStringView, FString&) override { return EInputResult::Missing; }
	virtual reflect::TypeId GetType (FStringView) override { return reflect::InvalidTypeId; }
	virtual SAssetId ResolvePath (FStringView, FStringView) override { return SAssetId {}; }
	virtual uint32 AddReference (const SAssetId&, EDepFlags, FStringView) override { return 0u; }
	virtual bool PeekForValidation (FStringView, std::vector<uint8>&) override { return false; }
	virtual void* AllocScratch (size_t, size_t) override { return nullptr; }
	virtual const STargetView& GetTarget () const override { return Target; }
	virtual void Report (const SDiagnostic& Diagnostic) override { ADD_FAILURE() << Diagnostic.Message.CStr(); }
	virtual bool IsCancelled () const override { return false; }
	virtual const SBuildAssetInfo& GetAsset () const override { return Asset; }

	// M9a's appended members (AssetBuilder.h): this fake has no SubAssets.Remap, and a Translate step only with a Translated value.
	virtual EInputResult GetIntermediate (FStringView Value, SBlobView& Out) override
	{
		if (!Translated.empty() && Value == FStringView(TranslatedImageValueName))
		{
			Out = SBlobView { Translated, hash::HashContent(Translated) };
			return EInputResult::Ok;
		}
		Out = SBlobView {};
		return EInputResult::Missing;
	}

	virtual bool GetSubAssetRemap (FStringView /*Label*/, SAssetId& Out, EAssetTypeIndex& OutAssetType) override
	{
		Out = SAssetId {};
		OutAssetType = EAssetTypeIndex::Invalid;
		return false;
	}

	// M9c (decision 50): no tool runs here, and the record has a Translate step only with a Translated value.
	virtual EInputResult RunTool (const SToolRequest& /*Request*/, SToolResult& /*Out*/) override
	{
		return EInputResult::Missing;
	}

	virtual bool HasTranslate () const override { return !Translated.empty(); }

private:
	std::span<const uint8> Source;
	std::span<const uint8> Translated;
	SBuildAssetInfo Asset;
	STargetView Target { "D3D12", "Win64-D3D12" };
};
}


TEST(TextureBuildBenchmarkTest, BuildsDemoSizedTexturesAtAFixedRate)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Texture builder is dev-only: Release builds no asset";
#else
	FRT_TEST_MEMORY_POOL();
	constexpr uint32 Sides[] = { 2048u, 1024u, 512u, 4u };
	std::vector<std::vector<uint8>> images;
	double mib = 0.0;
	for (const uint32 side : Sides)
	{
		images.push_back(MakePng(side, side, MakeNoise(side, side, side)));
		mib += static_cast<double>(side) * side * 4.0 / (1024.0 * 1024.0);
	}
	SResolvedSettings settings;
	settings.Table = FindImporter("Texture")->GetSettings();
	for (uint16 field = 0u; field < settings.Table->Fields.size(); ++field)
	{
		settings.Values.push_back(SSettingValue { field, settings.Table->Fields[field].Default, {} });
	}

	const IAssetBuilder& builder = GetTextureBuilder();
	const auto pass = [&] ()
	{
		const auto start = std::chrono::steady_clock::now();
		for (const std::vector<uint8>& image : images)
		{
			CBenchmarkContext context(image);
			SBuildOutputs out;
			EXPECT_EQ(builder.Build(context, settings, out), EBuildResult::Ok);
		}
		return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	};
	const uint32 passes = FRT_BUILD_DEBUG ? 1u : 5u;
	if constexpr (!FRT_BUILD_DEBUG)
	{
		(void)pass();   // warm-up: the allocator's pages and the code
	}
	std::vector<double> times;
	for (uint32 i = 0u; i < passes; ++i)
	{
		times.push_back(pass());
	}
	std::sort(times.begin(), times.end());
	const double median = times[times.size() / 2u];
	std::printf(
		"%s %u images, %.2f MiB of mip 0 a pass; passes %.1f .. %.1f ms\n", Prefix, static_cast<uint32>(images.size()),
		mib, times.front(), times.back());
	// Development guard (decision 42): at M8's merge on d4570ab the formula (10 runs alone, 3 whole-suite runs) gave 6.1 ms/MiB
	// (5.1 at db6dff8), so the 10 ms/MiB guard K8b set holds unchanged.
	CheckBudget(Prefix, "DecodeMipsMsPerMiB", median / mib, SBudget { -1.0, -1.0, -1.0, 10.0 }, "ms/MiB");
#endif
}


TEST(TextureBuildBenchmarkTest, DISABLED_TheDccSourcesOfTwoKBuildBesideAPng)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Texture builder is dev-only: Release builds no asset";
#else
	FRT_TEST_MEMORY_POOL();
	constexpr uint32 Side = 2048u;
	const std::vector<uint8> png = test::MakePng(Side, Side, test::MakeNoiseRgba(Side, Side, Side));
	test::SPsdSpec psdSpec;
	psdSpec.Width = Side;
	psdSpec.Height = Side;
	const std::vector<uint8> psd = test::MakePsd(psdSpec);
	const std::vector<uint8> kra = test::MakeKra(png);
	SResolvedSettings settings;
	settings.Table = FindImporter("Texture")->GetSettings();
	for (uint16 field = 0u; field < settings.Table->Fields.size(); ++field)
	{
		settings.Values.push_back(SSettingValue { field, settings.Table->Fields[field].Default, {} });
	}
	const IAssetBuilder& builder = GetTextureBuilder();
	// The milliseconds of Passes runs of Run, after one untimed warm-up: the median, the fastest and the slowest.
	struct STimes
	{
		double Median = 0.0;
		double Min = 0.0;
		double Max = 0.0;
	};
	const auto timeIt = [] (auto&& Run)
	{
		constexpr uint32 Passes = 5u;
		(void)Run();
		std::vector<double> times;
		for (uint32 i = 0u; i < Passes; ++i)
		{
			const auto start = std::chrono::steady_clock::now();
			EXPECT_TRUE(Run());
			times.push_back(
				std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
		}
		std::sort(times.begin(), times.end());
		return STimes { times[times.size() / 2u], times.front(), times.back() };
	};
	const auto build = [&] (std::span<const uint8> Source, FStringView MountPath, std::span<const uint8> Translated)
	{
		CBenchmarkContext context(Source, MountPath, Translated);
		SBuildOutputs out;
		return builder.Build(context, settings, out) == EBuildResult::Ok;
	};

	// The Krita file's Translate step: the merged PNG extracted (CRC-checked) into the record's `Image` value.
	std::vector<uint8> image;
	const STimes translate = timeIt([&]
	{
		CBenchmarkContext context(kra, "/Project/Benchmark.kra");
		SBuildOutputs out;
		const bool bOk =
			TranslateKritaImage(context, out) == EBuildResult::Ok && out.Find(TranslatedImageValueName) != nullptr;
		if (bOk)
		{
			image = out.Find(TranslatedImageValueName)->Bytes;
		}
		return bOk;
	});
	ASSERT_TRUE(ReadTranslatedImage(image).has_value());
	const STimes pngTimes = timeIt([&] { return build(png, "/Project/Benchmark.png", {}); });
	const STimes psdTimes = timeIt([&] { return build(psd, "/Project/Benchmark.psd", {}); });
	const STimes kraTimes = timeIt([&] { return build(kra, "/Project/Benchmark.kra", image); });
	const auto line = [] (const char* What, size_t Bytes, const STimes& Times)
	{
		std::printf(
			"%s %s (%.1f MiB): build %.1f ms median of 5 (%.1f .. %.1f)\n", Prefix, What,
			static_cast<double>(Bytes) / (1024.0 * 1024.0), Times.Median, Times.Min, Times.Max);
	};
	line("2048x2048 PNG (noise, stored deflate)", png.size(), pngTimes);
	line("2048x2048 PSD (RGB 8-bit, PackBits RLE)", psd.size(), psdTimes);
	line("2048x2048 Krita merged PNG (the PNG above, from its translated image)", kra.size(), kraTimes);
	std::printf(
		"%s the Krita file's Translate (zip directory, extraction and CRC-32 of its merged PNG): %.1f ms median of 5 (%.1f .. %.1f)\n",
		Prefix, translate.Median, translate.Min, translate.Max);
#endif
}
