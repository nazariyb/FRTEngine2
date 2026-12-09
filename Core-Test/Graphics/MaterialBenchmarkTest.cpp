// The material benchmark (AssetManager-Design §8.11, §14.1; M7 decisions 5, 41, 44; M9a decision 35; pieces R7a, R9b):
// 100 `.frt` materials with two texture references each (two 1x1 PNGs every material shares) and their metas, about 200
// files under a non-ASCII scratch project with a DDC of its own, loaded through the material façade as BuildWorld loads
// them - one loading phase,
// 100 LoadOrCreateMaterial calls, the phase's end - by a new stage per pass over the warm BuildState and DDC. One warm-up
// pass (the first builds every material, cold), then the median of 5 passes (each material's values checked: since M9a its
// two textures are its payload's ids). Figures: LoadMs (the phase, calls included), MainThreadUsPerMaterial (the calls
// alone, per material) and FinalizeUsPerMaterial (the material asset type's Finalize, each value decoded first, timed over
// all 100 into payloads of their own: one warm-up round, then the median of 5 such rounds, each over freshly decoded blocks,
// its payloads unloaded after). Every pass and round checks every material's values against its
// document (a pass that loads wrong values fails whatever it costs). Guards in Development only (decision 41: a warm DDC
// is the dev hosts' path; the guards are the orchestrator's, decision 44, derived on the stage-2 tip below); Release
// skips it, Debug runs a fifth of the set and judges nothing (FixtureSize). Not in the nightly registry filter.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <vector>

#include "Assets/BenchmarkBudget.h"
#include "Graphics/MaterialStageWorld.h"

#include "Graphics/Render/Material.h"

#if FRT_WITH_DEV_TOOLS
#include "Assets/Catalog/Catalog.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Types/MaterialType.h"
#include "Hash/Compression.h"
#include "Platform/FileSystem.h"
#include "Reflect/TypeRegistry.h"
#endif

using namespace frt;
using namespace frt::graphics;


#if FRT_WITH_DEV_TOOLS
namespace
{
using test::material_stage::CMaterialStage;
using test::material_stage::IdOf;
using test::material_stage::MaterialDocument;
using test::material_stage::TinyPng;
using test::material_stage::WriteAsset;

constexpr const char* Prefix = "[material]";
constexpr FStringLiteral GuidAlbedo = "e4f6a8b0c2d4e6f8a0b2c4d6e8f0a201";
constexpr FStringLiteral GuidNormal = "e4f6a8b0c2d4e6f8a0b2c4d6e8f0a202";

FString MaterialGuid (uint32 Index)
{
	return FString::Format("e4f6a8b0c2d4e6f8a0b2c4d6e8f1{:04x}", Index);
}

FString MaterialName (uint32 Index)
{
	return FString::Format("Матеріали/Матеріал {:03}.frt", Index);
}

float RoughnessOf (uint32 Index)
{
	return static_cast<float>(Index % 97u + 1u) / 128.0f;
}

double Median (std::vector<double> Values)
{
	std::sort(Values.begin(), Values.end());
	return Values[Values.size() / 2u];
}

struct SPass
{
	double LoadMs = 0.0;
	double MainThreadUs = 0.0;
	uint32 Mismatches = 0u;
};

// One pass: a new stage over the warm BuildState and DDC, the phase, the calls, the phase's end; every value checked.
SPass RunPass (CMaterialStage& World, uint32 Count)
{
	SPass pass;
	const FString error = World.Start();
	EXPECT_TRUE(error.IsEmpty()) << error.CStr();
	if (!error.IsEmpty())
	{
		pass.Mismatches = Count;
		return pass;
	}
	std::vector<assets::TAssetPtr<SMaterial>> materials;
	materials.reserve(Count);
	const auto start = std::chrono::steady_clock::now();
	{
		assets::SLoadingPhaseScope phase = World.Manager().BeginLoadingPhase("BuildWorld");
		for (uint32 i = 0u; i < Count; ++i)
		{
			const auto call = std::chrono::steady_clock::now();
			materials.push_back(World.Library.LoadOrCreateMaterial(World.Content(MaterialName(i).View()), SMaterial {}));
			pass.MainThreadUs += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - call).count();
		}
		EXPECT_TRUE(phase.End(120.0));
	}
	pass.LoadMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	for (uint32 i = 0u; i < Count; ++i)
	{
		// M8 decision 11, M9a decision 4: a decided texture is the payload's canonical id; the base colour flag says the albedo
		// texture resolves.
		if (!materials[i].IsReady())
		{
			++pass.Mismatches;
			continue;
		}
		const SMaterial& material = *materials[i];
		pass.Mismatches += material.Roughness != RoughnessOf(i) || material.BaseColorTexture.Id != IdOf(GuidAlbedo)
			|| material.NormalTexture.Id != IdOf(GuidNormal) || !material.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture) ? 1u : 0u;
	}
	materials.clear();
	World.Stop();
	return pass;
}

// A material's built chunks as the DDC stores them, decompressed: what each Finalize round decodes afresh.
struct SBuiltMaterial
{
	assets::SAssetId64 Id;
	std::vector<std::vector<uint8>> Chunks;
};

// Every material ensured built and its chunks read from the DDC once, so the rounds repeat only decoding and Finalize.
std::vector<SBuiltMaterial> ReadBuiltMaterials (CMaterialStage& World, uint32 Count)
{
	assets::CBuildService& builds = *World.Stage->GetBuildService();
	std::vector<SBuiltMaterial> materials(Count);
	for (uint32 i = 0u; i < Count; ++i)
	{
		SBuiltMaterial& material = materials[i];
		material.Id = IdOf(MaterialGuid(i).View());
		EXPECT_EQ(builds.EnsureNow(material.Id, assets::EBuildPriority::Escalated, assets::EBuildCheck::None, 60.0), assets::EEnsureResult::Ready);
		const std::optional<std::vector<assets::SDdcValueLocation>> locations = builds.GetLocations(material.Id);
		for (const assets::SDdcValueLocation& location : locations.value_or(std::vector<assets::SDdcValueLocation> {}))
		{
			const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(builds.GetDdc().GetRoot() / location.File.ToPath());
			std::vector<uint8>& raw = material.Chunks.emplace_back();
			if (bytes && bytes->size() >= location.Offset + location.StoredSize)
			{
				const std::span<const uint8> stored(bytes->data() + location.Offset, location.StoredSize);
				raw = location.Codec == assets::EChunkCodec::Zstd ? compression::DecompressZstd(stored, location.RawSize).value_or(std::vector<uint8> {})
					: std::vector<uint8>(stored.begin(), stored.end());
			}
		}
	}
	return materials;
}

// One round: every material decoded from fresh heap blocks, then the material asset type's Finalize timed over all of
// them, each into a payload of its own, every payload's values checked, then every payload unloaded: microseconds per
// material.
double FinalizeRound (CMaterialStage& World, const std::vector<SBuiltMaterial>& Materials)
{
	assets::CAssetHeap& heap = assets::CAssetHeap::Get();
	const assets::SAssetHeapTag tag { assets::EAssetHeapClass::Test, static_cast<uint16>(assets::EAssetTypeIndex::Material), 0u };
	const assets::IAssetType& type = assets::GetMaterialAssetType();
	const uint32 count = static_cast<uint32>(Materials.size());
	std::vector<assets::SDecodeOutput> decoded(count);
	for (uint32 i = 0u; i < count; ++i)
	{
		std::vector<assets::SAssetHeapBlock> chunks;
		for (const std::vector<uint8>& raw : Materials[i].Chunks)
		{
			assets::SAssetHeapBlock block = heap.Allocate(std::max<size_t>(raw.size(), 1u), 16u, tag);
			std::memcpy(block.GetData(), raw.data(), raw.size());
			chunks.push_back(std::move(block));
		}
		assets::SDecodeInput in;
		in.Id = Materials[i].Id;
		in.AssetType = assets::EAssetTypeIndex::Material;
		in.Type = reflect::core_types::Get().Material;
		in.Chunks = chunks;
		in.Heap = &heap;
		in.Tag = tag;
		EXPECT_EQ(type.Decode(in, decoded[i]), assets::EDecodeResult::Ok) << decoded[i].ErrorText.CStr();
	}
	std::vector<void*> payloads(count, nullptr);
	const auto start = std::chrono::steady_clock::now();
	for (uint32 i = 0u; i < count; ++i)
	{
		assets::SFinalizeContext context;
		context.Id = Materials[i].Id;
		context.AssetType = assets::EAssetTypeIndex::Material;
		context.Type = reflect::core_types::Get().Material;
		context.Manager = const_cast<assets::ICatalog*>(&World.Assets().GetCatalog());
		context.ResolveIdFn = [] (void* Catalog, const assets::SAssetId& Authored) -> assets::SAssetId64
		{
			return Authored.Guid.IsValid() ? static_cast<const assets::ICatalog*>(Catalog)->ResolveAlias(assets::MakeAssetId64(Authored)) : assets::SAssetId64 {};
		};
		EXPECT_EQ(type.Finalize(context, std::move(decoded[i]), payloads[i]), assets::EFinalizeResult::Done);
	}
	const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / count;
	for (uint32 i = 0u; i < count; ++i)
	{
		const auto* const material = static_cast<const SMaterial*>(payloads[i]);
		EXPECT_TRUE(material != nullptr && material->Roughness == RoughnessOf(i)) << MaterialName(i).CStr();
		assets::SUnloadContext unload;
		unload.Id = Materials[i].Id;
		unload.AssetType = assets::EAssetTypeIndex::Material;
		unload.Type = reflect::core_types::Get().Material;
		type.Unload(payloads[i], unload);
	}
	return us;
}

struct SFinalizeRounds
{
	double WarmUpUs = 0.0;
	std::vector<double> Us;
};

// FinalizeUsPerMaterial as decision 41 takes every figure: one warm-up round, then the median of 5 rounds, so one stall
// in a round's 30-70 us window (100 calls at 0.3-0.7 us; a preemption beside other builds) moves no judged value. The
// passes before do not warm this path (they finalize through the stage's manager): without its own warm-up the first round
// read 0.47-0.55 us against 0.31-0.43 us for the other four (M7). One stage serves the rounds; each round unloads its
// payloads before the next.
SFinalizeRounds MeasureFinalize (CMaterialStage& World, uint32 Count)
{
	SFinalizeRounds rounds;
	const FString error = World.Start(CMaterialStage::SOptions { .bAttach = false });
	EXPECT_TRUE(error.IsEmpty()) << error.CStr();
	if (!error.IsEmpty())
	{
		return rounds;
	}
	const std::vector<SBuiltMaterial> materials = ReadBuiltMaterials(World, Count);
	rounds.WarmUpUs = FinalizeRound(World, materials);
	for (uint32 i = 0u; i < 5u; ++i)
	{
		rounds.Us.push_back(FinalizeRound(World, materials));
	}
	World.Stop();
	return rounds;
}
}


TEST(MaterialBenchmarkTest, HundredMaterialsLoadThroughTheFacadeFromAWarmDdc)
{
	FRT_TEST_MEMORY_POOL();
	const uint32 count = assets::bench::FixtureSize(100u);
	CMaterialStage world("Матеріали 材料 100");
	ASSERT_TRUE(WriteAsset(world.Content(FStringView("Текстури/Альбедо.png")), std::span<const uint8>(TinyPng), GuidAlbedo));
	ASSERT_TRUE(WriteAsset(world.Content(FStringView("Текстури/Нормаль.png")), std::span<const uint8>(TinyPng), GuidNormal));
	for (uint32 i = 0u; i < count; ++i)
	{
		const FString body = FString::Format("albedo: {{ texture: {{ $asset: {}, path: \"/Project/Текстури/Альбедо.png\" }} }}\n"
			"roughness: {}\nnormal: {{ texture: {{ $asset: {}, path: \"/Project/Текстури/Нормаль.png\" }} }}\n", FStringView(GuidAlbedo),
			RoughnessOf(i), FStringView(GuidNormal));
		ASSERT_TRUE(WriteAsset(world.Content(MaterialName(i).View()), MaterialDocument(body.View()).View(), MaterialGuid(i).View()));
	}

	const SPass warmUp = RunPass(world, count);
	EXPECT_EQ(warmUp.Mismatches, 0u) << "the warm-up pass (the cold build)";
	std::vector<double> loadMs;
	std::vector<double> mainUs;
	for (uint32 i = 0u; i < 5u; ++i)
	{
		const SPass pass = RunPass(world, count);
		EXPECT_EQ(pass.Mismatches, 0u) << "pass " << i;
		loadMs.push_back(pass.LoadMs);
		mainUs.push_back(pass.MainThreadUs / count);
	}
	const SFinalizeRounds finalize = MeasureFinalize(world, count);
	ASSERT_EQ(finalize.Us.size(), 5u) << "the Finalize rounds' stage did not start";

	// Guards (Development only), decision 44, re-derived at the M7 merge on 96bb1ce (9950X3D), with Finalize as the median
	// of 5 rounds (M7 review, finding F8): at least the largest of twice the largest reading alone, twice the median
	// whole-suite reading and 1.25x the largest whole-suite reading. Alone (ten runs, CCD0, high priority): LoadMs
	// 3.87-4.65 ms, MainThreadUsPerMaterial 28.0-35.5 us, FinalizeUsPerMaterial 0.327-0.495 us. Inside the whole
	// Development Core-Test (the merge's two full verifies and its nightly): 4.54, 5.21 and 4.55 ms; 32.6, 28.0 and 28.3
	// us; 0.465, 0.467 and 0.471 us. So 9.3 ms, 71.0 us and 0.99 us, rounded up to 10 ms, 80 us and 1.5 us (the last for
	// the timer's 0.1 us steps and pieces' runs beside builds). Re-derived at the M9a merge (decision 59) from the runs on
	// ae450903 on 2026-12-09 (m8_guards.ps1, the same method; the ASUS ITERHPGen crash loop active): alone 3.60-4.58 ms,
	// 26.0-36.5 us, 0.326-0.670 us; whole-suite 4.86-5.27 ms, 34.2-35.2 us, 0.462-0.799 us. So 9.9 ms, 72.9 us and
	// 1.34 us: the three guards hold unchanged. No design target: §5.11 has no material row.
	const bool bJudge = assets::bench::IsPerfJudged();
	assets::bench::CheckBudget(Prefix, "LoadMs", Median(loadMs), assets::bench::SBudget { .Development = 10.0 }, "ms",
		"one loading phase of the façade's calls, a new stage over the warm DDC", bJudge);
	assets::bench::CheckBudget(Prefix, "MainThreadUsPerMaterial", Median(mainUs), assets::bench::SBudget { .Development = 80.0 }, "us",
		"LoadOrCreateMaterial on the main thread, per material", bJudge);
	assets::bench::CheckBudget(Prefix, "FinalizeUsPerMaterial", Median(finalize.Us), assets::bench::SBudget { .Development = 1.5 }, "us",
		"the material type's Finalize, per material", bJudge);
	std::printf("%s %u materials, warm-up %.1f ms; passes (ms):", Prefix, count, warmUp.LoadMs);
	for (const double ms : loadMs)
	{
		std::printf(" %.2f", ms);
	}
	std::printf("; Finalize (us per material) warm-up %.3f, rounds:", finalize.WarmUpUs);
	for (const double us : finalize.Us)
	{
		std::printf(" %.3f", us);
	}
	std::printf("\n");
}
#else
TEST(MaterialBenchmarkTest, HundredMaterialsLoadThroughTheFacadeFromAWarmDdc)
{
	GTEST_SKIP() << "a warm DDC is the dev hosts' path: the registry and the build service are dev tools (Release reads a loose cook)";
}
#endif
