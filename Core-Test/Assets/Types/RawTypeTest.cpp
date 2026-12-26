// frt.Raw's loader (Assets/Types/RawType.h; AssetManager-Design §7.11, §8.9, §11.3; M6 piece H6). Invariants: Raw's outputs
// as WriteRawOutputs writes them (the Raw builder's and a game builder's) decode and finalize into an SRawPayload whose
// span is the Data chunk's block, byte for byte and without a copy, for any size including zero; a header that is not
// Raw's, or a Data chunk of another size than its header says, fails with LOAD001; the placeholder is an empty span; the
// registered frt.Raw, frt.DataAsset and frt.DataTable asset types carry their loaders, whose GetInfo is the registered
// description; the three name the pool SetDataTypesPool sets; every block a payload of the three keeps - a data asset
// Finalize constructs, a table whose rows Finalize builds, a raw file's holder - counts against the slot's load set (the
// decode input's tag), and none is left there after Unload.
#include <gtest/gtest.h>

#include <vector>

#include "TestCommon.h"
#include "Assets/Types/DataTypeDriver.h"
#include "Assets/Types/DataTypesTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/DataAssetBuilder.h"
#include "Assets/Pipeline/Builders/DataTableBuilder.h"
#include "Assets/Types/DataAssetType.h"
#include "Assets/Types/DataTableType.h"
#include "Assets/Types/RawType.h"
#include "Assets/Types/TextureType.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::datatypes;


namespace
{
std::vector<std::vector<uint8>> RawChunks (std::span<const uint8> Bytes)
{
	SBuildOutputs outputs;
	WriteRawOutputs(Bytes, outputs);
	std::vector<std::vector<uint8>> chunks;
	for (const SBuildOutputValue& value : outputs.Values)
	{
		chunks.push_back(value.Bytes);
	}
	return chunks;
}

const SAssetId RawId { SGuid::Parse("9d4f3b8e5a024b6dcebf0a9b8c7d6e54").value_or(SGuid {}), 0u };
}


TEST(RawTypeTest, RawOutputsLoadAsASpanOverTheDataChunkWithoutACopyForEverySize)
{
	CTypeDriver driver;
	uint64 n = 0u;
	for (const uint32 size : { 0u, 1u, 4097u, 70000u })
	{
		std::vector<uint8> bytes(size);
		for (uint32 i = 0u; i < size; ++i)
		{
			bytes[i] = static_cast<uint8>(i * 31u + 5u);
		}
		const SDriveResult loaded = driver.Load(
			GetRawType(), RawChunks(bytes), SAssetId { RawId.Guid, ++n }, EAssetTypeIndex::Raw,
			reflect::core_types::Get().Raw, reflect::InvalidTypeId);
		ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << size << ": " << loaded.ErrorText.CStr();
		const SRawPayload& payload = *static_cast<const SRawPayload*>(loaded.Payload);
		EXPECT_EQ(std::vector<uint8>(payload.Bytes.begin(), payload.Bytes.end()), bytes);
		if (size != 0u)
		{
			EXPECT_EQ(payload.Bytes.data(), loaded.Chunks[1].GetData()) << "the Data chunk's block itself";
		}
		EXPECT_EQ(GetRawType().GetReloadCost(loaded.Payload), size);
	}
}

TEST(RawTypeTest, AHeaderThatIsNotRawsOrADataChunkOfAnotherSizeIsLoad001)
{
	CTypeDriver driver;
	const std::vector<uint8> bytes(100u, 7u);
	std::vector<std::vector<uint8>> shortData = RawChunks(bytes);
	shortData[1].pop_back();
	const SDriveResult wrongSize = driver.Load(
		GetRawType(), shortData, RawId, EAssetTypeIndex::Raw, reflect::core_types::Get().Raw, reflect::InvalidTypeId);
	EXPECT_EQ(wrongSize.Decode, EDecodeResult::Failed);
	EXPECT_EQ(wrongSize.ErrorCode, Load001);
	std::vector<std::vector<uint8>> badHeader = RawChunks(bytes);
	badHeader[0][16] ^= 0xFFu;   // the type id
	const SDriveResult wrongHeader = driver.Load(
		GetRawType(), badHeader, SAssetId { RawId.Guid, 1u }, EAssetTypeIndex::Raw, reflect::core_types::Get().Raw,
		reflect::InvalidTypeId);
	EXPECT_EQ(wrongHeader.Decode, EDecodeResult::Failed);
	EXPECT_EQ(wrongHeader.ErrorCode, Load001);
}

TEST(RawTypeTest, ThePlaceholderIsAnEmptySpanAndTheRegisteredTypesCarryTheirLoaders)
{
	const SRawPayload* const placeholder = static_cast<const SRawPayload*>(
		GetRawType().GetPlaceholder(EPlaceholder::Failed, reflect::core_types::Get().Raw, reflect::InvalidTypeId));
	ASSERT_NE(placeholder, nullptr);
	EXPECT_TRUE(placeholder->Bytes.empty());

	const CAssetTypeRegistry& registry = CAssetTypeRegistry::Get();
	EXPECT_EQ(registry.Get(EAssetTypeIndex::Raw).Runtime, &GetRawType());
	EXPECT_EQ(registry.Get(EAssetTypeIndex::DataAsset).Runtime, &GetDataAssetType());
	EXPECT_EQ(registry.Get(EAssetTypeIndex::DataTable).Runtime, &GetDataTableType());
	EXPECT_EQ(registry.Get(EAssetTypeIndex::DataTable).PrimaryAlias, FStringView("DataTable"));
	EXPECT_EQ(registry.Get(EAssetTypeIndex::DataTable).DocumentBuilder, FStringView("DataTable"));
	EXPECT_EQ(registry.Get(EAssetTypeIndex::Texture).Runtime, &GetTextureAssetType())
		<< "textures load at run time from M8";
	for (const IAssetType* type : { &GetRawType(), &GetDataAssetType(), &GetDataTableType() })
	{
		EXPECT_EQ(type->GetInfo().Runtime, type);
		EXPECT_EQ(
			registry.Find(type->GetInfo().Name).value_or(EAssetTypeIndex::Invalid) != EAssetTypeIndex::Invalid, true);
	}

	struct SPool final : IResidencyPool
	{
		virtual FStringLiteral GetName () const override { return "CpuData"; }
		virtual uint64 GetBudgetBytes () const override { return 0u; }
		virtual uint64 GetResidentBytes () const override { return 0u; }
		virtual void TickCpu (const SResidencyContext&) override {}
		virtual uint64 Trim (uint64, ETrimReason) override { return 0u; }
		virtual bool IsIdle () const override { return true; }
	} pool;
	SetDataTypesPool(&pool);
	EXPECT_EQ(GetRawType().GetPool(), &pool);
	EXPECT_EQ(GetDataAssetType().GetPool(), &pool);
	EXPECT_EQ(GetDataTableType().GetPool(), &pool);
	SetDataTypesPool(nullptr);
	EXPECT_EQ(GetDataTableType().GetPool(), nullptr);
}

TEST(RawTypeTest, EveryPayloadBlockOfTheDataTypesCountsAgainstTheSlotsLoadSet)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	CTypeDriver driver;
	driver.LoadSet = 0x48360002u;
	const CAssetHeap& heap = CAssetHeap::Get();
	ASSERT_EQ(heap.GetLoadSetCounters(driver.LoadSet).Blocks, 0u);

	// A data asset no worker may construct, a table whose rows Finalize builds, a raw file: what Finalize used to allocate.
	CFakeBuildContext probe(
		"$type: H6Test.HeavyProbe\nValues: [1, 2, 3]\n", "/Project/Data/Probe.frt", MakeGuid(SelfGuid),
		types.HeavyProbe);
	const std::optional<std::vector<uint8>> probeHeader = BuildHeader(GetDataAssetBuilder(), probe);
	ASSERT_TRUE(probeHeader.has_value()) << probe.Describe().CStr();
	CFakeBuildContext gear(
		"$type: frt.DataTable\n$rowType: H6Test.GearRow\nRows:\n  A: { Count: 1, Parts: [1] }\n  B: { Count: 2 }\n",
		"/Project/Data/Gear.frt", MakeGuid(TableGuid), reflect::core_types::Get().DataTable, types.GearRow);
	const std::optional<std::vector<uint8>> gearHeader = BuildHeader(GetDataTableBuilder(), gear);
	ASSERT_TRUE(gearHeader.has_value()) << gear.Describe().CStr();
	const std::vector<uint8> bytes(300u, 9u);

	const SDriveResult asset = driver.Load(
		GetDataAssetType(), std::vector<std::vector<uint8>> { *probeHeader }, probe.Asset.Id,
		EAssetTypeIndex::DataAsset, types.HeavyProbe, reflect::InvalidTypeId);
	const SDriveResult table = driver.Load(
		GetDataTableType(), std::vector<std::vector<uint8>> { *gearHeader }, gear.Asset.Id, EAssetTypeIndex::DataTable,
		reflect::core_types::Get().DataTable, types.GearRow);
	const SDriveResult raw = driver.Load(
		GetRawType(), RawChunks(bytes), RawId, EAssetTypeIndex::Raw, reflect::core_types::Get().Raw,
		reflect::InvalidTypeId);
	ASSERT_EQ(asset.Finalize, EFinalizeResult::Done) << asset.ErrorText.CStr();
	ASSERT_EQ(table.Finalize, EFinalizeResult::Done) << table.ErrorText.CStr();
	ASSERT_EQ(raw.Finalize, EFinalizeResult::Done) << raw.ErrorText.CStr();
	EXPECT_FALSE(asset.bWorkerPayload) << "constructed in Finalize";
	// The instance's block; the table's object and rows; the raw holder (the chunks are the reader's, class Test).
	EXPECT_EQ(heap.GetLoadSetCounters(driver.LoadSet).Blocks, 4u);

	driver.Unload(asset.Payload);
	driver.Unload(table.Payload);
	driver.Unload(raw.Payload);
	EXPECT_EQ(heap.GetLoadSetCounters(driver.LoadSet).Blocks, 0u) << "Unload frees every one";
}
