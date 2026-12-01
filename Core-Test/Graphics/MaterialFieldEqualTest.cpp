// V1, the field-equal check (AssetManager-Design §14.1, §16.2's M7 row; M7 decisions 5, 9, 10, 36; piece R7a): every block
// of Core-Test/Graphics/Golden/MaterialFields.txt - each committed material of Blank and Demo under each default its
// recorded uses pass (Core-Test/Assets/Golden/MaterialUses-*.txt, MakeRecordedDefault), or SMaterial{} for one no use
// records, as today's legacy runtime read them - equals, bit for bit in decision 36's fields (DiffMaterialFields), what the
// new runtime path gives: the committed file, found by GUID through a read-only registry over its template in place, built
// by the real CBuildService into a temp DDC (through Document: every committed material is a `.frt` since the content
// migrations, and Material.Legacy names no build since piece C7d), its value decoded by the material asset type and
// applied through a fresh bridge per block over the block's default, texture fields as the mount paths of the files they
// name: a default string's through the mount table, and since M8 (decision 11, where a decided field is empty and its
// texture is the bridge entry's id) a decided texture's as its record's mount path in the template's registry, read from
// the bridge entry's canonical ids and present mask. A failure names the material, the use and the field.
// One registry per template (a guest stage: no snapshot, nothing written in the template) and one temp DDC per suite, with
// a non-ASCII name; a value the temp DDC does not hold where the service published it (the template's own BuildState.log,
// which FRT.bat package's cook writes, names records of another DDC) is decision 36's miss, rebuilt as a load's is; the stage installs its bridge and each block a scoped one on top, and none is left installed. Over 2 s
// by design: it scans each template in place (Demo's 56 MB of images hashed) and builds every material from an empty DDC.
// The golden's reader, the recordings' reader and the builder are dev tools: Release skips it.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <system_error>
#include <vector>

#include "Graphics/MaterialGoldens.h"
#include "Graphics/MaterialStageWorld.h"

#if FRT_WITH_DEV_TOOLS
#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Types/MaterialType.h"
#include "Graphics/Render/MaterialApply.h"
#include "Hash/Compression.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"
#endif

using namespace frt;
using namespace frt::graphics;


#if FRT_WITH_DEV_TOOLS
namespace
{
using namespace frt::test::material_goldens;
using test::material_stage::CMaterialStage;

// The raw bytes of one published DDC value: its stored range of its file, decompressed, checked against its raw hash.
std::optional<std::vector<uint8>> ReadValue (const assets::CDerivedDataCache& Ddc, const assets::SDdcValueLocation& Location, FString& Error)
{
	const std::filesystem::path file = Ddc.GetRoot() / Location.File.ToPath();
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(file);
	if (!bytes || bytes->size() < Location.Offset + Location.StoredSize)
	{
		Error = FString::Format("{} holds no value at {} ({} bytes)", Location.File, Location.Offset, Location.StoredSize);
		return std::nullopt;
	}
	const std::span<const uint8> stored(bytes->data() + Location.Offset, Location.StoredSize);
	std::vector<uint8> raw;
	if (Location.Codec == assets::EChunkCodec::Zstd)
	{
		std::optional<std::vector<uint8>> decompressed = compression::DecompressZstd(stored, Location.RawSize);
		if (!decompressed)
		{
			Error = FString::Format("{} does not decompress", Location.File);
			return std::nullopt;
		}
		raw = std::move(*decompressed);
	}
	else
	{
		raw.assign(stored.begin(), stored.end());
	}
	if (hash::HashContent(raw) != Location.RawHash)
	{
		Error = FString::Format("{} fails its raw-hash check", Location.File);
		return std::nullopt;
	}
	return raw;
}

// Id's published values, each read whole into a heap block (Chunks); false with Error.
bool ReadValues (assets::CBuildService& Builds, assets::SAssetId64 Id, std::vector<assets::SAssetHeapBlock>& Chunks, FString& Error)
{
	Chunks.clear();
	const std::optional<std::vector<assets::SDdcValueLocation>> locations = Builds.GetLocations(Id);
	if (!locations || locations->empty())
	{
		Error = "its build published no value";
		return false;
	}
	assets::CAssetHeap& heap = assets::CAssetHeap::Get();
	const assets::SAssetHeapTag tag { assets::EAssetHeapClass::Test, static_cast<uint16>(assets::EAssetTypeIndex::Material), 0u };
	for (const assets::SDdcValueLocation& location : *locations)
	{
		const std::optional<std::vector<uint8>> raw = ReadValue(Builds.GetDdc(), location, Error);
		if (!raw)
		{
			return false;
		}
		assets::SAssetHeapBlock block = heap.Allocate(raw->size(), 16u, tag);
		std::memcpy(block.GetData(), raw->data(), raw->size());
		Chunks.push_back(std::move(block));
	}
	return true;
}

/**
 * The new runtime path for one material and one default, into Out (decision 36's fields as the bridge leaves them): the
 * build service builds it (EnsureNow), its published values are read - a value the DDC does not hold is decision 36's
 * miss: ReportReadFailure, built again, read once more, as a load does - and the material asset type decodes and
 * finalizes them as a slot's load does - Finalize applying through the installed bridge, here a fresh scoped one over
 * Default - then every texture field becomes a mount path: a default string's through the mount table (ToMountTextures),
 * a decided one's (empty since M8 decision 11) as the record of the bridge entry's canonical id in the stage's registry
 * names it. False with Error naming the step that failed.
 */
bool BuildDecodeAndApply (CMaterialStage& World, const SCommittedMaterial& Material, const SMaterial& Default, SMaterial& Out, FString& Error)
{
	const assets::SAssetId64 id = assets::MakeAssetId64(assets::SAssetId { Material.Guid, 0u });
	assets::CBuildService& builds = *World.Stage->GetBuildService();
	if (builds.EnsureNow(id, assets::EBuildPriority::Escalated, assets::EBuildCheck::None, 60.0) != assets::EEnsureResult::Ready)
	{
		Error = "its build failed";
		return false;
	}
	assets::CAssetHeap& heap = assets::CAssetHeap::Get();
	const assets::SAssetHeapTag tag { assets::EAssetHeapClass::Test, static_cast<uint16>(assets::EAssetTypeIndex::Material), 0u };
	std::vector<assets::SAssetHeapBlock> chunks;
	if (!ReadValues(builds, id, chunks, Error))
	{
		const FString miss = Error;
		if (builds.ReportReadFailure(id) == assets::EEnsureResult::Failed
			|| builds.EnsureNow(id, assets::EBuildPriority::Escalated, assets::EBuildCheck::None, 60.0) != assets::EEnsureResult::Ready)
		{
			Error = FString::Format("{}, and its build again after that miss failed", miss);
			return false;
		}
		if (!ReadValues(builds, id, chunks, Error))
		{
			Error = FString::Format("{}, and again after it was built again: {}", miss, Error);
			return false;
		}
	}

	const assets::CScopedMaterialBridge bridge;
	(void)bridge->RegisterDefault(id, Default, Material.File);
	const assets::IAssetType& type = assets::GetMaterialAssetType();
	assets::SDecodeInput in;
	in.Id = id;
	in.AssetType = assets::EAssetTypeIndex::Material;
	in.Type = reflect::core_types::Get().Material;
	in.Chunks = chunks;
	in.Heap = &heap;
	in.Tag = tag;
	assets::SDecodeOutput decoded;
	if (type.Decode(in, decoded) != assets::EDecodeResult::Ok)
	{
		Error = FString::Format("it does not decode: {}", decoded.ErrorText);
		return false;
	}
	assets::SFinalizeContext context;
	context.Id = id;
	context.AssetType = in.AssetType;
	context.Type = in.Type;
	context.bDeterministic = true;
	context.Manager = const_cast<assets::ICatalog*>(&World.Assets().GetCatalog());
	context.ResolveIdFn = [] (void* Catalog, const assets::SAssetId& Authored) -> assets::SAssetId64
	{
		return Authored.Guid.IsValid() ? static_cast<const assets::ICatalog*>(Catalog)->ResolveAlias(assets::MakeAssetId64(Authored)) : assets::SAssetId64 {};
	};
	void* payload = nullptr;
	if (type.Finalize(context, std::move(decoded), payload) != assets::EFinalizeResult::Done)
	{
		Error = FString::Format("it does not finalize: {}", context.ErrorText);
		return false;
	}
	const memory::TRefShared<SMaterial> live = bridge->FindLive(id);
	if (!live || payload != live.GetRawIgnoringLifetime())
	{
		Error = "the bridge holds no live object for it";
		return false;
	}
	Out = *live;
	if (!ToMountTextures(Out, *World.Mounts, Error))
	{
		return false;
	}
	// M8 decision 11: a decided texture field is empty and the texture is the entry's canonical id; what it opens is the file
	// its record names, as a mount path (a sub-entry's: its file's), empty for an id the registry does not hold.
	const assets::SMaterialBridgeEntry* entry = bridge->GetEntry(id);
	if (entry == nullptr || entry->TextureIds.size() != MaterialTextureCount)
	{
		Error = "the bridge holds no entry with its texture ids";
		return false;
	}
	FString* const fields[MaterialTextureCount] = { &Out.BaseColorTexturePath, &Out.EmissiveTexturePath, &Out.MetallicRoughnessTexturePath,
		&Out.NormalTexturePath, &Out.OcclusionTexturePath };
	const assets::CRegistryView& view = World.Stage->GetCatalogRegistry()->Live();
	for (uint32 i = 0u; i < MaterialTextureCount; ++i)
	{
		if ((entry->PresentMask & GetMaterialLeafBit(MaterialTextureLeaves[i])) == 0u)
		{
			continue;
		}
		if (!fields[i]->IsEmpty())
		{
			Error = FString::Format("its decided texture field {} holds '{}', not the empty string", i, *fields[i]);
			return false;
		}
		const std::optional<assets::SRecordId> record = entry->TextureIds[i].IsValid() ? view.Find(entry->TextureIds[i]) : std::nullopt;
		assets::SAssetData data;
		if (record.has_value() && view.GetRecord(view.GetOwner(*record), data))
		{
			*fields[i] = data.MountPath;
		}
	}
	return true;
}
}


class MaterialFieldEqualTest : public ::testing::Test
{
protected:
	static void SetUpTestSuite ()
	{
		Ddc = std::filesystem::temp_directory_path() / FString::Format("FRT Поля 字段 DDC {}", platform::GetCurrentProcessId()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Ddc, ec);
		std::filesystem::create_directories(Ddc, ec);
	}

	static void TearDownTestSuite ()
	{
		std::error_code ec;
		std::filesystem::remove_all(Ddc, ec);
	}

	// Every golden block of Template's committed materials, checked; the count of blocks checked into Checked.
	static void CheckTemplate (FStringView Template, uint32& Checked)
	{
		Checked = 0u;
		const std::optional<FString> goldenText = ReadGoldenText(GetMaterialFieldsPath());
		ASSERT_TRUE(goldenText.has_value()) << FString::FromPath(GetMaterialFieldsPath()).CStr();
		std::vector<SMaterialFieldBlock> golden;
		FString error;
		ASSERT_TRUE(ReadMaterialFields(goldenText->View(), golden, error)) << error.CStr();
		const assets::CMountTable mounts = ResolveTemplateMounts(Template);
		std::vector<SCommittedMaterial> materials;
		ASSERT_TRUE(FindCommittedMaterials(mounts, materials, error)) << error.CStr();
		const std::optional<FString> usesText = ReadGoldenText(GetMaterialUsesPath(Template));
		ASSERT_TRUE(usesText.has_value());
		std::vector<SMaterialUse> uses;
		ASSERT_TRUE(ReadMaterialUses(usesText->View(), uses, error)) << error.CStr();

		CMaterialStage world(paths::GetEngineDir() / "Templates" / Template.ToPath(), mounts, Ddc);
		CMaterialStage::SOptions options;
		options.bWriter = false;
		options.bAttach = false;
		const FString started = world.Start(options);
		ASSERT_TRUE(started.IsEmpty()) << started.CStr();
		for (const SMaterialFieldBlock& block : golden)
		{
			const auto material = std::find_if(materials.begin(), materials.end(), [&] (const SCommittedMaterial& M) { return M.Guid == block.Guid; });
			if (material == materials.end())
			{
				continue;   // another template's
			}
			const FString name = FString::Format("{} ({}) use {} default {:016x}", block.Guid.ToString(), material->MountPath, block.Use,
				block.DefaultHash);
			SMaterial defaultMaterial;
			if (block.Use != UnusedMaterial)
			{
				const auto use = std::find_if(uses.begin(), uses.end(), [&] (const SMaterialUse& U)
				{
					return U.Guid == block.Guid && U.DefaultHash == block.DefaultHash && DescribeCaller(U) == block.Use;
				});
				if (use == uses.end())
				{
					ADD_FAILURE() << name.CStr() << ": no recorded use of " << FString::FromPath(GetMaterialUsesPath(Template).filename()).CStr() << " passes that default";
					continue;
				}
				defaultMaterial = MakeRecordedDefault(*use);
			}
			SMaterial fields;
			if (!BuildDecodeAndApply(world, *material, defaultMaterial, fields, error))
			{
				ADD_FAILURE() << name.CStr() << ": " << error.CStr();
				continue;
			}
			const std::optional<FString> diff = DiffMaterialFields(fields, block.Fields);
			EXPECT_FALSE(diff.has_value()) << name.CStr() << ": the new runtime path (A) differs from the legacy one (B) in " << (diff ? diff->CStr() : "");
			++Checked;
		}
		// Every committed material is checked at least once.
		for (const SCommittedMaterial& material : materials)
		{
			EXPECT_TRUE(std::any_of(golden.begin(), golden.end(), [&] (const SMaterialFieldBlock& B) { return B.Guid == material.Guid; }))
				<< material.MountPath.CStr() << " has no block in the golden";
		}
		std::printf("[ fields   ] %s: %u blocks of %u materials equal the new runtime path\n", FString(Template).CStr(), Checked,
			static_cast<uint32>(materials.size()));
	}

	static inline std::filesystem::path Ddc;
};


TEST_F(MaterialFieldEqualTest, EveryBlockOfBlankEqualsWhatTheBuilderTheDecoderAndTheBridgeGive)
{
	FRT_TEST_MEMORY_POOL();
	uint32 checked = 0u;
	CheckTemplate("Blank", checked);
	EXPECT_GE(checked, 3u) << "Blank's three materials";
}

TEST_F(MaterialFieldEqualTest, EveryBlockOfDemoEqualsWhatTheBuilderTheDecoderAndTheBridgeGive)
{
	FRT_TEST_MEMORY_POOL();
	uint32 checked = 0u;
	CheckTemplate("Demo", checked);
	EXPECT_GE(checked, 34u) << "Demo's materials";
}
#else
TEST(MaterialFieldEqualTest, IsADevTool)
{
	GTEST_SKIP() << "the field golden, the recordings' reader and the Material builder are dev tools (decision 9)";
}
#endif
