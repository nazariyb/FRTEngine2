// What Analyze costs per file kind (E3, design §5.11's cold-scan budget is F3's: 10k files incl. Analyze in 3 s on 16
// threads, so about 4.8 ms of one thread per file at most). Measured on one thread over copies of the Demo template's
// files with the OS cache warm (a cold cache adds the disk's latency, which F3 measures after a reboot); "cold" means
// nothing of the registry is reused - every file is read and parsed again. Each kind is the best of three passes
// (the machine is shared), judged as ../BenchmarkBudget.h says: the 4.8 ms per file that §5.11's cold scan leaves
// under FRT_PERF_STRICT=1, twice that as the regression guard of a whole Core-Test run (Sponza measured 3.7-8.3 ms in
// single passes there, 1.9 ms alone). The material kinds read committed bytes from literals (BASE's, 0b338aa), not Demo's
// files, so their figures stay comparable with main's across the content migrations (M7, piece L7), and so do the two input
// kinds (K5, K6: the bytes Demo's map and an action of it had in version 1's line formats, FlyInputFiles.h); kinds are only
// appended, so no index moves: K7 a v3 legacy material, K8 the same material's `.frt` document (§5.11's "Analyze of a
// typical file" target reads K4, K7 and K8); M9c's piece X appends K9, a 64x64 PSD, and K10, a 64x64 `.kra`, both written by
// DccFixtures (their figures are new in M9c, judged relative from M10 on; the §7.1 target of about 5 ms is reported); M9c's
// piece M appends K11, a `.blend` of Blender 5.3's 17-byte header and 4 KiB of blocks, analyzed with Blender unavailable
// ([Tools] BlenderExe naming a missing file, as verify's forced-missing step does): the header read, the tool's status and
// IMP010, what every `.blend` of a machine without Blender costs.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <system_error>
#include <vector>

#include "../BenchmarkBudget.h"
#include "../DccFixtures.h"
#include "../../Input/FlyInputFiles.h"
#include "ImporterTestUtils.h"

#include "Assets/Tools/ExternalTools.h"
#include "BuildConfig.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::importers;


namespace
{
struct SKind
{
	FStringLiteral Name;
	FStringLiteral Source;   // below Templates/Demo/Content; empty: the file is Literal
	FStringLiteral Extension;
	uint32 Copies;
	FStringLiteral Literal = {};
	std::vector<uint8> (*Make)() = nullptr;   // M9c: the file's bytes, written by test code (DccFixtures)
};


// BASE's bytes of Models/Duck/Duck_mat0.frtmat.yml (v2) and Models/Sponza/Sponza_mat12.frtmat.yml (v3), and Duck_mat0 as the
// canonical `.frt` the content migrations make of it.
constexpr FStringLiteral DuckMat0V2 =
	"version: 2\n"
	"name: blinn3-fx\n"
	"\n"
	"shaders:\n"
	"  vertex: VertexShader\n"
	"  pixel: PixelShader\n"
	"\n"
	"albedo:\n"
	"  texture: DuckCM.png\n"
	"\n"
	"roughness: 0.9\n";
constexpr FStringLiteral SponzaMat12V3 =
	"version: 3\n"
	"name: Sponza_mat12\n"
	"shaders:\n"
	"  vertex: VertexShader\n"
	"  pixel: PixelShader\n"
	"albedo:\n"
	"  color: {r: 0.588, g: 0.588, b: 0.588, a: 1}\n"
	"  texture: white.png\n"
	"metallic: 0\n"
	"roughness: 1\n"
	"emissive:\n"
	"  color: {r: 0, g: 0, b: 0, a: 1}\n"
	"  intensity: 0\n"
	"  texture: \"\"\n"
	"metallicRoughnessTexture: \"\"\n"
	"normal:\n"
	"  texture: \"\"\n"
	"  scale: 1\n"
	"occlusion:\n"
	"  texture: \"\"\n"
	"  strength: 1\n"
	"alpha:\n"
	"  mode: opaque\n"
	"  cutoff: 0.5\n"
	"doubleSided: false\n"
	"specular:\n"
	"  factor: 1\n"
	"  ior: 1.5\n"
	"  transmission: 0\n"
	"depth:\n"
	"  enable: true\n"
	"  write: true\n"
	"  func: less\n"
	"cull: none\n"
	"blend:\n"
	"  enable: false\n";
constexpr FStringLiteral DuckMat0Document =
	"$type: frt.Material\n"
	"$version: 4\n"
	"albedo:\n"
	"  texture: { $asset: 66d6cc786ffc48999852aeab007e9eee, path: /Project/Models/Duck/DuckCM.png }\n"
	"roughness: 0.9\n";

// M9c (piece X): a 64x64 RGBA PSD with merged transparency, RLE, as Photoshop writes one; and a 64x64 `.kra` whose merged PNG
// is deflated (the bounded inflate's path).
std::vector<uint8> MakeBenchmarkPsd ()
{
	test::SPsdSpec spec;
	spec.Channels = 4u;
	spec.LayerCount = -1;
	return test::MakePsd(spec);
}

std::vector<uint8> MakeBenchmarkKra ()
{
	return test::MakeKra(test::MakePng(64u, 64u, test::MakeNoiseRgba(64u, 64u, 1u)), test::EZipEncoding::FixedHuffman);
}

// M9c (piece M): a .blend's 17-byte header (Blender 5.3) and 4 KiB of blocks after it, which Analyze never reads past the header.
std::vector<uint8> MakeBenchmarkBlend ()
{
	std::vector<uint8> bytes { 'B', 'L', 'E', 'N', 'D', 'E', 'R', '1', '7', '-', '0', '1', 'v', '0', '5', '0', '3' };
	for (uint32 i = 0u; i < 4096u; ++i)
	{
		bytes.push_back(static_cast<uint8>(i * 31u));
	}
	return bytes;
}

constexpr SKind Kinds[] = {
	{ "Texture .png (512x512 RGBA)", "Models/Cube/Cube_BaseColor.png", ".png", 200u },
	{ "Texture .jpg (1024x1024)", "Models/Sponza/8773302468495022225.jpg", ".jpg", 200u },
	{ "Model.Gltf (Duck)", "Models/Duck/Duck.gltf", ".gltf", 100u },
	{ "Model.Gltf (Sponza, 95 objects)", "Models/Sponza/Sponza.gltf", ".gltf", 20u },
	{ "Material.Legacy v2", {}, ".frtmat.yml", 200u, DuckMat0V2 },
	{ "Input.Legacy map", {}, ".frtinputmap", 200u, test::flyinput::Map.Text },
	{ "Input.Legacy action", {}, ".frtinputaction", 200u, test::flyinput::Actions[1].Text },
	{ "Material.Legacy v3", {}, ".frtmat.yml", 200u, SponzaMat12V3 },
	{ "Document frt.Material", {}, ".frt", 200u, DuckMat0Document },
	{ "Texture.Psd (64x64 RGBA RLE)", {}, ".psd", 200u, {}, &MakeBenchmarkPsd },
	{ "Texture.Krita (.kra, 64x64)", {}, ".kra", 200u, {}, &MakeBenchmarkKra },
	{ "Model.Blender (.blend header, Blender unavailable)", {}, ".blend", 200u, {}, &MakeBenchmarkBlend },
};

// §5.11's cold scan per file of one thread (see above); the guard is twice it in either optimized build.
constexpr double CeilingMicroseconds = 4800.0;
constexpr bench::SBudget PerFileBudget {
	CeilingMicroseconds, -1.0, 2.0 * CeilingMicroseconds, 2.0 * CeilingMicroseconds
};
constexpr uint32 Passes = FRT_BUILD_DEBUG ? 1u : 3u;   // Debug prints only
}


TEST(AnalyzeBenchmarkTest, ColdAnalyzeCostPerFileKind)
{
	const CImporterTree tree("Benchmark");
	const std::filesystem::path demo = paths::GetEngineDir() / "Templates" / "Demo" / "Content";
	std::error_code ec;
	const CMountTable mounts = [&]
	{
		for (uint32 k = 0u; k < std::size(Kinds); ++k)
		{
			const std::filesystem::path folder = tree.File(FString::Format("K{}", k));
			std::filesystem::create_directories(folder, ec);
			const std::vector<uint8> made = Kinds[k].Make != nullptr ? Kinds[k].Make() : std::vector<uint8> {};
			for (uint32 i = 0u; i < Kinds[k].Copies; ++i)
			{
				const std::filesystem::path file = folder / FString::Format("f{}{}", i, Kinds[k].Extension).ToPath();
				if (Kinds[k].Make != nullptr)
				{
					WriteBytes(file, made);
				}
				else if (Kinds[k].Source.IsEmpty())
				{
					WriteText(file, Kinds[k].Literal);
				}
				else
				{
					std::filesystem::copy_file(
						demo / Kinds[k].Source.ToPath(), file, std::filesystem::copy_options::overwrite_existing, ec);
				}
			}
		}
		return tree.Resolve();
	}();
	const SMount& project = *mounts.Find("Project");
	// K11's Blender unavailable for the run: [Tools] BlenderExe names a file that does not exist (decision 15's explicit-wins
	// rule), and the defaults come back after.
	SToolSettings missingBlender;
	missingBlender.BlenderExe = FString::FromPath(tree.File("NoBlender/blender.exe"));
	CExternalTools::Get().Reconfigure(missingBlender);
	struct SRestoreTools
	{
		~SRestoreTools ()
		{
#if FRT_WITH_DEV_TOOLS
			CExternalTools::Get().ResetForTest();
#else
			CExternalTools::Get().Reconfigure(SToolSettings {});
#endif
		}
	} const restoreTools;
	ASSERT_FALSE(CExternalTools::Get().GetStatus("Blender").bAvailable);

	for (uint32 k = 0u; k < std::size(Kinds); ++k)
	{
		const SKind& kind = Kinds[k];
		const SEffectiveFileSettings settings =
			MakeSettings(FindImporterForFile(FString::Format("x{}", kind.Extension)));
		std::vector<SAnalyzeInput> inputs;
		for (uint32 i = 0u; i < kind.Copies; ++i)
		{
			inputs.push_back(*SAnalyzeInput::FromMount(
				project, CImporterTree::MountPath(FString::Format("K{}/f{}{}", k, i, kind.Extension))));
		}

		SAnalyzeResult result;
		double best = 1e30;
		for (uint32 pass = 0u; pass < Passes; ++pass)
		{
			uint32 analyzed = 0u;
			const auto start = std::chrono::steady_clock::now();
			for (const SAnalyzeInput& input : inputs)
			{
				analyzed += AnalyzeFile(input, settings, result) ? 1u : 0u;
			}
			best = std::min(
				best,
				std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count()
					/ kind.Copies);
			EXPECT_EQ(analyzed, kind.Copies) << kind.Name.GetData() << DescribeDiagnostics(result).CStr();
		}
		const FString name = FString::Format("AnalyzeUs.K{}", k);
		const FString note =
			FString::Format("({}, over {} files, best of {} passes)", FStringView(kind.Name), kind.Copies, Passes);
		bench::CheckBudget("[importers]", name.CStr(), best, PerFileBudget, "us/file", note.CStr());
	}
}
