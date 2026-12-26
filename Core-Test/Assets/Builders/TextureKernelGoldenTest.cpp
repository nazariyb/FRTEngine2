// The texture kernel's golden (Assets/Pipeline/Builders/TextureKernel.h; AssetManager-Design §7.7, §14.2 "pure kernel
// first"; M8 decisions 20, 46; piece K8a). Invariant: Core-Test/Assets/Golden/TextureKernel-Demo.txt holds, for every
// committed image of the Demo template (each file of its own mounts that the Texture importer claims, in mount path
// order) and each colour space (Srgb, Linear, Normal), what the runtime's decode made of it before the kernel existed -
// its size, its mip count, the BLAKE3-160 of its mips' tight RGBA8 bytes (mip 0 first, concatenated) and its mean
// colour's four float bit patterns - and the texture kernel (DecodeTextureImage over the file's bytes, then
// BuildTextureMips with no cut) reproduces every line, in every configuration, Release included (packaged Release decodes
// through the kernel until R8b's switch, and MSVC 14.38 has miscompiled Release code before). The brief's subset of 8 for
// Debug and Release is not needed: the whole set takes about 2 s in Debug, the images spread over the hardware threads.
// The golden is a frozen record of the old path, written once, at 810fe8d, by this test's update mode from
// CTextureManager::Decode as it was then. Since 0abb0d9 that decode is the kernel itself, so nothing in the tree can write
// the record again without checking the kernel against its own output: FRT_UPDATE_GOLDENS=1 (which the other goldens'
// tests read too) fails here and writes nothing, and the lines are still compared. An image the golden lacks has no decode
// from before the kernel; its failure prints the kernel's line, for a commit that adds it to the record knowingly. The
// smoke's texture readback is compared with the same file (decision 46), so the bytes the GPU holds are proven against it
// too. The images are read in place, read-only.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <system_error>
#include <thread>
#include <vector>

#include "TestCommon.h"

#include "Assets/Discovery/Mounts.h"
#include "Assets/Pipeline/Builders/TextureKernel.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Types/TextureTypes.h"
#include "Containers/String.h"
#include "EnginePaths.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

using namespace frt;
using namespace frt::assets;


namespace
{
constexpr FStringLiteral GoldenHeader = "# FRT texture kernel golden v1";
// The tokens after a line's mount path: space, size, "mips", count, "bytes", hash, "mean", four bit patterns.
constexpr uint32 TokensAfterMountPath = 11u;
constexpr ETextureColorSpace Spaces[] = {
	ETextureColorSpace::Srgb, ETextureColorSpace::Linear, ETextureColorSpace::Normal
};
static_assert(std::size(Spaces) == TextureColorSpaceCount);


struct SImage
{
	FString MountPath;
	std::filesystem::path File;
};


// One golden line's key and text.
struct SGoldenLine
{
	FString MountPath;
	ETextureColorSpace Space = ETextureColorSpace::Srgb;
	FString Text;
};


std::filesystem::path GetGoldenPath ()
{
	return paths::GetEngineDir() / "Core-Test" / "Assets" / "Golden" / "TextureKernel-Demo.txt";
}

assets::CMountTable ResolveDemoMounts ()
{
	return assets::CMountTable::Resolve(
		paths::GetEngineContentDir(), paths::GetEngineConfigPath().parent_path(),
		paths::GetEngineDir() / "Templates" / "Demo", nullptr);
}

// Every file of the Demo template's own mounts the Texture importer claims, sorted by mount path.
std::vector<SImage> FindDemoImages (const assets::CMountTable& Mounts)
{
	std::vector<SImage> images;
	for (const assets::SMount& mount : Mounts.GetMounts())
	{
		if (mount.Kind == assets::EMountKind::Engine)
		{
			continue;
		}
		std::error_code ec;
		for (std::filesystem::recursive_directory_iterator it(mount.ContentDir, ec), end; !ec && it != end;
			it.increment(ec))
		{
			if (!it->is_regular_file(ec))
			{
				continue;
			}
			const FString name = FString::FromPath(it->path().filename());
			const SImporterDesc* importer = FindImporterForFile(name.View());
			if (importer == nullptr || importer->Name != FStringView("Texture"))
			{
				continue;
			}
			const std::filesystem::path& file = it->path();
			const std::optional<FString> mountPath = Mounts.ToMountPath(file);
			EXPECT_TRUE(mountPath.has_value()) << FString::FromPath(file).CStr() << " has no mount path";
			if (mountPath)
			{
				images.push_back(SImage { *mountPath, file });
			}
		}
		EXPECT_FALSE(ec) << FString::FromPath(mount.ContentDir).CStr() << ": " << ec.message();
	}
	std::sort(
		images.begin(), images.end(), [] (const SImage& A, const SImage& B) { return A.MountPath < B.MountPath; });
	return images;
}

// A golden line: the image's mount path, the space, then the mips' facts.
FString FormatLine (FStringView MountPath, ETextureColorSpace Space, const STextureMips& Mips)
{
	FString line = FString::Format(
		"{} {} {}x{} mips {} bytes ", MountPath, GetTextureColorSpaceName(Space), Mips.Width, Mips.Height,
		Mips.Mips.size());
	hash::CContentHasher hasher;
	for (const std::vector<uint8>& mip : Mips.Mips)
	{
		hasher.Update(std::span<const uint8>(mip));
	}
	hasher.Finalize().AppendText(line);
	line.Append(" mean");
	for (const float channel : Mips.MeanColor)
	{
		line.Append(FString::Format(" {:08x}", std::bit_cast<uint32>(channel)).View());
	}
	return line;
}

// Reads the golden: its header, comment lines, then one line per (image, space), each parsed to its key and checked for
// its shape. False with Error naming the first bad line.
bool ReadGolden (FStringView Text, std::vector<SGoldenLine>& Out, FString& Error)
{
	Out.clear();
	uint32 number = 0u;
	for (const FStringView line : Text.Lines())
	{
		++number;
		if (number == 1u)
		{
			if (line != GoldenHeader.View())
			{
				Error = FString::Format("line 1 is not \"{}\"", GoldenHeader);
				return false;
			}
			continue;
		}
		if (line.IsEmpty() || line.StartsWith('#'))
		{
			continue;
		}
		std::vector<FStringView> tokens;
		for (const FStringView token : line.Split(' '))
		{
			tokens.push_back(token);
		}
		if (tokens.size() <= TokensAfterMountPath)
		{
			Error = FString::Format(
				"line {}: {} tokens, expected a mount path and {} more", number, tokens.size(), TokensAfterMountPath);
			return false;
		}
		const size_t first = tokens.size() - TokensAfterMountPath;
		const std::optional<ETextureColorSpace> space = ParseTextureColorSpaceName(tokens[first]);
		const FStringView size = tokens[first + 1u];
		const uint32 x = size.Find('x');
		const bool bShape = space.has_value() && x != FStringView::NotFound && size.Left(x).ToUInt32().has_value()
			&& size.Mid(x + 1u).ToUInt32().has_value() && tokens[first + 2u] == FStringView("mips")
			&& tokens[first + 3u].ToUInt32().has_value() && tokens[first + 4u] == FStringView("bytes")
			&& hash::SContentHash::Parse(tokens[first + 5u]).has_value() && tokens[first + 6u] == FStringView("mean")
			&& std::all_of(tokens.begin() + static_cast<ptrdiff_t>(first + 7u), tokens.end(),
				[] (FStringView Bits) { return Bits.Len() == 8u && Bits.ToUInt32(16u).has_value(); });
		if (!bShape)
		{
			Error = FString::Format(
				"line {} is no \"<mount path> <space> <w>x<h> mips <n> bytes <hash> mean <4 x 8 hex>\": {}", number,
				line);
			return false;
		}
		SGoldenLine golden;
		golden.MountPath = FString(line.Left(static_cast<uint32>(tokens[first].GetData() - line.GetData()) - 1u));
		golden.Space = *space;
		golden.Text = FString(line);
		if (!Out.empty())
		{
			const SGoldenLine& previous = Out.back();
			const bool bOrdered = previous.MountPath < golden.MountPath
				|| (previous.MountPath == golden.MountPath
					&& static_cast<uint8>(previous.Space) < static_cast<uint8>(golden.Space));
			if (!bOrdered)
			{
				Error = FString::Format(
					"line {}: {} {} is not after {} {} (mount path order, then Srgb, Linear, Normal)", number,
					golden.MountPath, GetTextureColorSpaceName(golden.Space), previous.MountPath,
					GetTextureColorSpaceName(previous.Space));
				return false;
			}
		}
		Out.push_back(std::move(golden));
	}
	if (number == 0u)
	{
		Error = FString("the golden is empty");
		return false;
	}
	return true;
}

std::optional<FString> ReadGoldenText (const std::filesystem::path& File)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(File);
	if (!bytes)
	{
		return std::nullopt;
	}
	const FStringView text(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size()));
	return FString(text).Replace("\r\n", "\n");
}

// Runs Work(i) for i in [0, Count) on up to one thread per hardware thread: the images are independent, and the decode
// and the mips are pure.
template <typename TWork>
void RunInParallel (size_t Count, const TWork& Work)
{
	const size_t threads = (std::min)(Count, static_cast<size_t>((std::max)(1u, std::thread::hardware_concurrency())));
	std::atomic<size_t> next = 0u;
	std::vector<std::thread> pool;
	pool.reserve(threads);
	for (size_t t = 0u; t < threads; ++t)
	{
		pool.emplace_back([&]
		{
			for (size_t i = next.fetch_add(1u); i < Count; i = next.fetch_add(1u))
			{
				Work(i);
			}
		});
	}
	for (std::thread& thread : pool)
	{
		thread.join();
	}
}

// The kernel's decode of one image (its bytes read whole, then DecodeTextureImage) and its mips in each space, as golden
// lines; where it fails, a line that says why (and so differs from the golden's).
std::array<FString, TextureColorSpaceCount> DecodeWithKernel (const SImage& Image)
{
	std::array<FString, TextureColorSpaceCount> lines;
	FString error;
	STextureImage decoded;
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Image.File, &error);
	if (!bytes || !DecodeTextureImage(*bytes, decoded, error))
	{
		lines.fill(FString::Format("{} does not decode: {}", Image.MountPath, error));
		return lines;
	}
	for (const ETextureColorSpace space : Spaces)
	{
		STextureMips mips;
		lines[static_cast<uint8>(space)] = BuildTextureMips(decoded, space, STextureMipOptions {}, mips)
			? FormatLine(Image.MountPath.View(), space, mips)
			: FString::Format("{} has no mips", Image.MountPath);
	}
	return lines;
}
}


TEST(TextureKernelGoldenTest, EveryCommittedDemoImageDecodesToItsGoldenLineInEachColourSpace)
{
	FRT_TEST_MEMORY_POOL();
	const auto start = std::chrono::steady_clock::now();

	// Update mode has nothing to write with: the record's writer was the decode before the kernel, and today's runtime
	// decode is the kernel this test checks. The lines are compared all the same.
	const bool bUpdate = platform::GetEnvironmentValue("FRT_UPDATE_GOLDENS") == std::optional<FString>(FString("1"));
	EXPECT_FALSE(bUpdate)
		<< "TextureKernel-Demo.txt is a frozen record of the runtime's texture decode before the texture kernel "
			"existed, written once at 810fe8d; that decode is the kernel now, so FRT_UPDATE_GOLDENS=1 would record the kernel "
			"against itself: nothing is written, and the file is checked as it is";

	const assets::CMountTable mounts = ResolveDemoMounts();
	const std::vector<SImage> images = FindDemoImages(mounts);
	ASSERT_FALSE(images.empty()) << "no image in "
		<< FString::FromPath(paths::GetEngineDir() / "Templates" / "Demo").CStr();

	const std::optional<FString> goldenText = ReadGoldenText(GetGoldenPath());
	ASSERT_TRUE(goldenText.has_value()) << "no golden at " << FString::FromPath(GetGoldenPath()).CStr()
		<< " (a frozen record, committed at 810fe8d)";
	std::vector<SGoldenLine> golden;
	FString error;
	ASSERT_TRUE(ReadGolden(goldenText->View(), golden, error)) << error.CStr();

	// Every committed image has its three lines, and the golden names no other image.
	std::vector<FString> goldenImages;
	for (const SGoldenLine& line : golden)
	{
		if (goldenImages.empty() || goldenImages.back() != line.MountPath)
		{
			goldenImages.push_back(line.MountPath);
		}
	}
	std::vector<FString> committedImages;
	for (const SImage& image : images)
	{
		committedImages.push_back(image.MountPath);
	}
	EXPECT_EQ(goldenImages, committedImages)
		<< "the golden's images are not Demo's committed images: a removed image's lines go, and "
			"a new image's lines are the kernel's (printed below), each in a commit that says so";
	EXPECT_EQ(golden.size(), goldenImages.size() * TextureColorSpaceCount)
		<< "every image has one line per colour space";

	// Every image's lines, made now by the kernel, equal the golden's (every configuration checks every image: about 2 s in
	// Debug on the 9950X3D's 32 threads, under the brief's 20 s for the full set).
	std::vector<std::array<FString, TextureColorSpaceCount>> lines(images.size());
	RunInParallel(images.size(), [&] (size_t Index) { lines[Index] = DecodeWithKernel(images[Index]); });
	uint32 compared = 0u;
	for (size_t i = 0u; i < images.size(); ++i)
	{
		for (const ETextureColorSpace space : Spaces)
		{
			const auto it = std::find_if(
				golden.begin(), golden.end(),
				[&] (const SGoldenLine& Line) { return Line.MountPath == images[i].MountPath && Line.Space == space; });
			if (it == golden.end())
			{
				ADD_FAILURE() << "no golden line for " << images[i].MountPath.CStr() << " "
					<< GetTextureColorSpaceName(space)
					<< "; it has no decode from before the kernel, and the kernel gives: "
					<< lines[i][static_cast<uint8>(space)].CStr();
				continue;
			}
			EXPECT_EQ(lines[i][static_cast<uint8>(space)], it->Text)
				<< "the kernel's decode of " << images[i].MountPath.CStr() << " in " << GetTextureColorSpaceName(space)
				<< " differs from the golden";
			++compared;
		}
	}
	const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	std::printf(
		"[ golden   ] %u lines of %u images reproduced; %.2f s\n", compared, static_cast<uint32>(images.size()),
		seconds);
}
