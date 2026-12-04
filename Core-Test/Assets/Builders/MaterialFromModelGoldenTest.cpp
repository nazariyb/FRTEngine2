// A model's imported materials are today's (AssetManager-Design §7.11, §14.1, §14.3; M9a decisions 10, 15, 17, 19, 61;
// pieces B9 and K9b). Invariant: every `material:` sub-asset of every Demo glTF - each Assimp material, the appended default
// included - built through the real CBuildService (the Model.Gltf importer's Translate step, then B9's Material builder) from
// the checkout's Templates/Demo read in place and read-only into a DDC of the test's own, decodes to the fields today's
// runtime import gave that material (SRenderModel::LoadFromFile's default from ImportMaterial(N), until R9b deletes it),
// compared field by field (DiffMaterialFields over SMaterialFields, the migrations' record) with every texture written as
// the mount path of its file: the built material's textures as their records' files (CMaterialMigrationCompare's
// ReadMaterialData), today's strings resolved against the model's folder (CompareTextures) - "today's string semantics".
// Every leaf is decided (the present mask is MaterialAllLeavesMask, §14.1). And today's default is the golden's: its
// recorder text hashes to MeshKernel-Demo.txt's `default <hash>` for that model and index (K9a's frozen record), so the
// material compared with is the one the golden recorded. Sponza's 25 imported materials differ from one another, so a wrong
// Assimp order (decision 10) fails here.
// Development and Debug (the builders and the recorder are dev tools; Release skips). Joins REGISTRY_GATE_TESTS in K9's merge.
#include <gtest/gtest.h>

#include <chrono>
#include <cstdio>
#include <optional>
#include <thread>
#include <vector>

#include "Assets/Builders/ModelBuildTestSupport.h"

#include "Assets/Meta/MaterialMigrationCompare.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Types/CookedContainer.h"
#include "Graphics/Model.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialApply.h"
#include "Graphics/Render/MaterialData.h"
#include "Graphics/Render/MaterialFields.h"
#include "Graphics/Render/MaterialLibrary.h"
#include "Graphics/Render/MaterialUseRecorder.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::models;


#if FRT_WITH_DEV_TOOLS
namespace
{
// A built material's Header decoded as the material type decodes it: its mask and its data (texture ids as the model's own
// for a zero GUID).
struct SDecodedMaterial
{
	uint64 Mask = 0u;
	graphics::SMaterialData Data;
	bool bRead = false;
};

SDecodedMaterial Decode (const std::vector<uint8>& Header, const SGuid& Self)
{
	SDecodedMaterial out;
	SCookedDataView view;
	FString error;
	if (!ReadCookedDataChunk(Header, view, &error) || view.Header.TypeId != GetCookedTypeId("frt.Material") || view.Payload.size() < 8u)
	{
		ADD_FAILURE() << "not a cooked frt.Material: " << error.CStr();
		return out;
	}
	out.Mask = ReadCookedLe(view.Payload, 0u, 8u);
	std::vector<SAssetId64> ids;
	for (uint32 i = 0u; i < view.ImportCount; ++i)
	{
		const SCookedImport import = view.GetImport(i);
		ids.push_back(MakeAssetId64(SAssetId { import.Guid.IsValid() ? import.Guid : Self, import.SubId }));
	}
	const std::span<const uint8> stream = view.Payload.subspan(8u);
	const reflect::TypeId type = reflect::CTypeRegistry::Get().Find("frt.Material").Type;
	out.bRead = reflect::ReadCooked(type, stream, &out.Data, ids) == stream.size();
	EXPECT_TRUE(out.bRead) << "the stream does not read whole";
	return out;
}
}
#endif


TEST(MaterialFromModelGoldenTest, EveryDemoModelsImportedMaterialsAreTodaysFieldForField)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Material builder and the build service are dev tools: Release builds no asset";
#else
	FRT_TEST_MEMORY_POOL();   // SRenderModel and SMaterial hold TArrays
	const auto start = std::chrono::steady_clock::now();
	const std::vector<SKernelGoldenLine> golden = ReadKernelGoldenModels();
	ASSERT_FALSE(golden.empty()) << "no MeshKernel-Demo.txt";

	CDemoInPlace demo("Матеріал 材质", (std::max)(2u, std::thread::hardware_concurrency()));
	ASSERT_TRUE(demo.bReady) << "Demo's registry in place";
	CBuildService* const service = demo.MakeService("materials");
	ASSERT_NE(service, nullptr);
	SMigrateContext context;
	context.Mounts = demo.Mounts.get();
	context.Registry = demo.Registry.get();
	const CMaterialMigrationCompare compare(context);

	uint32 checked = 0u;
	uint32 models = 0u;
	std::vector<uint64> sponzaHashes;
	for (const SKernelGoldenLine& line : golden)
	{
		if (line.bMaterial)
		{
			continue;
		}
		++models;
		SCOPED_TRACE(line.Model.CStr());
		const std::optional<std::filesystem::path> file = demo.Mounts->FromMountPath(line.Model);
		ASSERT_TRUE(file.has_value());
		FString error;
		const std::optional<std::vector<uint8>> json = platform::ReadFileBytes(*file);
		ASSERT_TRUE(json.has_value());
		const TGltfDataPtr document = ParseGltfJson(*json, &error);
		ASSERT_NE(document, nullptr) << error.CStr();
		const std::vector<uint32> order = GltfAssimpMaterialOrder(*document);
		const std::optional<SAssetId64> record = demo.Find(line.Model);
		ASSERT_TRUE(record.has_value());
		SAssetData data;
		ASSERT_TRUE(demo.Registry->Live().GetRecord(*demo.Registry->Live().Find(*record), data));

		// Today's import of the same file (a detached library: each material is a transient of ImportMaterial(N)'s default).
		graphics::CMaterialLibrary library;
		const graphics::SRenderModel today = graphics::SRenderModel::LoadFromFile(*file, {}, library);
		ASSERT_EQ(today.Materials.Count(), order.size() + 1u) << "Assimp's materials and its appended default";

		for (uint32 n = 0u; n < today.Materials.Count(); ++n)
		{
			const FString label = GltfMaterialLabelOfAssimpIndex(*document, order, n);
			SCOPED_TRACE(FString::Format("material {} ({})", n, label).CStr());
			ASSERT_FALSE(label.IsEmpty());
			const graphics::SMaterial& material = *today.Materials[n];

			// Today's default is the one the golden recorded.
			const auto goldenLine = std::find_if(golden.begin(), golden.end(), [&] (const SKernelGoldenLine& Other)
			{
				return Other.bMaterial && Other.Model == line.Model && Other.MaterialIndex == n;
			});
			ASSERT_NE(goldenLine, golden.end()) << "the golden has no line for this material";
			const uint64 hash = hash::Xxh3_64(graphics::FormatMaterialDefault(material).View());
			EXPECT_EQ(hash, goldenLine->DefaultHash) << "today's default is not the one MeshKernel-Demo.txt recorded";
			if (line.Model.View().EndsWith("Sponza.gltf"))
			{
				sponzaHashes.push_back(hash);
			}

			// The built sub-asset, decoded, against today's fields, textures as mount paths on both sides.
			const std::optional<SAssetId64> sub = demo.Find(FString::Format("{}#{}", line.Model, label).View());
			ASSERT_TRUE(sub.has_value()) << "no sub-asset of that label";
			const EEnsureResult result = service->EnsureNow(*sub, EBuildPriority::Escalated, EBuildCheck::None, 300.0);
			FString failure;
			if (result != EEnsureResult::Ready)
			{
				(void)service->GetFailure(*sub, failure);
			}
			ASSERT_EQ(result, EEnsureResult::Ready) << failure.CStr();
			const std::vector<std::vector<uint8>> values = CDemoInPlace::ValuesOf(*service, *sub, demo.LastCache());
			ASSERT_EQ(values.size(), 1u) << "a material is a Header";
			const SDecodedMaterial decoded = Decode(values[0], data.Id.Guid);
			ASSERT_TRUE(decoded.bRead);
			EXPECT_EQ(decoded.Mask, graphics::MaterialAllLeavesMask) << "an imported material decides every leaf";

			graphics::SMaterialFields expected = graphics::ToMaterialFields(material);
			compare.CompareTextures(expected, *file);
			graphics::SMaterialFields built;
			compare.ReadMaterialData(decoded.Data, decoded.Mask, *file, graphics::SMaterialFields {}, built);
			const std::optional<FString> difference = graphics::DiffMaterialFields(expected, built);
			EXPECT_FALSE(difference.has_value()) << difference.value_or(FString()).CStr();
			++checked;
		}
	}
	EXPECT_EQ(models, 6u) << "Demo's six glTFs";
	std::sort(sponzaHashes.begin(), sponzaHashes.end());
	EXPECT_EQ(std::adjacent_find(sponzaHashes.begin(), sponzaHashes.end()), sponzaHashes.end()) << "Sponza's materials differ from one another";
	EXPECT_EQ(sponzaHashes.size(), 26u) << "Sponza's 25 and its default";
	EXPECT_EQ(service->GetCounters().Translated, 6u) << "each glTF translated once for all its materials";
	const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	std::printf("[ golden   ] %u imported materials of %u Demo models built through the service and equal to today's; %.2f s\n", checked,
		models, seconds);
#endif
}
