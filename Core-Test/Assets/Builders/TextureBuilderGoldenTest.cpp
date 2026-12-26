// The Texture builder bit-exact on Demo's real images (Assets/Pipeline/Builders/TextureBuilder.h; AssetManager-Design §7.7,
// §11.3, §16.2 M8 "bit-exact"; M8 decisions 22, 23, 46; piece K8b). The footprint re-layout, the tail and band planning,
// zstd and the header meet Demo's sizes only here and in captures, which sample few texels. Invariant: every committed
// image of the Demo template, in every colour space its TextureKernel-Demo.txt lines give (Srgb, Linear, Normal), built
// through the real CBuildService into a DDC of the test's own and read back as a loader reads it (each value from its file,
// zstd inflated), is a Header that ReadCookedContainer and ReadCookedTexturePayload accept - its size, mip count, colour
// space and mean colour's bit patterns the golden line's - whose mips, taken out of the footprint layout and concatenated,
// hash (BLAKE3-160) to the line's hash, and every bulk value's raw size is its footprint total, the plan's.
//
// Demo is read in place and read-only: a reader registry (no snapshot, no lock, no lifecycle) over the checkout's
// Templates/Demo as /Project, with /Engine's content an empty directory of the test's and its Config the test's, whose
// Assets.yml - every mount's trailing fallback - gives each image a Variants rule naming the two spaces other than its
// main ColorSpace (the one its meta and Demo's rules resolve to, read first through the rules engine), so the image and
// its two `variant:<Space>` sub-assets build its three spaces; the build service keeps its BuildState in memory. Nothing is
// written into the checkout.
// Development builds all 79 images (237 steps); Debug a subset of 8 covering PNG and JPEG (.jpg and .jpeg), every size
// class of Demo (4x4, 512, 1024, 2048) and the 4x4 image; Release skips (the builder is dev-only). Over the ~2 s rule by
// design: this is §16.2's "bit-exact" on real content (on the 9950X3D, 16 workers: Development 3.5 s for the 237 steps,
// Debug 1.7 s for the subset's 24; the figure is printed).
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "TestProcess.h"
#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

#include "Assets/AssetRegistry.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Types/CookedLayout.h"
#include "Assets/Types/TextureTypes.h"
#include "Containers/String.h"
#include "EnginePaths.h"
#include "Hash/Compression.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


namespace
{
constexpr FStringLiteral GoldenHeader = "# FRT texture kernel golden v1";
constexpr uint32 TokensAfterMountPath = 11u;   // space, size, "mips", count, "bytes", hash, "mean", four bit patterns

// Debug's subset: PNG and JPEG, every size class (4x4, 512, 1024, 2048) and the 4x4 image.
constexpr FStringLiteral DebugSubset[] = {
	"/Project/Models/Cube/Cube_BaseColor.png",
	"/Project/Models/Duck/DuckCM.png",
	"/Project/Models/Fox/Texture.png",
	"/Project/Models/Lantern/Lantern_normal.png",
	"/Project/Models/Skull/textures/defaultMat_normal.jpeg",
	"/Project/Models/Sponza/16885566240357350108.jpg",
	"/Project/Models/Sponza/5061699253647017043.png",
	"/Project/Models/Sponza/white.png",
};


// One line of TextureKernel-Demo.txt, parsed.
struct SGoldenLine
{
	FString MountPath;
	ETextureColorSpace Space = ETextureColorSpace::Srgb;
	uint32 Width = 0u;
	uint32 Height = 0u;
	uint32 MipCount = 0u;
	hash::SContentHash Hash;
	uint32 MeanBits[4] = {};
};


bool ReadGolden (FStringView Text, std::vector<SGoldenLine>& Out, FString& Error)
{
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
			Error = FString::Format("line {} has {} tokens", number, tokens.size());
			return false;
		}
		const size_t first = tokens.size() - TokensAfterMountPath;
		SGoldenLine golden;
		golden.MountPath = FString(line.Left(static_cast<uint32>(tokens[first].GetData() - line.GetData()) - 1u));
		const std::optional<ETextureColorSpace> space = ParseTextureColorSpaceName(tokens[first]);
		const FStringView size = tokens[first + 1u];
		const uint32 x = size.Find('x');
		const std::optional<uint32> width = x != FStringView::NotFound ? size.Left(x).ToUInt32() : std::nullopt;
		const std::optional<uint32> height = x != FStringView::NotFound ? size.Mid(x + 1u).ToUInt32() : std::nullopt;
		const std::optional<uint32> mips = tokens[first + 3u].ToUInt32();
		const std::optional<hash::SContentHash> hash = hash::SContentHash::Parse(tokens[first + 5u]);
		if (!space || !width || !height || !mips || !hash || tokens[first + 2u] != FStringView("mips")
			|| tokens[first + 4u] != FStringView("bytes") || tokens[first + 6u] != FStringView("mean"))
		{
			Error = FString::Format("line {} is no golden line: {}", number, line);
			return false;
		}
		golden.Space = *space;
		golden.Width = *width;
		golden.Height = *height;
		golden.MipCount = *mips;
		golden.Hash = *hash;
		for (uint32 i = 0u; i < 4u; ++i)
		{
			const std::optional<uint32> bits = tokens[first + 7u + i].ToUInt32(16u);
			if (!bits)
			{
				Error = FString::Format("line {}: mean {} is not 8 hex digits", number, i);
				return false;
			}
			golden.MeanBits[i] = *bits;
		}
		Out.push_back(std::move(golden));
	}
	return number > 0u;
}

std::optional<std::vector<uint8>> ReadFile (const std::filesystem::path& Path)
{
	return platform::ReadFileBytes(Path);
}

// Runs Work(i) for i in [0, Count) on up to Threads threads.
template <typename TWork>
void RunInParallel (size_t Count, uint32 Threads, const TWork& Work)
{
	std::atomic<size_t> next = 0u;
	std::vector<std::thread> pool;
	for (uint32 t = 0u; t < (std::min)(static_cast<size_t>(Threads), Count); ++t)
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


// The test's scratch directory (its /Engine and its DDC), removed at the end.
struct SScratch
{
	SScratch ()
		: Path(
			std::filesystem::temp_directory_path()
			/ FString::Format("FRT Текстура 纹理 {}", platform::GetCurrentProcessId()).ToPath())
	{
		std::error_code ec;
		std::filesystem::remove_all(Path, ec);
		std::filesystem::create_directories(Path, ec);
	}

	~SScratch ()
	{
		std::error_code ec;
		std::filesystem::remove_all(Path, ec);
	}

	SScratch (const SScratch&) = delete;
	SScratch& operator= (const SScratch&) = delete;

	std::filesystem::path Path;
};


// What tells a write that went wrong from a read that did, once a value of the DDC is not the one its record names: whether
// the file reads the same again, and where a copy of it is kept, for the test's own folder goes with the test.
FString KeepWrongValue (const std::filesystem::path& File, const std::vector<uint8>& FirstRead)
{
	const std::optional<std::vector<uint8>> again = ReadFile(File);
	FString text(
		!again ? "a second read fails"
			: *again == FirstRead ? "a second read gives the same bytes"
			: "a second read gives other bytes");
	std::error_code ec;
	const std::filesystem::path folder = std::filesystem::temp_directory_path(ec) / "FRT wrong DDC values";
	const std::filesystem::path kept =
		folder / FString::Format("{}-{}.val", FString::FromPath(File.stem()), platform::GetCurrentProcessId()).ToPath();
	FString error;
	if (platform::WriteFileAtomic(kept, std::span<const uint8>(FirstRead), true, &error))
	{
		text.AppendFormat("; the first read's are kept in '{}'", FString::FromPath(kept));
	}
	return text;
}

// What one step's published values make, against its golden line; empty when it is the line's.
FString CheckStep (
	const CDerivedDataCache& Ddc,
	const std::vector<SDdcValueLocation>& Locations,
	const SGoldenLine& Line)
{
	std::vector<std::vector<uint8>> values;
	for (const SDdcValueLocation& location : Locations)
	{
		const std::filesystem::path path = Ddc.GetRoot() / location.File.View().ToPath();
		const std::optional<std::vector<uint8>> file = ReadFile(path);
		if (!file || location.Offset + location.StoredSize > file->size())
		{
			return FString::Format("{} cannot be read", location.File);
		}
		std::vector<uint8> stored(
			file->begin() + static_cast<ptrdiff_t>(location.Offset),
			file->begin() + static_cast<ptrdiff_t>(location.Offset + location.StoredSize));
		if (location.Codec == EChunkCodec::Zstd)
		{
			std::optional<std::vector<uint8>> raw = compression::DecompressZstd(stored, location.RawSize);
			if (!raw)
			{
				return FString::Format("{} does not inflate; {}", location.File, KeepWrongValue(path, *file));
			}
			stored = std::move(*raw);
		}
		if (stored.size() != location.RawSize || hash::HashContent(stored) != location.RawHash)
		{
			return FString::Format(
				"{}: {} bytes, not the record's {} of its hash; {}", location.File, stored.size(), location.RawSize,
				KeepWrongValue(path, *file));
		}
		values.push_back(std::move(stored));
	}
	if (values.empty())
	{
		return FString("no value published");
	}
	SCookedContainerView container;
	FString error;
	if (!ReadCookedContainer(values[0], container, error))
	{
		return FString::Format("the Header is no cooked container: {}", error);
	}
	SCookedTexture texture;
	if (!ReadCookedTexturePayload(container, texture, error))
	{
		return FString::Format("the Header is no cooked texture: {}", error);
	}
	FString problems;
	if (texture.ColorSpace != Line.Space || texture.Width != Line.Width || texture.Height != Line.Height
		|| texture.GetMipCount() != Line.MipCount)
	{
		problems.AppendFormat(
			" header {} {}x{} of {} mips, the line's {} {}x{} of {};", GetTextureColorSpaceName(texture.ColorSpace),
			texture.Width, texture.Height, texture.GetMipCount(), GetTextureColorSpaceName(Line.Space), Line.Width,
			Line.Height, Line.MipCount);
	}
	if (!std::equal(std::begin(texture.MeanColorBits), std::end(texture.MeanColorBits), std::begin(Line.MeanBits)))
	{
		problems.AppendFormat(
			" mean {:08x} {:08x} {:08x} {:08x}, the line's {:08x} {:08x} {:08x} {:08x};", texture.MeanColorBits[0],
			texture.MeanColorBits[1], texture.MeanColorBits[2], texture.MeanColorBits[3], Line.MeanBits[0],
			Line.MeanBits[1], Line.MeanBits[2], Line.MeanBits[3]);
	}
	STexturePlan plan;
	if (!PlanTextureChunks(texture.Width, texture.Height, texture.GetMipCount(), plan, &error))
	{
		return FString::Format("no plan: {}", error);
	}
	if (values.size() != plan.Chunks.size() + 1u)
	{
		return FString::Format("{} values, not the Header and {} chunks", values.size(), plan.Chunks.size());
	}
	std::vector<std::span<const uint8>> bulk;
	for (size_t i = 0u; i < plan.Chunks.size(); ++i)
	{
		if (values[i + 1u].size() != plan.Chunks[i].RawSize
			|| container.GetBulk(static_cast<uint32>(i)).RawSize != plan.Chunks[i].RawSize)
		{
			problems.AppendFormat(
				" {} is {} bytes (bulk table {}), not its footprint total {};", GetTextureChunkName(plan.Chunks[i]),
				values[i + 1u].size(), container.GetBulk(static_cast<uint32>(i)).RawSize, plan.Chunks[i].RawSize);
		}
		bulk.emplace_back(values[i + 1u]);
	}
	hash::CContentHasher hasher;
	for (uint32 mip = 0u; mip < plan.MipCount; ++mip)
	{
		std::vector<uint8> tight;
		if (!ReadTextureMipTight(plan, mip, bulk, tight))
		{
			return FString::Format("{} mip {} cannot be taken out of its chunks", problems, mip);
		}
		hasher.Update(std::span<const uint8>(tight));
	}
	const hash::SContentHash mipsHash = hasher.Finalize();
	if (mipsHash != Line.Hash)
	{
		problems.AppendFormat(" mips hash {}, the line's {};", mipsHash.ToString(), Line.Hash.ToString());
	}
	return problems;
}
}


TEST(TextureBuilderGoldenTest, EveryDemoImageBuildsThroughTheServiceToItsKernelGoldenLineInEachSpace)
{
	FRT_TEST_MEMORY_POOL();
	const auto start = std::chrono::steady_clock::now();
	const std::filesystem::path demo = paths::GetEngineDir() / "Templates" / "Demo";
	const std::optional<std::vector<uint8>> goldenBytes =
		ReadFile(paths::GetEngineDir() / "Core-Test" / "Assets" / "Golden" / "TextureKernel-Demo.txt");
	ASSERT_TRUE(goldenBytes.has_value()) << "no TextureKernel-Demo.txt (K8a's golden)";
	const FString goldenText = FString(
		FStringView(reinterpret_cast<const char*>(goldenBytes->data()), static_cast<uint32>(goldenBytes->size())))
		.Replace("\r\n", "\n");
	std::vector<SGoldenLine> golden;
	FString error;
	ASSERT_TRUE(ReadGolden(goldenText.View(), golden, error)) << error.CStr();
	if constexpr (FRT_BUILD_DEBUG)
	{
		std::erase_if(golden, [] (const SGoldenLine& Line)
		{
			return std::none_of(
				std::begin(DebugSubset), std::end(DebugSubset),
				[&] (FStringLiteral Path) { return Line.MountPath == FStringView(Path); });
		});
	}
	std::vector<FString> images;
	for (const SGoldenLine& line : golden)
	{
		if (images.empty() || images.back() != line.MountPath)
		{
			images.push_back(line.MountPath);
		}
	}
	ASSERT_EQ(images.size(), FRT_BUILD_DEBUG ? std::size(DebugSubset) : 79u)
		<< "Demo's committed images (Debug: the subset)";

	// The test's /Engine (an empty content directory and its own Config) beside Demo in place as /Project.
	SScratch temp;
	const std::filesystem::path engine = temp.Path / "Engine";
	std::error_code ec;
	std::filesystem::create_directories(engine / "Content", ec);
	std::filesystem::create_directories(engine / "Config", ec);
	const std::filesystem::path engineRules = engine / "Config" / "Assets.yml";
	ASSERT_TRUE(platform::WriteFileText(engineRules, "FormatVersion: 1\n"));
	SMountRoots roots;
	roots.EngineDir = engine;
	roots.EngineContentDir = engine / "Content";
	roots.EngineConfigDir = engine / "Config";
	roots.ProjectDir = demo;

	// Each image's main ColorSpace as its meta and Demo's rules resolve it (BuildService's ResolveSettings), then a rule per
	// image naming the two other spaces as its Variants.
	FString rules("FormatVersion: 1\nRules:\n");
	{
		const CMountTable mounts = CMountTable::Resolve(roots, nullptr);
		CRulesEngine resolver(mounts);
		resolver.LoadMountRules();
		for (const FString& image : images)
		{
			std::vector<SDiagnostic> ignored;
			const std::shared_ptr<const SScanScope> scope =
				resolver.OpenFolderScope(GetMountPathParent(image.View()), ignored);
			ASSERT_NE(scope, nullptr) << image.CStr();
			SMetaParseResult meta;
			SFileFacts facts;
			facts.Type = reflect::core_types::Get().Texture;
			if (const std::optional<std::filesystem::path> metaPath = mounts.FromMountPath(GetMetaPath(image.View())))
			{
				if (const std::optional<std::vector<uint8>> bytes = ReadFile(*metaPath))
				{
					ParseMeta(
						FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())),
						meta);
					facts.Meta = meta.State == EMetaParseState::Ok ? &meta.Meta : nullptr;
				}
			}
			const SResolvedSettings settings = resolver.ResolveFile(*scope, image.View(), facts, false).Settings;
			const std::optional<ETextureColorSpace> main =
				ParseTextureColorSpaceName(FindSettingValue(settings, "ColorSpace"));
			ASSERT_TRUE(main.has_value())
				<< image.CStr() << ": ColorSpace '" << FindSettingValue(settings, "ColorSpace").ToStdString() << "'";
			FString others;
			for (const ETextureColorSpace space :
				{ ETextureColorSpace::Srgb, ETextureColorSpace::Linear, ETextureColorSpace::Normal })
			{
				if (space != *main)
				{
					others.AppendFormat("{}{}", others.IsEmpty() ? "" : " ", GetTextureColorSpaceName(space));
				}
			}
			rules.AppendFormat(
				"  - {{ Match: \"{}\", For: Texture, Settings: {{ Variants: \"{}\" }} }}\n", image, others);
		}
	}
	ASSERT_TRUE(platform::WriteFileText(engineRules, rules.View()));

	// The reader registry over Demo in place, the service over a DDC of the test's.
	const uint32 threads = (std::min)(16u, (std::max)(2u, std::thread::hardware_concurrency()));
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = threads, .Name = "FRT TextureBuilderGoldenTest" });
	SAssetRegistryDesc registryDesc;
	registryDesc.Mounts = std::make_shared<const CMountTable>(CMountTable::Resolve(roots, nullptr));
	registryDesc.Pool = &pool;
	registryDesc.bLoadSnapshots = false;
	CAssetRegistry registry(std::move(registryDesc));
	struct SShutDownOnExit
	{
		CAssetRegistry& Registry;
		~SShutDownOnExit () { Registry.ShutDown(); }
	} shutDownOnExit { registry };
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(120.0));
	ASSERT_TRUE(test::WaitUntil([&]
	{
		pool.PumpCompletions();
		registry.Pump();
		return registry.IsIdle();
	}, std::chrono::seconds(120)));

	CDerivedDataCache ddc;
	ASSERT_TRUE(ddc.Open(temp.Path / "DDC", &error)) << error.CStr();
	CDdcChunkSource chunks(ddc.GetRoot());
	CAssetHeap heap;
	SBuildServiceDesc serviceDesc;
	serviceDesc.Ddc = &ddc;
	serviceDesc.Registry = &registry;
	serviceDesc.Pool = &pool;
	serviceDesc.ChunkSource = &chunks;
	serviceDesc.Heap = &heap;
	serviceDesc.Target = ETarget::Win64_D3D12;
	std::unique_ptr<CBuildService> service = CreateBuildService(serviceDesc, &error);
	ASSERT_NE(service, nullptr) << error.CStr();

	// Every line's step: the image (its main space) or its variant.
	struct SStep
	{
		const SGoldenLine* Line = nullptr;
		SAssetId64 Id;
	};
	std::vector<SStep> steps;
	const CRegistryView& view = registry.Live();
	for (const SGoldenLine& line : golden)
	{
		const std::optional<SRecordId> record = view.FindByPath(line.MountPath.View());
		SAssetData data;
		ASSERT_TRUE(record && view.GetRecord(*record, data)) << line.MountPath.CStr() << " has no record";
		SAssetId id { data.Id.Guid, 0u };
		const SAssetId64 main = MakeAssetId64(id);
		id.SubId = MakeSubId(TextureVariantLabel(line.Space));
		const SAssetId64 variant = MakeAssetId64(id);
		steps.push_back(SStep { &line, view.Find(variant).has_value() ? variant : main });
	}
	const auto building = [&] ()
	{
		bool bAny = false;
		for (const SStep& step : steps)
		{
			bAny = service->Ensure(step.Id, EBuildPriority::Escalated) == EEnsureResult::Building || bAny;
		}
		return bAny;
	};
	(void)building();
	ASSERT_TRUE(service->PumpUntil([&] { return !building(); }, 600.0)) << "the builds did not end within 600 s";
	const double buildSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

	// Each step's values against its line, read back in parallel.
	std::vector<FString> results(steps.size());
	std::vector<std::vector<SDdcValueLocation>> locations(steps.size());
	for (size_t i = 0u; i < steps.size(); ++i)
	{
		const SStep& step = steps[i];
		FString failure;
		if (service->Ensure(step.Id, EBuildPriority::Escalated) != EEnsureResult::Ready)
		{
			(void)service->GetFailure(step.Id, failure);
			results[i] = FString::Format("not built: {}", failure);
			continue;
		}
		locations[i] = service->GetLocations(step.Id).value_or(std::vector<SDdcValueLocation> {});
	}
	RunInParallel(steps.size(), threads, [&] (size_t Index)
	{
		if (results[Index].IsEmpty())
		{
			results[Index] = CheckStep(ddc, locations[Index], *steps[Index].Line);
		}
	});
	uint32 checked = 0u;
	for (size_t i = 0u; i < steps.size(); ++i)
	{
		const SGoldenLine& line = *steps[i].Line;
		EXPECT_TRUE(results[i].IsEmpty())
			<< line.MountPath.CStr() << " " << GetTextureColorSpaceName(line.Space).ToStdString() << ":"
			<< results[i].CStr();
		checked += results[i].IsEmpty() ? 1u : 0u;
	}
	// Each step built once, or found its output in the DDC: two committed images with the same bytes key alike (§7.4, no
	// path in a key), so the second one's three steps are hits.
	const SBuildServiceCounters counters = service->GetCounters();
	EXPECT_EQ(counters.Builds + counters.DdcHits, steps.size()) << "each line's step built once or a DDC hit";
	EXPECT_EQ(counters.Failed, 0u);
	const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	std::printf(
		"[ golden   ] %u of %u lines (%u images) built through the service and matched (%u built, %u DDC hits); %.2f s (builds "
		"%.2f s)\n",
		checked, static_cast<uint32>(steps.size()), static_cast<uint32>(images.size()),
		static_cast<uint32>(counters.Builds), static_cast<uint32>(counters.DdcHits), seconds, buildSeconds);
	service.reset();
	ddc.Close();
}

#else

TEST(TextureBuilderGoldenTest, EveryDemoImageBuildsThroughTheServiceToItsKernelGoldenLineInEachSpace)
{
	GTEST_SKIP() << "the Texture builder and the build service are dev tools: Release builds no asset";
}

#endif
