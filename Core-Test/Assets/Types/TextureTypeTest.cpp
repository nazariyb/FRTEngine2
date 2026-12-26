// frt.Texture's loader (Assets/Types/TextureType.h; AssetManager-Design §6.2, §8.5, §8.9, §9.1; M8 decisions 4, 8, 16, 19;
// piece R8a), driven without a manager (DataTypeDriver.h) over a recording pool. Invariants: a cooked texture (the Texture
// builder's writers: its Header and every bulk chunk) decodes on a worker and finalizes into a graphics::STexture equal to
// its header - size, mips, colour space, format, mean colour, tight and footprint bytes - charges its footprint to the slot
// table's GpuTextures column and hands the pool, under the context's Owner and IssueOrder, its mip table and its bulk
// blocks themselves (no copy); a header or a chunk set that is not one cooked texture - each field of the container and
// the payload, a chunk missing, one too many, one of another size - is refused by Decode with LOAD001 (LOAD003 in Release)
// naming what is wrong; with no pool installed Finalize fails with "frt.Texture has no GPU pool in this host" and Unload
// does nothing; Unload tells the pool Remove for its own slot's payload, CancelReplacement for a reload's shadow never
// swapped in, and nothing for a swap's old payload, whose column then holds the new payload's charge; the placeholders are
// empty textures; frt.Texture registers with this loader. And the builder and the loader agree (dev builds, where the
// Texture builder runs): what the real Texture builder (K8b) makes of an image in each colour space - its Header and bulk
// values, unchanged - decodes and finalizes into the header the builder wrote and the kernel's facts (size, mip count,
// space, the mean colour's bits, tight and footprint bytes), and every mip read back out of the bulk the pool is handed
// is the kernel's.
#include <gtest/gtest.h>

#include <bit>
#include <map>
#include <span>
#include <vector>

#include "TestCommon.h"
#include "Assets/Types/DataTypeDriver.h"
#include "Graphics/FakeTextureDevice.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/TextureBuilder.h"
#include "Assets/Pipeline/Builders/TextureKernel.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Types/CookedLayout.h"
#include "Assets/Types/TextureType.h"
#include "BuildConfig.h"
#include "Graphics/Render/TextureAsset.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::datatypes;
using frt::test::MakeSyntheticTexture;
using frt::test::SSyntheticTexture;


namespace
{
constexpr uint32 GpuTexturesColumn = 1u;   // SlotTable.h: CpuData 0, GpuTextures 1
constexpr uint32 ExpectedFailure = FRT_WITH_DEV_TOOLS ? Load001 : Load003;

const SAssetId TextureId { SGuid::Parse("5e1f0c2a8b7d4e6f9a0b1c2d3e4f5061").value_or(SGuid {}), 0u };


// A pool that records what the texture type tells it, and keeps the bulk it is given until it goes.
class CRecordingPool final : public ITexturePool
{
public:
	struct SAdmit
	{
		HAsset Owner;
		SIssueOrder Order;
		graphics::STexture Desc;
		std::vector<SCookedTextureMip> Mips;
		std::vector<SAssetHeapBlock> Bulk;
	};


	virtual FStringLiteral GetName () const override { return "GpuTextures"; }
	virtual uint64 GetBudgetBytes () const override { return ~0ull; }
	virtual uint64 GetResidentBytes () const override { return 0u; }
	virtual void TickCpu (const SResidencyContext&) override {}
	virtual uint64 Trim (uint64, ETrimReason) override { return 0u; }
	virtual bool IsIdle () const override { return true; }

	virtual void Admit (
		HAsset Owner,
		SIssueOrder Order,
		const graphics::STexture& Desc,
		std::span<const SCookedTextureMip> Mips,
		std::vector<SAssetHeapBlock>&& Bulk) override
	{
		Admits.push_back(
			SAdmit { Owner, Order, Desc, std::vector<SCookedTextureMip>(Mips.begin(), Mips.end()), std::move(Bulk) });
	}

	virtual void Remove (HAsset Owner) override { Removes.push_back(Owner); }
	virtual void CancelReplacement (HAsset Owner) override { Cancels.push_back(Owner); }
	virtual STexturePoolSlotState GetSlotState (HAsset) const override { return {}; }
	virtual STexturePoolStats GetStats () const override { return {}; }

	std::vector<SAdmit> Admits;
	std::vector<HAsset> Removes;
	std::vector<HAsset> Cancels;
};


// Decode on the driver's worker and Finalize with the given slot and owner, outside the driver's bookkeeping (the caller
// unloads with a context of its own). The payload, or null with the result's error.
void* FinalizeFor (
	CTypeDriver& Driver,
	const SSyntheticTexture& Texture,
	HAsset Slot,
	HAsset Owner,
	SDriveResult& Result)
{
	Result.Chunks = CTypeDriver::MakeChunks(Texture.Chunks, EAssetTypeIndex::Texture);
	SDecodeInput in;
	in.Slot = Slot;
	in.Id = Driver.Table.GetId64(Slot);
	in.AssetType = EAssetTypeIndex::Texture;
	in.Chunks = Result.Chunks;
	in.Heap = &CAssetHeap::Get();
	SDecodeOutput out;
	Result.Decode = Driver.Decode(GetTextureAssetType(), in, out);
	if (Result.Decode != EDecodeResult::Ok)
	{
		Result.ErrorCode = out.ErrorCode;
		Result.ErrorText = out.ErrorText;
		return nullptr;
	}
	SFinalizeContext context;
	context.Slot = Slot;
	context.Owner = Owner;
	context.IssueOrder = SIssueOrder { 7u, 3u };
	context.Id = in.Id;
	context.AssetType = EAssetTypeIndex::Texture;
	void* payload = nullptr;
	Result.Finalize = GetTextureAssetType().Finalize(context, std::move(out), payload);
	Result.ErrorCode = context.ErrorCode;
	Result.ErrorText = context.ErrorText;
	return payload;
}

HAsset MakeSlot (CTypeDriver& Driver, uint64 SubId)
{
	SSlotInit init;
	init.Id = SAssetId { TextureId.Guid, SubId };
	init.Id64 = MakeAssetId64(init.Id);
	init.AssetType = EAssetTypeIndex::Texture;
	init.Payload =
		GetTextureAssetType().GetPlaceholder(EPlaceholder::Loading, reflect::InvalidTypeId, reflect::InvalidTypeId);
	init.bMapId = false;
	return Driver.Table.CreateSlot(init);
}

SUnloadContext UnloadContext (HAsset Slot, HAsset Owner, bool bSwapped)
{
	SUnloadContext context;
	context.Slot = Slot;
	context.Owner = Owner;
	context.AssetType = EAssetTypeIndex::Texture;
	context.bSwapped = bSwapped;
	return context;
}

#if FRT_WITH_DEV_TOOLS
// Width x Height RGBA8 texels of a fixed LCG pattern, alpha included, as an uncompressed 32-bit TGA (rows top to bottom):
// an image the Texture importer claims and stb_image decodes exactly.
std::vector<uint8> MakeNoiseTga (uint32 Width, uint32 Height, uint32 Seed)
{
	std::vector<uint8> tga = {
		0u, 0u, 2u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, static_cast<uint8>(Width), static_cast<uint8>(Width >> 8u),
		static_cast<uint8>(Height), static_cast<uint8>(Height >> 8u), 32u, 0x28u
	};
	uint32 state = Seed * 2654435761u + 1u;
	for (size_t i = 0u; i < static_cast<size_t>(Width) * Height * 4u; ++i)
	{
		state = state * 1664525u + 1013904223u;
		tga.push_back(static_cast<uint8>(state >> 24u));
	}
	return tga;
}


// A build context that hands the builder Source and nothing else (a texture reads its source only).
class CImageContext final : public IBuildContext
{
public:
	explicit CImageContext (std::span<const uint8> InSource)
		: Source(InSource)
	{
		Asset.Id = TextureId;
		Asset.Id64 = MakeAssetId64(Asset.Id);
		Asset.MountPath = MountPath.View();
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
	virtual void Report (const SDiagnostic& Diagnostic) override { Diagnostics.push_back(Diagnostic); }
	virtual bool IsCancelled () const override { return false; }
	virtual const SBuildAssetInfo& GetAsset () const override { return Asset; }

	// M9a's appended members (AssetBuilder.h): this fake has no Translate step and no SubAssets.Remap.
	virtual EInputResult GetIntermediate (FStringView /*Value*/, SBlobView& Out) override
	{
		Out = SBlobView {};
		return EInputResult::Missing;
	}

	virtual bool GetSubAssetRemap (FStringView /*Label*/, SAssetId& Out, EAssetTypeIndex& OutAssetType) override
	{
		Out = SAssetId {};
		OutAssetType = EAssetTypeIndex::Invalid;
		return false;
	}

	// M9c (decision 50): no tool runs here, and the record has no Translate step.
	virtual EInputResult RunTool (const SToolRequest& /*Request*/, SToolResult& /*Out*/) override
	{
		return EInputResult::Missing;
	}

	virtual bool HasTranslate () const override { return false; }

	std::span<const uint8> Source;
	FString MountPath { "/Project/Текстури/Шум.tga" };
	SBuildAssetInfo Asset;
	STargetView Target { "D3D12", "Win64-D3D12" };
	std::vector<SDiagnostic> Diagnostics;
};


// frt.TextureSettings at their defaults, with ColorSpace set to Space.
SResolvedSettings SettingsIn (ETextureColorSpace Space)
{
	SResolvedSettings settings;
	const SImporterDesc* const importer = FindImporter("Texture");
	settings.Table = importer != nullptr ? importer->GetSettings() : nullptr;
	if (settings.Table == nullptr)
	{
		ADD_FAILURE() << "the Texture importer has no settings schema";
		return settings;
	}
	for (uint16 field = 0u; field < settings.Table->Fields.size(); ++field)
	{
		SSettingValue value;
		value.Field = field;
		value.Text = settings.Table->Fields[field].Name == FStringView("ColorSpace")
			? FString(GetTextureColorSpaceName(Space))
			: settings.Table->Fields[field].Default;
		settings.Values.push_back(std::move(value));
	}
	return settings;
}
#endif
}


TEST(TextureTypeTest, ACookedTextureFinalizesIntoItsHeaderAndHandsThePoolItsMipTableAndItsOwnBulkBlocks)
{
	FRT_TEST_MEMORY_POOL();
	CRecordingPool pool;
	CScopedTexturePool installed(pool);
	CTypeDriver driver;
	// 300x200: two mips of their own chunk (1280-byte rows at a 1200-byte width) and a tail of seven.
	const SSyntheticTexture texture = MakeSyntheticTexture(300u, 200u, 0u, ETextureColorSpace::Normal, 77u);
	ASSERT_EQ(texture.Chunks.size(), 4u);
	const SDriveResult loaded = driver.Load(
		GetTextureAssetType(), texture.Chunks, TextureId, EAssetTypeIndex::Texture, reflect::InvalidTypeId,
		reflect::InvalidTypeId);
	ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();
	EXPECT_NE(driver.DecodeThread, std::this_thread::get_id()) << "Decode runs on a worker";

	const graphics::STexture& payload = *static_cast<const graphics::STexture*>(loaded.Payload);
	EXPECT_EQ(payload.Width, 300u);
	EXPECT_EQ(payload.Height, 200u);
	EXPECT_EQ(payload.MipCount, 9u);
	EXPECT_EQ(payload.ColorSpace, ETextureColorSpace::Normal);
	EXPECT_EQ(payload.Format, ETextureFormat::Rgba8Unorm);
	const std::array<float, 4> mean = texture.Cooked.GetMeanColor();
	for (uint32 i = 0u; i < 4u; ++i)
	{
		EXPECT_EQ(payload.MeanColor[i], mean[i]) << i;
	}
	EXPECT_EQ(payload.TightBytes, texture.Plan.TightBytes);
	EXPECT_EQ(payload.FootprintBytes, texture.Plan.FootprintBytes);
	EXPECT_EQ(driver.Table.GetResidentBytes(loaded.Slot, GpuTexturesColumn), texture.Plan.FootprintBytes);
	EXPECT_EQ(driver.Table.GetResidentBytes(loaded.Slot, 0u), 0u) << "nothing of it is CpuData's";
	EXPECT_EQ(GetTextureAssetType().GetReloadCost(loaded.Payload), texture.Plan.FootprintBytes);

	ASSERT_EQ(pool.Admits.size(), 1u);
	const CRecordingPool::SAdmit& admit = pool.Admits[0];
	EXPECT_EQ(admit.Owner, loaded.Slot);
	EXPECT_EQ(admit.Order, (SIssueOrder { 1u, 0u })) << "the context's IssueOrder";
	EXPECT_EQ(admit.Desc.FootprintBytes, payload.FootprintBytes);
	EXPECT_EQ(admit.Mips, texture.Cooked.Mips);
	ASSERT_EQ(admit.Bulk.size(), 3u);
	for (size_t i = 0u; i < admit.Bulk.size(); ++i)
	{
		EXPECT_TRUE(admit.Bulk[i] == loaded.Chunks[1u + i])
			<< "bulk chunk " << i << ": the block the read filled, not a copy";
	}
	EXPECT_TRUE(pool.Removes.empty());

	driver.Unload(loaded.Payload);
	EXPECT_EQ(pool.Removes, std::vector<HAsset>({ loaded.Slot }));
	EXPECT_EQ(driver.Table.GetResidentBytes(loaded.Slot, GpuTexturesColumn), 0u) << "the charge drops in Unload";
	pool.Admits.clear();
}

TEST(TextureTypeTest, WhatTheTextureBuilderMakesInEachSpaceDecodesIntoItsHeaderAndHandsThePoolTheKernelsMips)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Texture builder is dev-only: Release builds no asset (the cooked case above covers Release)";
#else
	FRT_TEST_MEMORY_POOL();
	CRecordingPool pool;
	CScopedTexturePool installed(pool);
	CTypeDriver driver;
	// 300x200, as the synthetic case: two mips of their own chunk (rows padded to 1280 bytes) and a tail of seven.
	const std::vector<uint8> image = MakeNoiseTga(300u, 200u, 21u);
	STextureImage decoded;
	FString error;
	ASSERT_TRUE(DecodeTextureImage(image, decoded, error)) << error.CStr();
	uint64 subId = 0u;
	for (const ETextureColorSpace space :
		{ ETextureColorSpace::Srgb, ETextureColorSpace::Linear, ETextureColorSpace::Normal })
	{
		SCOPED_TRACE(FString(GetTextureColorSpaceName(space)).CStr());
		CImageContext context(image);
		SBuildOutputs built;
		ASSERT_EQ(GetTextureBuilder().Build(context, SettingsIn(space), built), EBuildResult::Ok)
			<< (context.Diagnostics.empty() ? "" : context.Diagnostics[0].Message.CStr());
		std::vector<std::vector<uint8>> chunks;
		for (const SBuildOutputValue& value : built.Values)
		{
			chunks.push_back(value.Bytes);
		}
		ASSERT_GE(chunks.size(), 2u) << "a Header and its bulk";
		SCookedTexture header;
		ASSERT_TRUE(ReadCookedTextureHeader(chunks[0], header, error)) << error.CStr();
		STextureMips mips;
		ASSERT_TRUE(BuildTextureMips(decoded, space, STextureMipOptions {}, mips));

		const SDriveResult loaded = driver.Load(
			GetTextureAssetType(), chunks, SAssetId { TextureId.Guid, ++subId }, EAssetTypeIndex::Texture,
			reflect::InvalidTypeId, reflect::InvalidTypeId);
		ASSERT_EQ(loaded.Decode, EDecodeResult::Ok) << loaded.ErrorText.CStr();
		ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();
		const graphics::STexture& payload = *static_cast<const graphics::STexture*>(loaded.Payload);
		EXPECT_EQ(payload.Width, 300u);
		EXPECT_EQ(payload.Height, 200u);
		EXPECT_EQ(payload.MipCount, static_cast<uint32>(mips.Mips.size()));
		EXPECT_EQ(payload.MipCount, header.GetMipCount());
		EXPECT_EQ(payload.ColorSpace, space);
		EXPECT_EQ(payload.Format, ETextureFormat::Rgba8Unorm);
		for (uint32 i = 0u; i < 4u; ++i)
		{
			EXPECT_EQ(std::bit_cast<uint32>(payload.MeanColor[i]), std::bit_cast<uint32>(mips.MeanColor[i]))
				<< "the kernel's mean, channel " << i;
			EXPECT_EQ(std::bit_cast<uint32>(payload.MeanColor[i]), header.MeanColorBits[i])
				<< "the header's mean, channel " << i;
		}
		uint64 tight = 0u;
		for (const std::vector<uint8>& mip : mips.Mips)
		{
			tight += mip.size();
		}
		EXPECT_EQ(payload.TightBytes, tight);
		EXPECT_EQ(payload.TightBytes, header.TightBytes);
		EXPECT_EQ(payload.FootprintBytes, header.FootprintBytes);
		EXPECT_EQ(payload.FootprintBytes, ComputeTextureFootprints(300u, 200u, 0u, payload.MipCount, {}));
		EXPECT_EQ(driver.Table.GetResidentBytes(loaded.Slot, GpuTexturesColumn), header.FootprintBytes);

		ASSERT_EQ(pool.Admits.size(), 1u);
		const CRecordingPool::SAdmit& admit = pool.Admits[0];
		EXPECT_EQ(admit.Owner, loaded.Slot);
		EXPECT_EQ(admit.Mips, header.Mips) << "the builder's mip table";
		ASSERT_EQ(admit.Bulk.size(), chunks.size() - 1u) << "every bulk value the builder made, and no other";
		STexturePlan plan;
		ASSERT_TRUE(PlanTextureChunks(300u, 200u, payload.MipCount, plan));
		std::vector<std::span<const uint8>> bulk;
		for (size_t i = 0u; i < admit.Bulk.size(); ++i)
		{
			EXPECT_TRUE(admit.Bulk[i] == loaded.Chunks[1u + i])
				<< "bulk value " << i << ": the block the read filled, not a copy";
			bulk.emplace_back(admit.Bulk[i].GetBytes());
		}
		for (uint32 mip = 0u; mip < payload.MipCount; ++mip)
		{
			std::vector<uint8> back;
			EXPECT_TRUE(ReadTextureMipTight(plan, mip, bulk, back)) << "mip " << mip;
			EXPECT_TRUE(back == mips.Mips[mip]) << "mip " << mip << " handed to the pool is not the kernel's";
		}

		driver.Unload(loaded.Payload);
		EXPECT_EQ(pool.Removes, std::vector<HAsset>({ loaded.Slot }));
		pool.Admits.clear();
		pool.Removes.clear();
	}
#endif
}

TEST(TextureTypeTest, EachMalformedFieldOfTheHeaderOrOfTheChunkSetIsRefusedByDecode)
{
	FRT_TEST_MEMORY_POOL();
	CRecordingPool pool;
	CScopedTexturePool installed(pool);
	CTypeDriver driver;
	const SSyntheticTexture texture = MakeSyntheticTexture(300u, 200u, 0u, ETextureColorSpace::Srgb, 5u);
	const std::vector<uint8>& header = texture.Chunks[0];
	SCookedContainerView view;
	FString error;
	ASSERT_TRUE(ReadCookedContainer(header, view, error)) << error.CStr();
	const uint32 payload = view.PayloadOffset;
	const uint32 bulkTable = CookedLayoutHeaderBytes;

	struct SCase
	{
		const char* What;
		uint32 Offset;
		uint8 Xor;
	};
	const SCase cases[] = {
		{ "magic", 0u, 0x20u },
		{ "container version", 4u, 0x02u },
		{ "type version", 6u, 0x04u },
		{ "byte order", 8u, 0x01u },
		{ "import count", 12u, 0x01u },
		{ "type id", 16u, 0x10u },
		{ "schema hash", 24u, 0x01u },
		{ "layout hash", 32u, 0x01u },
		{ "bulk count", 40u, 0x01u },
		{ "a bulk entry's index", bulkTable + 0u, 0x04u },
		{ "a bulk entry's destination", bulkTable + 3u, 0x01u },
		{ "a bulk entry's raw size", bulkTable + 8u, 0x01u },
		{ "format", payload + 0u, 0x02u },
		{ "colour space", payload + 2u, 0x08u },
		{ "mip count", payload + 3u, 0x01u },
		{ "width", payload + 4u, 0x01u },
		{ "height", payload + 8u, 0x01u },
		{ "array size", payload + 12u, 0x02u },
		{ "reserved bytes", payload + 14u, 0x01u },
		{ "tight bytes", payload + 32u, 0x01u },
		{ "footprint bytes", payload + 40u, 0x01u },
		{ "a mip's row pitch", payload + CookedTexturePayloadBytes + 8u, 0x01u },
		{ "a mip's first bulk", payload + CookedTexturePayloadBytes + 16u, 0x01u },
		{ "a mip's offset in its bulk", payload + CookedTexturePayloadBytes + 24u, 0x01u },
	};
	uint64 subId = 0u;
	for (const SCase& malformed : cases)
	{
		SCOPED_TRACE(malformed.What);
		ASSERT_LT(malformed.Offset, header.size());
		std::vector<std::vector<uint8>> chunks = texture.Chunks;
		chunks[0][malformed.Offset] ^= malformed.Xor;
		const SDriveResult result = driver.Load(
			GetTextureAssetType(), chunks, SAssetId { TextureId.Guid, ++subId }, EAssetTypeIndex::Texture,
			reflect::InvalidTypeId, reflect::InvalidTypeId);
		EXPECT_EQ(result.Decode, EDecodeResult::Failed);
		EXPECT_EQ(result.ErrorCode, ExpectedFailure);
		EXPECT_FALSE(result.ErrorText.IsEmpty());
	}

	struct SChunkCase
	{
		const char* What;
		std::vector<std::vector<uint8>> Chunks;
		const char* Says;
	};
	std::vector<SChunkCase> chunkCases;
	{
		SChunkCase missing { "a bulk chunk missing", texture.Chunks, "2 bulk chunk(s) were read, its header names 3" };
		missing.Chunks.pop_back();
		chunkCases.push_back(std::move(missing));
		SChunkCase extra { "one chunk too many", texture.Chunks, "4 bulk chunk(s) were read, its header names 3" };
		extra.Chunks.push_back(std::vector<uint8>(16u, 0u));
		chunkCases.push_back(std::move(extra));
		SChunkCase shortChunk { "a bulk chunk one byte short", texture.Chunks, "bulk chunk 2 holds" };
		shortChunk.Chunks[2].pop_back();
		chunkCases.push_back(std::move(shortChunk));
		SChunkCase noHeader { "no header chunk", {}, "no header chunk" };
		noHeader.Chunks.push_back({});
		chunkCases.push_back(std::move(noHeader));
	}
	for (const SChunkCase& malformed : chunkCases)
	{
		SCOPED_TRACE(malformed.What);
		const SDriveResult result = driver.Load(
			GetTextureAssetType(), malformed.Chunks, SAssetId { TextureId.Guid, ++subId }, EAssetTypeIndex::Texture,
			reflect::InvalidTypeId, reflect::InvalidTypeId);
		EXPECT_EQ(result.Decode, EDecodeResult::Failed);
		EXPECT_EQ(result.ErrorCode, ExpectedFailure);
		EXPECT_TRUE(result.ErrorText.Contains(malformed.Says)) << result.ErrorText.CStr();
	}
	EXPECT_TRUE(pool.Admits.empty()) << "nothing refused reaches the pool";

	// The unmodified chunks still load: every refusal above was its field's.
	const SDriveResult good = driver.Load(
		GetTextureAssetType(), texture.Chunks, SAssetId { TextureId.Guid, ++subId }, EAssetTypeIndex::Texture,
		reflect::InvalidTypeId, reflect::InvalidTypeId);
	EXPECT_EQ(good.Finalize, EFinalizeResult::Done) << good.ErrorText.CStr();
	pool.Admits.clear();
}

TEST(TextureTypeTest, WithNoPoolInstalledFinalizeFailsAndUnloadTouchesNoPool)
{
	FRT_TEST_MEMORY_POOL();
	CTypeDriver driver;
	const SSyntheticTexture texture = MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Linear, 9u);
	ASSERT_EQ(GetInstalledTexturePool(), nullptr);
	EXPECT_EQ(GetTextureAssetType().GetPool(), nullptr);
	const SDriveResult refused = driver.Load(
		GetTextureAssetType(), texture.Chunks, TextureId, EAssetTypeIndex::Texture, reflect::InvalidTypeId,
		reflect::InvalidTypeId);
	EXPECT_EQ(refused.Decode, EDecodeResult::Ok) << "decoding needs no pool";
	EXPECT_EQ(refused.Finalize, EFinalizeResult::Failed);
	EXPECT_EQ(refused.ErrorCode, ExpectedFailure);
	EXPECT_EQ(refused.ErrorText, FString("frt.Texture has no GPU pool in this host"));

	// Loaded while a pool was installed, unloaded after the detach removed it: nothing is told (decision 16).
	CRecordingPool pool;
	void* payload = nullptr;
	HAsset slot;
	{
		CScopedTexturePool installed(pool);
		EXPECT_EQ(GetTextureAssetType().GetPool(), &pool);
		SDriveResult loaded;
		slot = MakeSlot(driver, 1u);
		payload = FinalizeFor(driver, texture, slot, slot, loaded);
		ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();
	}
	ASSERT_EQ(GetInstalledTexturePool(), nullptr);
	SUnloadContext context = UnloadContext(slot, slot, false);
	GetTextureAssetType().Unload(payload, context);
	EXPECT_TRUE(pool.Removes.empty());
	EXPECT_TRUE(pool.Cancels.empty());
	EXPECT_EQ(driver.Table.GetResidentBytes(slot, GpuTexturesColumn), 0u);
	pool.Admits.clear();
}

TEST(TextureTypeTest, UnloadRemovesItsOwnSlotsTextureCancelsAnUnswappedShadowsAndLeavesASwapsOldOneToThePool)
{
	FRT_TEST_MEMORY_POOL();
	CRecordingPool pool;
	CScopedTexturePool installed(pool);
	CTypeDriver driver;
	const SSyntheticTexture smallTexture = MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 1u);
	const SSyntheticTexture large = MakeSyntheticTexture(256u, 128u, 0u, ETextureColorSpace::Srgb, 2u);
	const HAsset owner = MakeSlot(driver, 1u);
	const HAsset shadow = MakeSlot(driver, 2u);

	// A shadow's payload is admitted for its owner (decision 19), and charged to the shadow's own slot.
	SDriveResult result;
	void* const old = FinalizeFor(driver, smallTexture, owner, owner, result);
	ASSERT_NE(old, nullptr) << result.ErrorText.CStr();
	void* const fresh = FinalizeFor(driver, large, shadow, owner, result);
	ASSERT_NE(fresh, nullptr) << result.ErrorText.CStr();
	ASSERT_EQ(pool.Admits.size(), 2u);
	EXPECT_EQ(pool.Admits[1].Owner, owner) << "the shadow finalizes for its owner";
	EXPECT_EQ(driver.Table.GetResidentBytes(shadow, GpuTexturesColumn), large.Plan.FootprintBytes);

	// A shadow unloaded unswapped: the owner's queued replacement is cancelled, nothing removed.
	SUnloadContext unswapped = UnloadContext(shadow, owner, false);
	GetTextureAssetType().Unload(fresh, unswapped);
	EXPECT_EQ(pool.Cancels, std::vector<HAsset>({ owner }));
	EXPECT_TRUE(pool.Removes.empty());
	EXPECT_EQ(driver.Table.GetResidentBytes(shadow, GpuTexturesColumn), 0u);

	// A swap: the slot holds the new payload, the old one unloads bSwapped - the pool is told nothing (it releases the old
	// texture when the new one publishes), and the column holds the new payload's charge.
	void* const swappedIn = FinalizeFor(driver, large, shadow, owner, result);
	ASSERT_NE(swappedIn, nullptr);
	driver.Table.SetPayload(owner, swappedIn);
	SUnloadContext swapped = UnloadContext(owner, owner, true);
	GetTextureAssetType().Unload(old, swapped);
	EXPECT_EQ(pool.Cancels.size(), 1u);
	EXPECT_TRUE(pool.Removes.empty());
	EXPECT_EQ(driver.Table.GetResidentBytes(owner, GpuTexturesColumn), large.Plan.FootprintBytes);

	// The slot's own payload: Remove.
	SUnloadContext own = UnloadContext(owner, owner, false);
	GetTextureAssetType().Unload(swappedIn, own);
	EXPECT_EQ(pool.Removes, std::vector<HAsset>({ owner }));
	EXPECT_EQ(driver.Table.GetResidentBytes(owner, GpuTexturesColumn), 0u);
	pool.Admits.clear();
}

TEST(TextureTypeTest, ThePlaceholdersAreEmptyTexturesAndFrtTextureRegistersWithThisLoader)
{
	for (const EPlaceholder kind : { EPlaceholder::Loading, EPlaceholder::Failed })
	{
		const auto* const placeholder = static_cast<const graphics::STexture*>(
			GetTextureAssetType().GetPlaceholder(kind, reflect::InvalidTypeId, reflect::InvalidTypeId));
		ASSERT_NE(placeholder, nullptr);
		EXPECT_EQ(placeholder->Width, 0u);
		EXPECT_EQ(placeholder->MipCount, 0u);
		EXPECT_EQ(placeholder->FootprintBytes, 0u);
		EXPECT_EQ(placeholder->MeanColor[0], 1.0f);
		EXPECT_EQ(placeholder->MeanColor[3], 1.0f);
	}
	EXPECT_EQ(GetTextureAssetType().GetReloadCost(nullptr), 0u);
	const SAssetTypeEntry& entry = CAssetTypeRegistry::Get().Get(EAssetTypeIndex::Texture);
	EXPECT_EQ(entry.Runtime, &GetTextureAssetType());
	EXPECT_EQ(entry.Name, FStringView("frt.Texture"));
	EXPECT_EQ(entry.TypeVersion, TextureTypeVersion);
	EXPECT_EQ(GetTextureAssetType().GetInfo().Runtime, &GetTextureAssetType());
}
