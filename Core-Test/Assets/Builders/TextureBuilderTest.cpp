// The Texture builder (Assets/Pipeline/Builders/TextureBuilder.h; AssetManager-Design §7.3, §7.4, §7.11, §7.13, §11.3, §17
// R3; M8 decisions 22, 23, 26, 47; piece K8b). Driven directly through a build context of its own, invariants:
// - the builder is Texture: bucket Texture, facet Rhi, bNeedsRhi, deterministic, thread-safe, cache Store, its
//   BuilderVersions.inl row's GUID, a Core builder of the registry in dev builds (none in Release);
// - in each colour space the outputs are Header, then the plan's chunks in chunk order (Mip<k>, Mip<k>Band<b>, Tail),
//   every bulk value a GpuTexture destination of exactly its footprint total; each chunk is the kernel's tight mips laid
//   out at the footprints' offsets and pitches with every padding byte zero (re-laid here row by row); the header's
//   payload is the kernel's facts: format, space, size, mip count, the mean colour's four bit patterns, the tight and
//   footprint totals;
// - a 2049x2048 TGA's mip 0 is two bands of whole rows (the most that fit 16 MiB, then the rest) that reassemble it; a 64x64
//   image is a Header and a Tail only; MaxSize 512 on a 1024x1024 image starts at the chain's 512x512 mip and keeps the
//   full chain's mean; Mips None keeps mip 0 alone and the full chain's mean;
// - a setting the schema should not let through, an undecodable image, an image past 16384 texels on a side and a
//   sub-asset that is no variant each fail with one BUILD001 (FieldPath the setting where one is at fault); an image past
//   the limit that MaxSize leaves at its own size is refused before the kernel makes its mips, and one MaxSize cuts to fit
//   builds; IsCancelled is polled between chunks, and a cancel at any poll returns Cancelled;
// - the key schema is frozen (§7.4, a golden): ColorSpace Enum (baseline Srgb), Compression Enum (None), MaxSize I64 (0),
//   Mips Enum (Box), each left out at its baseline; Variants never; and the KeyBlob part the builder decides is a golden
//   carrying the row's GUID;
// - a value built in Debug and one built in Development are byte-identical: every output of a fixed image in each space
//   hashes to one committed BLAKE3-160 in both configurations' suites (the DDC is shared between them).
// Through the real build service over a scratch project (non-ASCII paths), a DDC of its own and the builder's runs
// counted per step, in the suite TextureBuildServiceTest (gtest keeps a fixture's cases in a suite of their own, as M7's
// MaterialBuildServiceTest beside MaterialBuilderTest; so a gate list names both suites, and the brief's
// TextureBuilderTest.AWarmTextureStepIsAMainThreadStateHitWithNoSourceRead is TextureBuildServiceTest's):
// - cached equals direct (§17 R3): every value the service stores, read back from the DDC, is byte for byte the builder's
//   direct output, for the image and its variant:Linear and variant:Normal sub-assets, and the mips laid out in them are
//   the kernel's in each space;
// - a variant builds the same mip 0 bytes as its image, stored once (one content-addressed value file both records name),
//   and its own mips;
// - the key changes with ColorSpace, Mips, MaxSize, the label, the builder's GUID and the source, and not with Variants or
//   an unrelated file; a variant step's space is keyed by its Label while its Settings record holds the file's ColorSpace
//   (WriteKeySettings sees the file's settings alone); two checkouts' copies of one image key alike and the second is a
//   DDC hit;
// - Win64-Headless builds nothing (bNeedsRhi): the step fails naming the target, the builder never runs, the DDC is not
//   written;
// - a warm texture step is a main-thread state hit (decision 25's fast path admits the real builder): over an owner's
//   BuildState, a new owner and a read-only run each publish an image with settings off their baselines and its variant
//   from Ensure itself, StateHits +1 a step and WorkerStateHits +0, with no source read (the hook counts 0), no image
//   decoded, no DDC read and nothing appended;
// - `assets build --determinism-check` (EBuildCheck::Determinism) and -Ddc:Verify=100 over four images (PNG, TGA, BMP and
//   a committed JPEG) report no BUILD002.
// M9c (piece X, decisions 9-11, 46): the builder's input.
// - HasTranslate false keeps ReadSource: every direct case above builds through a context that counts an intermediate read
//   as another input, and none is made;
// - a record with a Translate step builds its translated image, never its source: `Image` with the record's settings for the
//   image and its variants (a Krita record's), `Image:<label>` for an `image:<label>` sub-asset, in the header's space with
//   the Texture defaults whatever the record's settings (an embedded image); an intermediate not ready is NeedInputs, a missing
//   one fails with one uncoded consequence, one that is no translated image with BUILD001; the step's label is the mount
//   path's suffix whose id is the asset's, so a label or a file name holding '#' (`image:#0`, `image:Albedo#2`) and an image
//   renamed in its meta (an older label's id) each read their own `Image:<label>` (the cross-piece fix texture-1);
// - a PSD source decodes through the PSD reader (the bytes a PNG of the same texels builds), and a composite the reader refuses
//   fails with IMP011;
// - through the service: a Krita record's image and variant steps give exactly the bytes a `.png` record of the same PNG and
//   settings gives; a Krita save that keeps the PNG's bytes translates again and rebuilds no texture (the early cutoff), one
//   that changes them rebuilds both; a PSD record's values are a PNG record's of the same texels.
// The builder is dev-only (Release registers none): every case that builds skips in Release; the info case runs
// everywhere. Each case takes at most 0.4 s in Development and 0.9 s in Debug (the bands' 2049x2048 image, 0.8 s).
#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "../DccFixtures.h"
#include "Assets/Rules/RulesTestUtils.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/BuilderGuard.h"
#include "Assets/BuildState.h"
#include "Assets/BuildSystem.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/KeyWriter.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/TextureBuilder.h"
#include "Assets/Pipeline/Builders/TextureKernel.h"
#include "Assets/Pipeline/Builders/TranslatedImage.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Types/TextureTypes.h"
#include "BuildConfig.h"
#include "EnginePaths.h"
#include "Hash/Compression.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"

using namespace frt;
using namespace frt::assets;


namespace
{
#if !FRT_WITH_DEV_TOOLS
#define FRT_SKIP_WITHOUT_DEV_TOOLS() GTEST_SKIP() << "the Texture builder is dev-only: Release builds no asset"
#else
#define FRT_SKIP_WITHOUT_DEV_TOOLS() (void)0
#endif

// The Texture row's GUID (Assets/BuilderVersions.inl): a change of what the builder makes comes with a new one.
constexpr FStringLiteral TextureRowGuid = "97c55672ccb7450b812573632a121d46";

constexpr ETextureColorSpace Spaces[] = {
	ETextureColorSpace::Srgb, ETextureColorSpace::Linear, ETextureColorSpace::Normal
};


// ---------------- Images, written by the test ----------------

// Width x Height RGBA8 texels of a fixed pseudo-random pattern (an LCG: the same bytes on every machine), alpha included,
// so no space's filter is a copy and zstd saves nothing on them.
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

void AppendLe (std::vector<uint8>& Out, uint32 Value, uint32 Bytes)
{
	for (uint32 i = 0u; i < Bytes; ++i)
	{
		Out.push_back(static_cast<uint8>(Value >> (8u * i)));
	}
}

// An RGBA PNG of Texels (8 bits a channel, no interlace): one IDAT of stored deflate blocks, the CRCs and the Adler-32
// written, so stb_image decodes it exactly to Texels.
std::vector<uint8> MakePng (uint32 Width, uint32 Height, std::span<const uint8> Texels)
{
	std::vector<uint8> raw;
	raw.reserve(static_cast<size_t>(Height) * (Width * 4u + 1u));
	for (uint32 y = 0u; y < Height; ++y)
	{
		raw.push_back(0u);   // filter: none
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
	for (size_t at = 0u; at < raw.size() || at == 0u;)
	{
		const uint32 length = static_cast<uint32>((std::min)(raw.size() - at, size_t { 65535u }));
		zlib.push_back(at + length == raw.size() ? 1u : 0u);
		AppendLe(zlib, length, 2u);
		AppendLe(zlib, ~length & 0xFFFFu, 2u);
		zlib.insert(
			zlib.end(), raw.begin() + static_cast<ptrdiff_t>(at), raw.begin() + static_cast<ptrdiff_t>(at + length));
		at += length;
		if (length == 0u)
		{
			break;
		}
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

// An uncompressed 32-bit TGA of Texels, rows top to bottom (image descriptor: 8 alpha bits, top-left origin).
std::vector<uint8> MakeTga (uint32 Width, uint32 Height, std::span<const uint8> Texels)
{
	std::vector<uint8> tga = { 0u, 0u, 2u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
	AppendLe(tga, Width, 2u);
	AppendLe(tga, Height, 2u);
	tga.push_back(32u);
	tga.push_back(0x28u);
	const size_t header = tga.size();
	tga.resize(header + Texels.size());
	uint8* out = tga.data() + header;
	for (size_t i = 0u; i < Texels.size(); i += 4u)
	{
		out[i] = Texels[i + 2u];   // BGRA
		out[i + 1u] = Texels[i + 1u];
		out[i + 2u] = Texels[i];
		out[i + 3u] = Texels[i + 3u];
	}
	return tga;
}

// A 24-bit BMP of Texels' colour (rows bottom to top, padded to 4 bytes; stb_image gives alpha 255).
std::vector<uint8> MakeBmp (uint32 Width, uint32 Height, std::span<const uint8> Texels)
{
	const uint32 rowBytes = (Width * 3u + 3u) & ~3u;
	std::vector<uint8> bmp = { 'B', 'M' };
	AppendLe(bmp, 54u + rowBytes * Height, 4u);
	AppendLe(bmp, 0u, 4u);
	AppendLe(bmp, 54u, 4u);
	AppendLe(bmp, 40u, 4u);
	AppendLe(bmp, Width, 4u);
	AppendLe(bmp, Height, 4u);
	AppendLe(bmp, 1u, 2u);
	AppendLe(bmp, 24u, 2u);
	AppendLe(bmp, 0u, 4u);
	AppendLe(bmp, rowBytes * Height, 4u);
	AppendLe(bmp, 2835u, 4u);
	AppendLe(bmp, 2835u, 4u);
	AppendLe(bmp, 0u, 4u);
	AppendLe(bmp, 0u, 4u);
	for (uint32 y = Height; y-- > 0u;)
	{
		const size_t start = bmp.size();
		for (uint32 x = 0u; x < Width; ++x)
		{
			const uint8* texel = Texels.data() + (static_cast<size_t>(y) * Width + x) * 4u;
			bmp.insert(bmp.end(), { texel[2], texel[1], texel[0] });
		}
		bmp.resize(start + rowBytes, 0u);
	}
	return bmp;
}

std::vector<uint8> NoisePng (uint32 Width, uint32 Height, uint32 Seed)
{
	return MakePng(Width, Height, MakeNoise(Width, Height, Seed));
}


// ---------------- The builder, driven directly ----------------

// frt.TextureSettings resolved as the rules engine resolves them: every field at its default, then Overrides.
SResolvedSettings MakeSettings (std::initializer_list<std::pair<FStringView, FStringView>> Overrides = {})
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
		value.Text = settings.Table->Fields[field].Default;
		for (const auto& [name, text] : Overrides)
		{
			if (settings.Table->Fields[field].Name == name)
			{
				value.Text = FString(text);
			}
		}
		settings.Values.push_back(std::move(value));
	}
	return settings;
}

SResolvedSettings SpaceSettings (ETextureColorSpace Space)
{
	return MakeSettings({ { "ColorSpace", GetTextureColorSpaceName(Space) } });
}


// A build context over Source for the asset at MountPath (a `#label` suffix and a SubId for a sub-asset), recording what
// the builder reads; IsCancelled answers true from poll CancelAfter + 1 on (never when negative).
class CTextureContext final : public IBuildContext
{
public:
	CTextureContext (std::vector<uint8> InSource, FStringView Label = FStringView())
		: Source(std::move(InSource))
		, Path(
			Label.IsEmpty()
				? FString("/Project/Текстури/Камінь.png")
				: FString::Format("/Project/Текстури/Камінь.png#{}", Label))
	{
		Asset.Id =
			SAssetId { *SGuid::Parse("0a1b2c3d4e5f4a6b8c7d9e0f1a2b3c4d"), Label.IsEmpty() ? 0u : MakeSubId(Label) };
		Asset.Id64 = MakeAssetId64(Asset.Id);
		Asset.MountPath = Path.View();
		Asset.AssetType = EAssetTypeIndex::Texture;
	}

	virtual std::span<const uint8> ReadSource () override
	{
		++SourceReads;
		return Source;
	}

	virtual EInputResult ReadInputFile (FStringView, std::vector<uint8>&) override
	{
		++OtherInputs;
		return EInputResult::Missing;
	}

	virtual EInputResult GetUpstream (const SAssetId&, FStringView, SBlobView&) override
	{
		++OtherInputs;
		return EInputResult::Missing;
	}

	virtual EInputResult GetConfig (FStringView, FStringView, FString&) override
	{
		++OtherInputs;
		return EInputResult::Missing;
	}

	virtual reflect::TypeId GetType (FStringView) override
	{
		++OtherInputs;
		return reflect::InvalidTypeId;
	}

	virtual SAssetId ResolvePath (FStringView, FStringView) override
	{
		++OtherInputs;
		return SAssetId {};
	}

	virtual uint32 AddReference (const SAssetId&, EDepFlags, FStringView) override
	{
		++OtherInputs;
		return 0u;
	}

	virtual bool PeekForValidation (FStringView, std::vector<uint8>&) override
	{
		++OtherInputs;
		return false;
	}

	virtual void* AllocScratch (size_t, size_t) override { return nullptr; }
	virtual const STargetView& GetTarget () const override { return Target; }
	virtual void Report (const SDiagnostic& Diagnostic) override { Diagnostics.push_back(Diagnostic); }

	virtual bool IsCancelled () const override
	{
		++Polls;
		return CancelAfter >= 0 && Polls > static_cast<uint32>(CancelAfter);
	}

	virtual const SBuildAssetInfo& GetAsset () const override { return Asset; }

	// M9a's appended members (AssetBuilder.h): this fake has no Translate step and no SubAssets.Remap. M9c (decision 11): a
	// builder whose record has no Translate step never asks for an intermediate, so a call counts as another input.
	virtual EInputResult GetIntermediate (FStringView /*Value*/, SBlobView& Out) override
	{
		++OtherInputs;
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

	std::vector<uint8> Source;
	FString Path;
	SBuildAssetInfo Asset;
	STargetView Target { "D3D12", "Win64-D3D12" };
	std::vector<SDiagnostic> Diagnostics;
	uint32 SourceReads = 0u;
	uint32 OtherInputs = 0u;
	mutable uint32 Polls = 0u;
	int32 CancelAfter = -1;
};


struct SDirect
{
	EBuildResult Result = EBuildResult::Failed;
	SBuildOutputs Out;
	std::vector<SDiagnostic> Diagnostics;
};


SDirect BuildDirect (std::vector<uint8> Source, const SResolvedSettings& Settings, FStringView Label = FStringView())
{
	CTextureContext context(std::move(Source), Label);
	SDirect direct;
	direct.Result = GetTextureBuilder().Build(context, Settings, direct.Out);
	direct.Diagnostics = context.Diagnostics;
	EXPECT_LE(context.SourceReads, 1u) << "the source is read once at most";
	EXPECT_EQ(context.OtherInputs, 0u) << "a texture reads its source only";
	return direct;
}

FString Describe (const std::vector<SDiagnostic>& Diagnostics)
{
	FString text;
	for (const SDiagnostic& diagnostic : Diagnostics)
	{
		text.AppendFormat(
			"\n  [{}] {} {}: {}", FormatDiagnosticCode(diagnostic.Code), diagnostic.Subject, diagnostic.FieldPath,
			diagnostic.Message);
	}
	return text;
}

// The kernel's mips of an image file (decode, then BuildTextureMips): the bytes the builder must lay out.
STextureMips KernelMips (std::span<const uint8> File, ETextureColorSpace Space, const STextureMipOptions& Options = {})
{
	STextureImage image;
	FString error;
	EXPECT_TRUE(DecodeTextureImage(File, image, error)) << error.CStr();
	STextureMips mips;
	EXPECT_TRUE(BuildTextureMips(image, Space, Options, mips));
	return mips;
}

std::vector<uint32> BitsOf (const float (&Color)[4])
{
	return {
		std::bit_cast<uint32>(Color[0]), std::bit_cast<uint32>(Color[1]), std::bit_cast<uint32>(Color[2]),
		std::bit_cast<uint32>(Color[3])
	};
}

/**
 * Chunk's bytes laid out by the test itself from the kernel's tight mips: a buffer of its RawSize, zero, and each mip's rows
 * (a band's rows) copied to the footprint's offset at its pitch (ComputeTextureFootprints gives offsets and pitches; the WARP
 * test proves them D3D12's). What the builder's value must equal byte for byte, padding included.
 */
std::vector<uint8> LayOut (
	const STexturePlan& Plan,
	const STextureChunk& Chunk,
	const std::vector<std::vector<uint8>>& Tight)
{
	std::vector<uint8> out(static_cast<size_t>(Chunk.RawSize), 0u);
	std::vector<STextureFootprint> footprints(Chunk.MipCount);
	(void)ComputeTextureFootprints(Plan.Width, Plan.Height, Chunk.Mip, Chunk.MipCount, footprints);
	for (uint32 i = 0u; i < Chunk.MipCount; ++i)
	{
		const STextureFootprint& footprint = footprints[i];
		const uint32 first = Chunk.Kind == ETextureChunkKind::Band ? Chunk.FirstRow : 0u;
		const uint32 rows = Chunk.Kind == ETextureChunkKind::Band ? Chunk.RowCount : footprint.RowCount;
		for (uint32 row = 0u; row < rows; ++row)
		{
			const size_t at = static_cast<size_t>(footprint.Offset) + static_cast<size_t>(row) * footprint.RowPitch;
			if (at + footprint.RowBytes > out.size())
			{
				ADD_FAILURE() << "row " << row << " of mip " << Chunk.Mip + i << " lies past the chunk's " << out.size()
					<< " bytes";
				return out;
			}
			std::memcpy(
				out.data() + at, Tight[Chunk.Mip + i].data() + static_cast<size_t>(first + row) * footprint.RowBytes,
				footprint.RowBytes);
		}
	}
	return out;
}

/**
 * Checks Values (Header, then the chunk values, in order: a direct build's or the DDC's) against the kernel's Mips in Space:
 * the names (when Names is given), the header's payload, every chunk's size and bytes (LayOut), and each mip taken back out
 * of the layout (ReadTextureMipTight). Returns the plan.
 */
STexturePlan ExpectTexture (
	std::span<const std::vector<uint8>> Values,
	const std::vector<FString>* Names,
	const STextureMips& Mips,
	ETextureColorSpace Space)
{
	STexturePlan plan;
	EXPECT_TRUE(PlanTextureChunks(Mips.Width, Mips.Height, static_cast<uint32>(Mips.Mips.size()), plan));
	if (Values.size() != plan.Chunks.size() + 1u)
	{
		ADD_FAILURE() << Values.size() << " values, not the Header and " << plan.Chunks.size() << " chunks";
		return plan;
	}
	SCookedTexture header;
	FString error;
	EXPECT_TRUE(ReadCookedTextureHeader(Values[0], header, error)) << error.CStr();
	EXPECT_EQ(header.Format, ETextureFormat::Rgba8Unorm);
	EXPECT_EQ(header.ColorSpace, Space);
	EXPECT_EQ(header.Width, Mips.Width);
	EXPECT_EQ(header.Height, Mips.Height);
	EXPECT_EQ(header.GetMipCount(), Mips.Mips.size());
	EXPECT_EQ(header.ArraySize, 1u);
	EXPECT_EQ(
		std::vector<uint32>(std::begin(header.MeanColorBits), std::end(header.MeanColorBits)), BitsOf(Mips.MeanColor))
		<< "the mean colour's bits are the kernel's";
	uint64 tight = 0u;
	for (const std::vector<uint8>& mip : Mips.Mips)
	{
		tight += mip.size();
	}
	EXPECT_EQ(header.TightBytes, tight);
	EXPECT_EQ(
		header.FootprintBytes,
		ComputeTextureFootprints(Mips.Width, Mips.Height, 0u, static_cast<uint32>(Mips.Mips.size()), {}));
	std::vector<std::span<const uint8>> bulk;
	for (size_t i = 0u; i < plan.Chunks.size(); ++i)
	{
		const STextureChunk& chunk = plan.Chunks[i];
		const std::vector<uint8>& value = Values[i + 1u];
		if (Names != nullptr)
		{
			EXPECT_EQ((*Names)[i + 1u], GetTextureChunkName(chunk));
		}
		EXPECT_EQ(value.size(), chunk.RawSize)
			<< GetTextureChunkName(chunk).CStr() << ": a chunk is its footprint total";
		EXPECT_LE(value.size(), TextureChunkMaxBytes);
		EXPECT_TRUE(value == LayOut(plan, chunk, Mips.Mips))
			<< GetTextureChunkName(chunk).CStr() << ": not the kernel's rows at the footprints, padding zero";
		bulk.emplace_back(value);
	}
	for (uint32 mip = 0u; mip < plan.MipCount; ++mip)
	{
		std::vector<uint8> back;
		EXPECT_TRUE(ReadTextureMipTight(plan, mip, bulk, back));
		EXPECT_TRUE(back == Mips.Mips[mip]) << "mip " << mip << " taken out of the layout is not the kernel's";
	}
	return plan;
}

std::vector<std::vector<uint8>> ValuesOf (const SBuildOutputs& Out)
{
	std::vector<std::vector<uint8>> values;
	for (const SBuildOutputValue& value : Out.Values)
	{
		values.push_back(value.Bytes);
	}
	return values;
}

std::vector<FString> NamesOf (const SBuildOutputs& Out)
{
	std::vector<FString> names;
	for (const SBuildOutputValue& value : Out.Values)
	{
		names.push_back(value.Name);
	}
	return names;
}


// ---------------- A KeyBlob read back (the format of Assets/KeyWriter.h) ----------------


struct SKeyField
{
	FString Path;   // "Settings.ColorSpace"
	EKeyFieldType Type = EKeyFieldType::Str;
	std::vector<uint8> Value;   // after any length prefix; empty for a record
};


bool ReadVarint (std::span<const uint8> Bytes, size_t& Position, uint64& Out)
{
	Out = 0u;
	for (uint32 shift = 0u; shift < 64u && Position < Bytes.size(); shift += 7u)
	{
		const uint8 byte = Bytes[Position++];
		Out |= static_cast<uint64>(byte & 0x7Fu) << shift;
		if ((byte & 0x80u) == 0u)
		{
			return true;
		}
	}
	return false;
}

bool DecodeRecord (std::span<const uint8> Bytes, size_t& Position, FStringView Prefix, std::vector<SKeyField>& Out)
{
	uint64 count = 0u;
	if (!ReadVarint(Bytes, Position, count))
	{
		return false;
	}
	for (uint64 i = 0u; i < count; ++i)
	{
		if (Position >= Bytes.size())
		{
			return false;
		}
		SKeyField field;
		field.Type = static_cast<EKeyFieldType>(Bytes[Position++]);
		uint64 nameLength = 0u;
		if (!ReadVarint(Bytes, Position, nameLength) || Position + nameLength > Bytes.size())
		{
			return false;
		}
		const FStringView name(reinterpret_cast<const char*>(Bytes.data() + Position), static_cast<uint32>(nameLength));
		Position += static_cast<size_t>(nameLength);
		field.Path = Prefix.IsEmpty() ? FString(name) : FString::Format("{}.{}", Prefix, name);
		uint64 size = 0u;
		switch (field.Type)
		{
			case EKeyFieldType::Str:
			case EKeyFieldType::Enum:
			case EKeyFieldType::Bytes:
				if (!ReadVarint(Bytes, Position, size))
				{
					return false;
				}
				break;
			case EKeyFieldType::Guid: size = 16u; break;
			case EKeyFieldType::Hash160: size = 20u; break;
			case EKeyFieldType::U64:
			case EKeyFieldType::I64:
			case EKeyFieldType::F64: size = 8u; break;
			case EKeyFieldType::F32: size = 4u; break;
			case EKeyFieldType::Bool: size = 1u; break;
			case EKeyFieldType::Record:
			{
				const FString path = field.Path;
				Out.push_back(std::move(field));
				if (!DecodeRecord(Bytes, Position, path.View(), Out))
				{
					return false;
				}
				continue;
			}
			default: return false;
		}
		if (Position + size > Bytes.size())
		{
			return false;
		}
		field.Value.assign(
			Bytes.begin() + static_cast<ptrdiff_t>(Position), Bytes.begin() + static_cast<ptrdiff_t>(Position + size));
		Position += static_cast<size_t>(size);
		Out.push_back(std::move(field));
	}
	return true;
}

std::vector<SKeyField> DecodeKeyBlob (std::span<const uint8> Blob)
{
	std::vector<SKeyField> fields;
	size_t position = 0u;
	EXPECT_TRUE(DecodeRecord(Blob, position, FStringView(), fields) && position == Blob.size()) << "not a KeyBlob";
	return fields;
}

FStringLiteral TypeName (EKeyFieldType Type)
{
	switch (Type)
	{
		case EKeyFieldType::Str: return "Str";
		case EKeyFieldType::Guid: return "Guid";
		case EKeyFieldType::Record: return "Record";
		case EKeyFieldType::Hash160: return "Hash160";
		case EKeyFieldType::U64: return "U64";
		case EKeyFieldType::I64: return "I64";
		case EKeyFieldType::Bool: return "Bool";
		case EKeyFieldType::F32: return "F32";
		case EKeyFieldType::F64: return "F64";
		case EKeyFieldType::Enum: return "Enum";
		case EKeyFieldType::Bytes: return "Bytes";
	}
	return "?";
}

// "<path> <type>" of every field, in blob order; a Str's or an Enum's value after '='.
std::vector<FString> DescribeFields (const std::vector<SKeyField>& Fields)
{
	std::vector<FString> lines;
	for (const SKeyField& field : Fields)
	{
		FString line = FString::Format("{} {}", field.Path, TypeName(field.Type));
		if (field.Type == EKeyFieldType::Str || field.Type == EKeyFieldType::Enum)
		{
			line.AppendFormat(
				"={}",
				FStringView(
					reinterpret_cast<const char*>(field.Value.data()), static_cast<uint32>(field.Value.size())));
		}
		lines.push_back(std::move(line));
	}
	return lines;
}

// The Settings record WriteKeySettings writes for Settings, decoded.
std::vector<FString> KeySettingsOf (const SResolvedSettings& Settings)
{
	CKeyWriter key;
	GetTextureBuilder().WriteKeySettings(Settings, STargetView { "D3D12", "Win64-D3D12" }, key);
	FString error;
	const std::optional<std::vector<uint8>> blob = key.Finish(&error);
	EXPECT_TRUE(blob.has_value()) << error.CStr();
	return blob ? DescribeFields(DecodeKeyBlob(*blob)) : std::vector<FString> {};
}
}


// ---------------- The builder, directly ----------------

TEST(TextureBuilderTest, TheBuilderIsTextureFacetRhiDeterministicThreadSafeStoreAndCarriesItsRowsVersion)
{
	const SAssetBuilderInfo& info = GetTextureBuilder().GetInfo();
	EXPECT_EQ(FStringView(info.Name), FStringView("Texture"));
	EXPECT_EQ(FStringView(info.Bucket), FStringView("Texture"));
	EXPECT_EQ(info.Facet, ETargetFacet::Rhi);
	EXPECT_TRUE(info.bNeedsRhi);
	EXPECT_TRUE(info.bDeterministic);
	EXPECT_TRUE(info.bThreadSafe);
	EXPECT_EQ(info.Cache, ECachePolicy::Store);
	const SBuilderInfo* const row = FindBuilder(TextureBuilderName);
	ASSERT_NE(row, nullptr) << "Assets/BuilderVersions.inl has a Texture row";
	EXPECT_EQ(row->Version.ToString(), FStringView(TextureRowGuid));
	EXPECT_EQ(info.Version, row->Version);
	const std::optional<SRegisteredBuilder> registered = CBuilderRegistry::Get().Find(TextureBuilderName);
#if FRT_WITH_DEV_TOOLS
	ASSERT_TRUE(registered.has_value()) << "a Core builder of dev hosts";
	EXPECT_EQ(registered->Builder, &GetTextureBuilder());
	EXPECT_EQ(registered->Origin, EBuilderOrigin::Core);
#else
	EXPECT_FALSE(registered.has_value()) << "Release registers no builder";
#endif
}

// Decisions 22, 23: in each space, the Header then the chunks in chunk order, each the kernel's mips laid out with zero
// padding, every bulk value a GPU texture destination; the header's payload holds the kernel's facts.
TEST(TextureBuilderTest, EachSpacesChunksAreTheKernelsMipsInTheFootprintLayoutAndTheHeaderCarriesTheirFacts)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const std::vector<uint8> png = NoisePng(300u, 200u, 1u);
	for (const ETextureColorSpace space : Spaces)
	{
		SCOPED_TRACE(GetTextureColorSpaceName(space).ToStdString());
		const SDirect direct = BuildDirect(png, SpaceSettings(space));
		ASSERT_EQ(direct.Result, EBuildResult::Ok) << Describe(direct.Diagnostics).CStr();
		EXPECT_TRUE(direct.Diagnostics.empty()) << Describe(direct.Diagnostics).CStr();
		EXPECT_TRUE(direct.Out.Tags.empty()) << "no registry tag before M11 (decision 14)";
		const std::vector<FString> names = NamesOf(direct.Out);
		EXPECT_EQ(names, (std::vector<FString> { "Header", "Mip0", "Mip1", "Tail" }))
			<< "300x200: mips 0 and 1 have chunks of their own";
		ASSERT_FALSE(direct.Out.Values.empty());
		EXPECT_EQ(direct.Out.Values[0].Destination, EOutputDestination::Cpu);
		for (size_t i = 1u; i < direct.Out.Values.size(); ++i)
		{
			EXPECT_EQ(direct.Out.Values[i].Destination, EOutputDestination::GpuTexture) << names[i].CStr();
			EXPECT_FALSE(direct.Out.Values[i].bOptional) << names[i].CStr();
		}
		const std::vector<std::vector<uint8>> values = ValuesOf(direct.Out);
		const STexturePlan plan = ExpectTexture(values, &names, KernelMips(png, space), space);
		EXPECT_EQ(plan.MipCount, 9u);
	}
}

// Decision 23: a mip whose footprint passes 16 MiB is split into bands of whole rows - the most rows that fit one chunk,
// the last band the rest - and the bands' rows reassemble it; the mips below it keep their own chunks and the tail.
TEST(TextureBuilderTest, A2049x2048TgaGivesTwoBandsWhoseRowsReassembleTheMip)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	constexpr uint32 Width = 2049u;
	constexpr uint32 Height = 2048u;
	const std::vector<uint8> texels = MakeNoise(Width, Height, 2u);
	const std::vector<uint8> tga = MakeTga(Width, Height, texels);
	const SDirect direct = BuildDirect(tga, MakeSettings());
	ASSERT_EQ(direct.Result, EBuildResult::Ok) << Describe(direct.Diagnostics).CStr();
	const std::vector<FString> names = NamesOf(direct.Out);
	ASSERT_GE(names.size(), 4u);
	EXPECT_EQ(names[1], FStringView("Mip0Band0"));
	EXPECT_EQ(names[2], FStringView("Mip0Band1"));
	EXPECT_EQ(names[3], FStringView("Mip1"));
	EXPECT_EQ(names.back(), FStringView("Tail"));

	const uint32 rowBytes = Width * 4u;
	const uint32 pitch = (rowBytes + TexturePitchAlignment - 1u) / TexturePitchAlignment * TexturePitchAlignment;
	const uint32 rowsPerBand = (TextureChunkMaxBytes - rowBytes) / pitch + 1u;
	EXPECT_EQ(rowsPerBand, 1985u) << "8448-byte rows: 1985 fit 16 MiB";
	const std::vector<uint8>& band0 = direct.Out.Values[1].Bytes;
	const std::vector<uint8>& band1 = direct.Out.Values[2].Bytes;
	EXPECT_EQ(band0.size(), static_cast<size_t>(pitch) * (rowsPerBand - 1u) + rowBytes);
	EXPECT_LE(band0.size(), TextureChunkMaxBytes);
	EXPECT_EQ(band1.size(), static_cast<size_t>(pitch) * (Height - rowsPerBand - 1u) + rowBytes);
	// The bands' rows, in order, are the image's rows: mip 0 is the decoded texels.
	std::vector<uint8> reassembled;
	reassembled.reserve(texels.size());
	for (const auto& [band, rows] : { std::pair(&band0, rowsPerBand), std::pair(&band1, Height - rowsPerBand) })
	{
		for (uint32 row = 0u; row < rows; ++row)
		{
			const uint8* at = band->data() + static_cast<size_t>(row) * pitch;
			reassembled.insert(reassembled.end(), at, at + rowBytes);
			EXPECT_TRUE(
				row + 1u == rows || std::all_of(at + rowBytes, at + pitch, [] (uint8 Byte) { return Byte == 0u; }))
				<< "row padding zero";
		}
	}
	EXPECT_TRUE(reassembled == texels) << "the bands' rows reassemble mip 0";

	SCookedTexture header;
	FString error;
	ASSERT_TRUE(ReadCookedTextureHeader(direct.Out.Values[0].Bytes, header, error)) << error.CStr();
	EXPECT_EQ(header.Mips[0].BulkCount, 2u);
	EXPECT_EQ(header.Mips[0].RowsPerBand, rowsPerBand);
	EXPECT_EQ(header.Mips[0].FirstBulk, 0u);
	EXPECT_EQ(header.Mips[1].FirstBulk, 2u);
	(void)ExpectTexture(
		ValuesOf(direct.Out), &names, KernelMips(tga, ETextureColorSpace::Srgb), ETextureColorSpace::Srgb);
}

// Decision 23: every mip of a 64x64 image has a footprint under 64 KiB, so it is a Header and one Tail.
TEST(TextureBuilderTest, A64x64ImageIsAHeaderAndATailOnly)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const std::vector<uint8> png = NoisePng(64u, 64u, 3u);
	const SDirect direct = BuildDirect(png, MakeSettings());
	ASSERT_EQ(direct.Result, EBuildResult::Ok) << Describe(direct.Diagnostics).CStr();
	EXPECT_EQ(NamesOf(direct.Out), (std::vector<FString> { "Header", "Tail" }));
	ASSERT_EQ(direct.Out.Values.size(), 2u);
	EXPECT_EQ(direct.Out.Values[1].Bytes.size(), ComputeTextureFootprints(64u, 64u, 0u, 7u, {}));
	const std::vector<FString> names = NamesOf(direct.Out);
	(void)ExpectTexture(
		ValuesOf(direct.Out), &names, KernelMips(png, ETextureColorSpace::Srgb), ETextureColorSpace::Srgb);
}

// Decision 22: MaxSize drops whole top mips of the full box chain until mip 0 fits on both axes (no resize filter), so
// MaxSize 512 on 1024x1024 keeps the chain's 512x512 mip and everything below it, bytes unchanged; the mean colour is the
// full chain's. Mips None keeps mip 0 alone, with the full chain's mean too.
TEST(TextureBuilderTest, MaxSizeStartsAtTheChainsMipThatFitsAndMipsNoneKeepsMip0BothWithTheFullChainsMean)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const std::vector<uint8> png = NoisePng(1024u, 1024u, 4u);
	const STextureMips full = KernelMips(png, ETextureColorSpace::Srgb);
	ASSERT_EQ(full.Mips.size(), 11u);

	const SDirect cut = BuildDirect(png, MakeSettings({ { "MaxSize", "512" } }));
	ASSERT_EQ(cut.Result, EBuildResult::Ok) << Describe(cut.Diagnostics).CStr();
	SCookedTexture header;
	FString error;
	ASSERT_TRUE(ReadCookedTextureHeader(cut.Out.Values[0].Bytes, header, error)) << error.CStr();
	EXPECT_EQ(header.Width, 512u);
	EXPECT_EQ(header.Height, 512u);
	EXPECT_EQ(header.GetMipCount(), 10u);
	EXPECT_EQ(
		std::vector<uint32>(std::begin(header.MeanColorBits), std::end(header.MeanColorBits)), BitsOf(full.MeanColor));
	STextureMips expected;
	expected.Width = 512u;
	expected.Height = 512u;
	expected.Mips.assign(full.Mips.begin() + 1, full.Mips.end());
	std::copy(std::begin(full.MeanColor), std::end(full.MeanColor), std::begin(expected.MeanColor));
	const std::vector<FString> cutNames = NamesOf(cut.Out);
	(void)ExpectTexture(ValuesOf(cut.Out), &cutNames, expected, ETextureColorSpace::Srgb);

	// A limit a side already fits cuts nothing; a limit on one side cuts the chain until both fit.
	const SDirect same = BuildDirect(png, MakeSettings({ { "MaxSize", "1024" } }));
	ASSERT_EQ(same.Result, EBuildResult::Ok);
	ASSERT_TRUE(ReadCookedTextureHeader(same.Out.Values[0].Bytes, header, error)) << error.CStr();
	EXPECT_EQ(header.GetMipCount(), 11u);
	const SDirect cut100 = BuildDirect(png, MakeSettings({ { "MaxSize", "100" } }));
	ASSERT_EQ(cut100.Result, EBuildResult::Ok);
	ASSERT_TRUE(ReadCookedTextureHeader(cut100.Out.Values[0].Bytes, header, error)) << error.CStr();
	EXPECT_EQ(header.Width, 64u) << "1024 -> 512 -> 256 -> 128 -> 64: the first that fits 100";
	EXPECT_EQ(header.GetMipCount(), 7u);

	const SDirect one = BuildDirect(png, MakeSettings({ { "Mips", "None" } }));
	ASSERT_EQ(one.Result, EBuildResult::Ok) << Describe(one.Diagnostics).CStr();
	EXPECT_EQ(NamesOf(one.Out), (std::vector<FString> { "Header", "Mip0" }));
	ASSERT_TRUE(ReadCookedTextureHeader(one.Out.Values[0].Bytes, header, error)) << error.CStr();
	EXPECT_EQ(header.GetMipCount(), 1u);
	EXPECT_EQ(header.Width, 1024u);
	EXPECT_EQ(
		std::vector<uint32>(std::begin(header.MeanColorBits), std::end(header.MeanColorBits)), BitsOf(full.MeanColor))
		<< "the mean colour is the full chain's";
	STextureMips mip0;
	mip0.Width = 1024u;
	mip0.Height = 1024u;
	mip0.Mips.push_back(full.Mips[0]);
	std::copy(std::begin(full.MeanColor), std::end(full.MeanColor), std::begin(mip0.MeanColor));
	const std::vector<FString> oneNames = NamesOf(one.Out);
	(void)ExpectTexture(ValuesOf(one.Out), &oneNames, mip0, ETextureColorSpace::Srgb);
}

// A variant sub-asset (decision 26) builds in its label's space whatever the main ColorSpace is.
TEST(TextureBuilderTest, AVariantSubAssetBuildsInItsLabelsSpace)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const std::vector<uint8> png = NoisePng(300u, 200u, 5u);
	for (const ETextureColorSpace space : Spaces)
	{
		const SDirect direct = BuildDirect(png, SpaceSettings(ETextureColorSpace::Srgb), TextureVariantLabel(space));
		ASSERT_EQ(direct.Result, EBuildResult::Ok) << Describe(direct.Diagnostics).CStr();
		const SDirect main = BuildDirect(png, SpaceSettings(space));
		EXPECT_TRUE(ValuesOf(direct.Out) == ValuesOf(main.Out))
			<< TextureVariantLabel(space).ToStdString() << " builds as the main asset in that space";
	}
}

// Every failure is one BUILD001 on the asset, at the setting when a setting is at fault, and nothing else is reported.
TEST(TextureBuilderTest, BadSettingsAnUndecodableImageATooLargeImageAndAStrangeSubAssetEachFailWithOneBuild001)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const std::vector<uint8> png = NoisePng(16u, 16u, 6u);
	struct SCase
	{
		const char* What;
		std::vector<uint8> Source;
		SResolvedSettings Settings;
		FStringView Label;
		FStringView FieldPath;
		FStringView Message;
	};
	const SCase cases[] = {
		{
			"a negative MaxSize", png, MakeSettings({ { "MaxSize", "-1" } }), {}, "Settings.MaxSize",
			"MaxSize '-1' is no size"
		},
		{
			"an unknown Mips", png, MakeSettings({ { "Mips", "Kaiser" } }), {}, "Settings.Mips",
			"Mips 'Kaiser' is neither Box nor None"
		},
		{
			"an unknown Compression", png, MakeSettings({ { "Compression", "Bc7" } }), {}, "Settings.Compression",
			"Compression 'Bc7'"
		},
		{
			"an unknown ColorSpace", png, MakeSettings({ { "ColorSpace", "Purple" } }), {}, "Settings.ColorSpace",
			"ColorSpace 'Purple'"
		},
		{
			"bytes no image",
			{ 'n', 'o', 't', ' ', 'a', 'n', ' ', 'i', 'm', 'a', 'g', 'e' },
			MakeSettings(),
			{},
			"",
			"stb_image cannot decode the image"
		},
		{ "an empty file", {}, MakeSettings(), {}, "", "stb_image cannot decode 0 bytes" },
		{
			"16385 texels wide", MakeTga(16385u, 1u, MakeNoise(16385u, 1u, 7u)), MakeSettings(), {}, "",
			"larger than 16384 on a side"
		},
		{
			"a sub-asset of another label", png, MakeSettings(), "mesh:Other", "",
			"sub-asset 'mesh:Other' is no variant"
		},
	};
	for (const SCase& c : cases)
	{
		SCOPED_TRACE(c.What);
		const SDirect direct = BuildDirect(c.Source, c.Settings, c.Label);
		EXPECT_EQ(direct.Result, EBuildResult::Failed);
		ASSERT_EQ(direct.Diagnostics.size(), 1u) << Describe(direct.Diagnostics).CStr();
		const SDiagnostic& diagnostic = direct.Diagnostics[0];
		EXPECT_EQ(diagnostic.Code, Build001);
		EXPECT_EQ(diagnostic.Severity, ESeverity::Error);
		EXPECT_TRUE(diagnostic.Subject.View().StartsWith("/Project/Текстури/Камінь.png")) << diagnostic.Subject.CStr();
		EXPECT_EQ(diagnostic.FieldPath, c.FieldPath);
		EXPECT_TRUE(diagnostic.Message.Contains(c.Message)) << diagnostic.Message.CStr();
	}
}

// An image past 16384 texels on a side that MaxSize leaves at its own size (no limit, or one the image already fits) is
// refused right after its decode, before the kernel makes its mips: its last poll is the decode's, so a 20000x20000 source
// costs no mip chain (GBs) and no filtering for a refusal. One that MaxSize cuts below the limit builds from the cut mip.
TEST(TextureBuilderTest, ATooLargeImageFailsBeforeItsMipsUnlessMaxSizeCutsItToFit)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const std::vector<uint8> tga = MakeTga(16385u, 1u, MakeNoise(16385u, 1u, 7u));
	for (const FStringView maxSize : { FStringView("0"), FStringView("16385"), FStringView("20000") })
	{
		SCOPED_TRACE(maxSize.ToStdString());
		CTextureContext context(tga);
		SBuildOutputs out;
		EXPECT_EQ(
			GetTextureBuilder().Build(context, MakeSettings({ { "MaxSize", maxSize } }), out), EBuildResult::Failed);
		ASSERT_EQ(context.Diagnostics.size(), 1u) << Describe(context.Diagnostics).CStr();
		EXPECT_EQ(context.Diagnostics[0].Code, Build001);
		EXPECT_TRUE(context.Diagnostics[0].Message.Contains("a 16385x1 texture is larger than 16384 on a side"))
			<< context.Diagnostics[0].Message.CStr();
		EXPECT_EQ(context.Polls, 2u) << "polled before the read and after the decode, then refused: not after the mips";
		EXPECT_TRUE(out.Values.empty());
	}
	const SDirect cut = BuildDirect(tga, MakeSettings({ { "MaxSize", "16384" } }));
	ASSERT_EQ(cut.Result, EBuildResult::Ok) << Describe(cut.Diagnostics).CStr();
	SCookedTexture header;
	FString error;
	ASSERT_TRUE(ReadCookedTextureHeader(cut.Out.Values[0].Bytes, header, error)) << error.CStr();
	EXPECT_EQ(header.Width, 8192u) << "16385 -> 8192: the chain's first mip that fits";
	EXPECT_EQ(header.Height, 1u);
	EXPECT_EQ(header.GetMipCount(), 14u);
}

// The builder polls IsCancelled before it reads, after the decode, after the mips and before each chunk: a cancel seen at
// any of those polls returns Cancelled (the build service then writes nothing).
TEST(TextureBuilderTest, IsCancelledIsPolledBetweenChunksAndACancelAtAnyPollReturnsCancelled)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const std::vector<uint8> png = NoisePng(300u, 200u, 8u);
	uint32 polls = 0u;
	{
		CTextureContext context(png);
		SBuildOutputs out;
		ASSERT_EQ(GetTextureBuilder().Build(context, MakeSettings(), out), EBuildResult::Ok);
		polls = context.Polls;
		EXPECT_GE(polls, 3u + 3u)
			<< "before the read, after the decode, after the mips, and before each of the 3 chunks";
	}
	for (uint32 cancelAt = 0u; cancelAt < polls; ++cancelAt)
	{
		CTextureContext context(png);
		context.CancelAfter = static_cast<int32>(cancelAt);
		SBuildOutputs out;
		EXPECT_EQ(GetTextureBuilder().Build(context, MakeSettings(), out), EBuildResult::Cancelled)
			<< "cancelled at poll " << cancelAt;
		EXPECT_TRUE(context.Diagnostics.empty());
	}
}

// §7.4 "Omission semantics", a golden key schema per builder: (field, type, baseline), each written only away from its
// baseline, enums by name; Variants never. Changing this table without a new Texture GUID would let keys of two meanings
// meet in a shared DDC. The builder's part of the KeyBlob - its name, its row's GUID, the build system's, the target's RHI
// (facet Rhi) and its settings, all at baseline - is a golden too, so a new GUID changes this file with it.
TEST(TextureBuilderTest, TheKeySchemaIsFrozenEachFieldOutAtItsBaselineAndVariantsNever)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	EXPECT_TRUE(KeySettingsOf(MakeSettings()).empty()) << "every field at its baseline: an empty Settings record";
	EXPECT_TRUE(KeySettingsOf(SResolvedSettings {}).empty()) << "no settings resolved: the defaults, an empty record";
	EXPECT_TRUE(KeySettingsOf(MakeSettings({ { "Variants", "Linear Normal" } })).empty())
		<< "Variants is never a key field";

	struct SField
	{
		FStringView Field;
		FStringView Type;
		FStringView Baseline;
		FStringView Other;
	};
	// The golden: (field, type, baseline), in KeyWriter's order (names by bytes).
	constexpr SField Golden[] = {
		{ "ColorSpace", "Enum", "Srgb", "Normal" },
		{ "Compression", "Enum", "None", "Bc7" },
		{ "MaxSize", "I64", "0", "512" },
		{ "Mips", "Enum", "Box", "None" },
	};
	std::initializer_list<std::pair<FStringView, FStringView>> all = {
		{ Golden[0].Field, Golden[0].Other },
		{ Golden[1].Field, Golden[1].Other },
		{ Golden[2].Field, Golden[2].Other },
		{ Golden[3].Field, Golden[3].Other },
		{ "Variants", "Linear" }
	};
	const std::vector<FString> written = KeySettingsOf(MakeSettings(all));
	ASSERT_EQ(written.size(), std::size(Golden));
	for (size_t i = 0u; i < std::size(Golden); ++i)
	{
		const SField& field = Golden[i];
		const FString expected = field.Type == FStringView("I64")
			? FString::Format("{} {}", field.Field, field.Type)
			: FString::Format("{} {}={}", field.Field, field.Type, field.Other);
		EXPECT_EQ(written[i], expected);
		EXPECT_TRUE(KeySettingsOf(MakeSettings({ { field.Field, field.Baseline } })).empty())
			<< FString(field.Field).CStr() << " at its baseline";
		EXPECT_EQ(KeySettingsOf(MakeSettings({ { field.Field, field.Other } })), std::vector<FString> { expected });
	}
	{
		CKeyWriter key;
		key.WriteI64("MaxSize", 512);
		CKeyWriter texture;
		GetTextureBuilder().WriteKeySettings(
			MakeSettings({ { "MaxSize", "512" } }), STargetView { "D3D12", "Win64-D3D12" }, texture);
		EXPECT_EQ(texture.Finish(), key.Finish()) << "MaxSize as a signed 64-bit integer";
	}

	// The builder's part of the KeyBlob (BuildServicePlan.cpp MakeKeyBlob), with every setting at its baseline.
	const IAssetBuilder& builder = GetTextureBuilder();
	CKeyWriter key;
	key.WriteStr("Builder", builder.GetInfo().Name);
	key.WriteGuid("Version", builder.GetInfo().Version);
	key.WriteGuid("BuildSystem", BuildSystemVersion);
	key.BeginRecord("Target");
	key.WriteStr("Rhi", "D3D12");
	key.EndRecord();
	key.BeginRecord("Settings");
	builder.WriteKeySettings(MakeSettings(), STargetView { "D3D12", "Win64-D3D12" }, key);
	key.EndRecord();
	const std::optional<std::vector<uint8>> blob = key.Finish();
	ASSERT_TRUE(blob.has_value());
	FString hex;
	for (const uint8 byte : *blob)
	{
		hex.AppendFormat("{:02x}", byte);
	}
	// 5 fields, by name: BuildSystem = the build system's GUID; Builder = "Texture"; Settings = an empty record; Target =
	// { Rhi = "D3D12" }; Version = the Texture row's GUID.
	const FString golden = FString::Format(
		"05" "020b4275696c6453797374656d" "ce6d5c7337ad4744bc819ba8f40ed235" "01074275696c646572" "0754657874757265"
		"030853657474696e6773" "00" "0306546172676574" "01" "0103526869" "054433443132" "020756657273696f6e" "{}",
		FStringView(TextureRowGuid));
	EXPECT_EQ(hex, golden) << hex.CStr();
}


namespace
{
// The BLAKE3-160 of every output a fixed image builds into, in each space: the value name and its bytes, value after value
// (TheSameImageBuildsTheSameBytesInDebugAndDevelopment). The image: 300x200 noise (mips 0 and 1 alone, the tail; every
// space's filter and the renormalisation reached).
FString HashFixedBuilds ()
{
	const std::vector<uint8> png = NoisePng(300u, 200u, 9u);
	hash::CContentHasher hasher;
	for (const ETextureColorSpace space : Spaces)
	{
		const SDirect direct = BuildDirect(png, SpaceSettings(space));
		EXPECT_EQ(direct.Result, EBuildResult::Ok) << Describe(direct.Diagnostics).CStr();
		for (const SBuildOutputValue& value : direct.Out.Values)
		{
			hasher.Update(
				std::span<const uint8>(reinterpret_cast<const uint8*>(value.Name.GetData()), value.Name.Len()));
			hasher.Update(std::span<const uint8>(value.Bytes));
		}
	}
	return hasher.Finalize().ToString();
}
}


// The DDC is shared by every configuration on the machine, and a key holds no configuration: a value a Debug host builds
// and one a Development host builds must be the same bytes, or the two would serve each other's (§7.7). Both suites build
// a fixed image in each space in-process and hash every output to this committed BLAKE3-160 (Release registers no
// builder and skips). A change of the builder's output is a new GUID and a new hash here.
TEST(TextureBuilderTest, TheSameImageBuildsTheSameBytesInDebugAndDevelopment)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	constexpr FStringLiteral Committed = "724a57ceb8854287a69396efe07c517a492c4bdb";
	EXPECT_EQ(HashFixedBuilds(), FStringView(Committed));
}


// ---------------- Through the build service ----------------


namespace
{
constexpr const char* ImageGuid = "0a1b2c3d4e5f4a6b8c7d9e0f1a2b3c4d";
constexpr const char* OtherGuids[] = {
	"1b2c3d4e5f604b7c9d8e0f1a2b3c4d5e", "2c3d4e5f60714c8dae9f102b3c4d5e6f", "3d4e5f6071824d9ebfa0213c4d5e6f70"
};
constexpr FStringLiteral ImageRelative = "Текстури/Камінь.png";
constexpr FStringLiteral ImagePath = "/Project/Текстури/Камінь.png";
constexpr FStringLiteral ImageFolder = "/Project/Текстури";

SGuid GuidOf (const char* Text)
{
	return *SGuid::Parse(Text);
}

SAssetId64 IdOf (const char* Guid, FStringView Label = FStringView())
{
	return MakeAssetId64(SAssetId { GuidOf(Guid), Label.IsEmpty() ? 0u : MakeSubId(Label) });
}

std::vector<uint8> TextBytes (FStringView Text)
{
	return std::vector<uint8>(
		reinterpret_cast<const uint8*>(Text.GetData()), reinterpret_cast<const uint8*>(Text.GetData()) + Text.Len());
}

// The builder's runs per step (the service's ReadSource hook), by the step's asset text ("<guid>" or "<guid>#<sub>").
std::mutex GRunsMutex;
std::vector<std::pair<FString, uint32>> GRuns;

void CountBuilderRun (const SBuildStepId& Step)
{
	const std::lock_guard<std::mutex> lock(GRunsMutex);
	for (auto& [asset, runs] : GRuns)
	{
		if (asset == Step.Asset)
		{
			++runs;
			return;
		}
	}
	GRuns.emplace_back(Step.Asset, 1u);
}

void ResetRuns ()
{
	const std::lock_guard<std::mutex> lock(GRunsMutex);
	GRuns.clear();
}

uint32 TotalRuns ()
{
	const std::lock_guard<std::mutex> lock(GRunsMutex);
	uint32 total = 0u;
	for (const auto& [asset, runs] : GRuns)
	{
		total += runs;
	}
	return total;
}


class TextureBuildServiceTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
#if !FRT_WITH_DEV_TOOLS
		GTEST_SKIP() << "the Texture builder and the build service are dev tools: Release builds no asset";
#else
		const FStringView name = ::testing::UnitTest::GetInstance()->current_test_info()->name();
		Tree = MakeTree(name.Left(20u));
		FString error;
		ASSERT_TRUE(Ddc.Open(Tree->Tree.Root / FStringView("Кеш DDC").ToPath(), &error)) << error.CStr();
		Pool = std::make_unique<jobs::CWorkerPool>(jobs::SWorkerPoolDesc { .ThreadCount = 4u });
		ResetRuns();
#endif
	}

	virtual void TearDown () override
	{
		Services.clear();
		Chunks.clear();
		for (std::unique_ptr<CAssetRegistry>& registry : Registries)
		{
			registry->ShutDown();
		}
		Registries.clear();
		Pool.reset();
		Ddc.Close();
		OtherTrees.clear();
		Tree.reset();
	}

	static std::unique_ptr<test::rules::CRulesTree> MakeTree (FStringView Name)
	{
		auto tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Текстура 纹理 {}", Name).View());
		tree->WriteEngineRules("FormatVersion: 1\n");
		tree->WriteProjectRules("FormatVersion: 1\n");
		return tree;
	}

	static void WriteFile (const test::rules::CRulesTree& In, FStringView Relative, std::span<const uint8> Bytes)
	{
		const std::filesystem::path path = In.Tree.ProjectContent() / Relative.ToPath();
		std::error_code ec;
		std::filesystem::create_directories(path.parent_path(), ec);
		ASSERT_TRUE(platform::WriteFileBytes(path, Bytes)) << FString::FromPath(path).CStr();
	}

	// An image and its meta: its GUID, and Settings when given ("ColorSpace: Linear\n", one key a line).
	static void WriteImage (
		const test::rules::CRulesTree& In,
		FStringView Relative,
		const char* Guid,
		std::span<const uint8> Bytes,
		FStringView Settings = FStringView())
	{
		WriteFile(In, Relative, Bytes);
		WriteMeta(In, Relative, Guid, Settings);
	}

	static void WriteMeta (
		const test::rules::CRulesTree& In,
		FStringView Relative,
		const char* Guid,
		FStringView Settings)
	{
		FString meta = FString::Format("FormatVersion: 1\nGuid: {}\n", Guid);
		if (!Settings.IsEmpty())
		{
			meta.Append("Settings:\n");
			for (const FStringView line : Settings.Lines())
			{
				if (!line.IsEmpty())
				{
					meta.AppendFormat("  {}\n", line);
				}
			}
		}
		WriteFile(In, FString::Format("{}.meta", Relative).View(), TextBytes(meta.View()));
	}

	CAssetRegistry& StartRegistry (const test::rules::CRulesTree& In)
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(In.Resolve());
		desc.Pool = Pool.get();
		Registries.push_back(std::make_unique<CAssetRegistry>(std::move(desc)));
		CAssetRegistry& registry = *Registries.back();
		registry.Start();
		EXPECT_TRUE(registry.WaitForInitialScan(60.0));
		EXPECT_TRUE(test::WaitUntil([&]
		{
			Pool->PumpCompletions();
			registry.Pump();
			return registry.IsIdle();
		}, std::chrono::seconds(60)));
		return registry;
	}

	CAssetRegistry& StartRegistry () { return StartRegistry(*Tree); }

	// The project directory of the tree whose registry is Registries[Registry] (Tree's first, then OtherTrees' in order):
	// its BuildState's owner root.
	[[nodiscard]] std::filesystem::path StateRootOf (size_t Registry) const
	{
		return Registry == 0u ? Tree->Tree.ProjectDir() : OtherTrees[Registry - 1u]->Tree.ProjectDir();
	}

	void Rescan (FStringView MountPath, size_t Registry = 0u)
	{
		const std::vector<FString> paths { FString(MountPath) };
		ASSERT_TRUE(Registries[Registry]->ScanPathsSynchronous(paths, 60.0));
	}


	struct SServiceOptions
	{
		bool bState = true;    // false: no StateRoot, every entry in memory
		bool bWriter = true;   // false: a read-only run over the owner's BuildState, which it never appends
		ETarget Target = ETarget::Win64_D3D12;
		float VerifyPercent = 0.0f;
		size_t Registry = 0u;
	};


	CBuildService& MakeService (const SServiceOptions& Options)
	{
		Chunks.push_back(std::make_unique<CDdcChunkSource>(Ddc.GetRoot()));
		CAssetRegistry& registry = *Registries[Options.Registry];
		SBuildServiceDesc desc;
		desc.Ddc = &Ddc;
		desc.Registry = &registry;
		desc.Pool = Pool.get();
		desc.ChunkSource = Chunks.back().get();
		desc.Heap = &Heap;
		desc.StateRoot = Options.bState ? StateRootOf(Options.Registry) : std::filesystem::path();
		desc.bWriter = Options.bWriter;
		desc.Target = Options.Target;
		desc.VerifyPercent = Options.VerifyPercent;
		FString error;
		std::unique_ptr<CBuildService> service = CreateBuildService(desc, &error);
		EXPECT_NE(service, nullptr) << error.CStr();
		service->SetReadSourceHookForTest(&CountBuilderRun);
		Services.push_back(std::move(service));
		return *Services.back();
	}

	CBuildService& MakeService () { return MakeService(SServiceOptions {}); }

	static EEnsureResult Build (CBuildService& Service, SAssetId64 Id, EBuildCheck Check = EBuildCheck::None)
	{
		return Service.EnsureNow(Id, EBuildPriority::Escalated, Check, 60.0);
	}

	static FString Failure (CBuildService& Service, SAssetId64 Id)
	{
		FString why;
		(void)Service.GetFailure(Id, why);
		return why;
	}

	// Every value the service published for Id, in chunk order, read from the DDC as a loader reads it (a zstd value
	// inflated); empty, with a failure, when one cannot be read.
	std::vector<std::vector<uint8>> ReadValues (CBuildService& Service, SAssetId64 Id) const
	{
		std::vector<std::vector<uint8>> values;
		const std::optional<std::vector<SDdcValueLocation>> locations = Service.GetLocations(Id);
		if (!locations)
		{
			ADD_FAILURE() << "no locations published for " << Id.Value;
			return values;
		}
		for (const SDdcValueLocation& location : *locations)
		{
			const std::optional<std::vector<uint8>> file =
				platform::ReadFileBytes(Ddc.GetRoot() / location.File.View().ToPath());
			if (!file || location.Offset + location.StoredSize > file->size())
			{
				ADD_FAILURE() << location.File.CStr() << " cannot be read";
				return {};
			}
			std::vector<uint8> stored(
				file->begin() + static_cast<ptrdiff_t>(location.Offset),
				file->begin() + static_cast<ptrdiff_t>(location.Offset + location.StoredSize));
			if (location.Codec == EChunkCodec::Zstd)
			{
				std::optional<std::vector<uint8>> raw = compression::DecompressZstd(stored, location.RawSize);
				if (!raw)
				{
					ADD_FAILURE() << location.File.CStr() << " does not inflate";
					return {};
				}
				stored = std::move(*raw);
			}
			EXPECT_EQ(stored.size(), location.RawSize);
			EXPECT_EQ(hash::HashContent(stored), location.RawHash);
			values.push_back(std::move(stored));
		}
		return values;
	}

	// A step's latest BuildState record with its KeyBlob: the services are closed first (each appended what it built).
	std::optional<SBuildStateEntry> EntryOf (const SBuildStepId& Step, size_t Registry = 0u)
	{
		Services.clear();
		Chunks.clear();
		CBuildStateLog log;
		if (!log.Open(GetBuildStatePath(StateRootOf(Registry))))
		{
			return std::nullopt;
		}
		std::optional<SBuildStateEntry> entry = log.Find(Step, EBuildStateRead::WithKeyBlob);
		log.Close();
		return entry;
	}

	// Builds Id with a new service over the BuildState and DDC so far and returns its step's record.
	std::optional<SBuildStateEntry> BuildAndRecord (SAssetId64 Id, size_t Registry = 0u)
	{
		SServiceOptions options;
		options.Registry = Registry;
		CBuildService& service = MakeService(options);
		EXPECT_EQ(Build(service, Id), EEnsureResult::Ready) << Failure(service, Id).CStr();
		const std::optional<SBuildStepId> step = service.FindStep(Id);
		if (!step)
		{
			ADD_FAILURE() << "no step for " << Id.Value;
			return std::nullopt;
		}
		return EntryOf(*step, Registry);
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::vector<std::unique_ptr<test::rules::CRulesTree>> OtherTrees;
	CDerivedDataCache Ddc;
	CAssetHeap Heap;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::vector<std::unique_ptr<CAssetRegistry>> Registries;
	std::vector<std::unique_ptr<CDdcChunkSource>> Chunks;
	std::vector<std::unique_ptr<CBuildService>> Services;
};
}


// §17 R3: what the cache serves is what a direct build makes. The image and its two variants built through the service,
// each value read back from the DDC, equal the builder's direct outputs byte for byte, and the mips laid out in them are
// the kernel's in each space.
TEST_F(TextureBuildServiceTest, TheCachedValuesEqualTheDirectBuildsInEachSpaceAndTheirMipsAreTheKernels)
{
	const std::vector<uint8> png = NoisePng(300u, 200u, 10u);
	WriteImage(*Tree, ImageRelative, ImageGuid, png, "Variants: \"Normal Linear\"");
	StartRegistry();
	CBuildService& service = MakeService();
	for (const ETextureColorSpace space : Spaces)
	{
		SCOPED_TRACE(GetTextureColorSpaceName(space).ToStdString());
		const FStringView label = space == ETextureColorSpace::Srgb ? FStringView() : TextureVariantLabel(space);
		const SAssetId64 id = IdOf(ImageGuid, label);
		ASSERT_EQ(Build(service, id), EEnsureResult::Ready) << Failure(service, id).CStr();
		const std::vector<std::vector<uint8>> cached = ReadValues(service, id);
		const SDirect direct = BuildDirect(png, SpaceSettings(space));
		ASSERT_EQ(direct.Result, EBuildResult::Ok);
		EXPECT_TRUE(cached == ValuesOf(direct.Out)) << "the DDC's values are not the direct build's";
		(void)ExpectTexture(cached, nullptr, KernelMips(png, space), space);
	}
	EXPECT_EQ(TotalRuns(), 3u) << "one step each";
	EXPECT_TRUE(service.GetProblems().empty());
}

// Decision 26: identical mip 0 bytes are one content-addressed DDC value. A 256x256 noise image (no zstd saving, so its
// 256 KiB mip 0 is a value file of its own) and its variant:Normal: both records locate Mip0 in the same file, the second
// store skipped writing it, and the variant's other mips are its own (the kernel's Normal mips).
TEST_F(TextureBuildServiceTest, AVariantStoresTheSameMip0BytesAsOneValueAndItsOwnMips)
{
	const std::vector<uint8> png = NoisePng(256u, 256u, 11u);
	WriteImage(*Tree, ImageRelative, ImageGuid, png, "Variants: Normal");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 main = IdOf(ImageGuid);
	const SAssetId64 variant = IdOf(ImageGuid, "variant:Normal");
	ASSERT_EQ(Build(service, main), EEnsureResult::Ready) << Failure(service, main).CStr();
	const uint64 skippedBefore = Ddc.GetCounters().ValueWritesSkipped;
	ASSERT_EQ(Build(service, variant), EEnsureResult::Ready) << Failure(service, variant).CStr();
	const std::vector<SDdcValueLocation> mainAt =
		service.GetLocations(main).value_or(std::vector<SDdcValueLocation> {});
	const std::vector<SDdcValueLocation> variantAt =
		service.GetLocations(variant).value_or(std::vector<SDdcValueLocation> {});
	ASSERT_EQ(mainAt.size(), 4u) << "Header, Mip0, Mip1, Tail";
	ASSERT_EQ(variantAt.size(), 4u);
	EXPECT_TRUE(mainAt[1].File.View().StartsWith("Values/")) << mainAt[1].File.CStr() << ": a value file of its own";
	EXPECT_EQ(mainAt[1], variantAt[1]) << "one Mip0 value: the same file, offset, sizes and hash";
	EXPECT_GE(Ddc.GetCounters().ValueWritesSkipped, skippedBefore + 1u)
		<< "the variant's store found Mip0's file there";
	EXPECT_NE(mainAt[2].RawHash, variantAt[2].RawHash) << "the variant's mip 1 is its own";
	EXPECT_NE(mainAt[0].RawHash, variantAt[0].RawHash) << "and so is its header";
	(void)ExpectTexture(
		ReadValues(service, variant), nullptr, KernelMips(png, ETextureColorSpace::Normal), ETextureColorSpace::Normal);
	(void)ExpectTexture(
		ReadValues(service, main), nullptr, KernelMips(png, ETextureColorSpace::Srgb), ETextureColorSpace::Srgb);
}

// §7.4: the key changes exactly when the output could. ColorSpace, Mips and MaxSize each change the StaticKey (and appear
// in the KeyBlob's Settings), the label does (a variant step's KeyBlob holds it), the builder's GUID does (the Version field)
// and the source does; Variants does not (it decides which steps exist), nor does a file the step does not read.
TEST_F(
	TextureBuildServiceTest,
	TheKeyFollowsColorSpaceMipsMaxSizeTheLabelTheGuidAndTheSourceButNotVariantsOrAnUnrelatedFile)
{
	const std::vector<uint8> png = NoisePng(64u, 64u, 12u);
	WriteImage(*Tree, ImageRelative, ImageGuid, png);
	StartRegistry();
	const SAssetId64 id = IdOf(ImageGuid);
	const std::optional<SBuildStateEntry> base = BuildAndRecord(id);
	ASSERT_TRUE(base.has_value());
	ASSERT_FALSE(base->KeyBlob.empty());
	EXPECT_EQ(MakeStaticKey(base->KeyBlob), base->StaticKey);
	std::vector<FString> fields = DescribeFields(DecodeKeyBlob(base->KeyBlob));
	EXPECT_EQ(
		fields,
		(std::vector<FString> {
			"BuildSystem Guid", "Builder Str=Texture", "Settings Record", "Source Record", "Source.Hash Hash160",
			"Source.Size U64", "Target Record", "Target.Rhi Str=D3D12", "Version Guid"
		}))
		<< "every setting at its baseline: none written";

	// Each setting, set in the meta: another StaticKey, and the field in the KeyBlob.
	const std::pair<FStringView, FStringView> edits[] = {
		{ "ColorSpace: Linear", "Settings.ColorSpace Enum=Linear" },
		{ "Mips: None", "Settings.Mips Enum=None" },
		{ "MaxSize: 32", "Settings.MaxSize I64" },
	};
	for (const auto& [setting, field] : edits)
	{
		SCOPED_TRACE(FString(setting).CStr());
		WriteMeta(*Tree, ImageRelative, ImageGuid, setting);
		Rescan(ImageFolder);
		const std::optional<SBuildStateEntry> edited = BuildAndRecord(id);
		ASSERT_TRUE(edited.has_value());
		EXPECT_NE(edited->StaticKey, base->StaticKey);
		fields = DescribeFields(DecodeKeyBlob(edited->KeyBlob));
		EXPECT_NE(std::find(fields.begin(), fields.end(), FString(field)), fields.end()) << FString(field).CStr();
	}

	// Variants: the image's key is the base's again; its variant's holds the label and is another.
	WriteMeta(*Tree, ImageRelative, ImageGuid, "Variants: Linear");
	Rescan(ImageFolder);
	const std::optional<SBuildStateEntry> withVariants = BuildAndRecord(id);
	ASSERT_TRUE(withVariants.has_value());
	EXPECT_EQ(withVariants->StaticKey, base->StaticKey) << "Variants is no key field";
	const std::optional<SBuildStateEntry> variant = BuildAndRecord(IdOf(ImageGuid, "variant:Linear"));
	ASSERT_TRUE(variant.has_value());
	EXPECT_NE(variant->StaticKey, base->StaticKey);
	fields = DescribeFields(DecodeKeyBlob(variant->KeyBlob));
	EXPECT_NE(std::find(fields.begin(), fields.end(), FString("Label Str=variant:Linear")), fields.end())
		<< "the label is in the key";
	EXPECT_EQ(variant->Step.Label, FStringView("variant:Linear"));

	// The builder's GUID: the Version field holds the Texture row's, and another GUID is another StaticKey.
	{
		std::vector<uint8> field = TextBytes("\x02\x07Version");
		const SGuid guid = GetTextureBuilder().GetInfo().Version;
		field.insert(field.end(), std::begin(guid.Bytes), std::end(guid.Bytes));
		const auto at = std::search(base->KeyBlob.begin(), base->KeyBlob.end(), field.begin(), field.end());
		ASSERT_NE(at, base->KeyBlob.end()) << "the KeyBlob holds Version = the Texture row's GUID";
		std::vector<uint8> otherGuid = base->KeyBlob;
		otherGuid[static_cast<size_t>(at - base->KeyBlob.begin()) + field.size() - 1u] ^= 0x01u;
		EXPECT_NE(MakeStaticKey(otherGuid), base->StaticKey) << "another GUID, another StaticKey";
	}

	// An unrelated file: the same key, and no build.
	WriteMeta(*Tree, ImageRelative, ImageGuid, FStringView());
	WriteFile(*Tree, "Текстури/Інше.bin", TextBytes("unrelated"));
	Rescan(ImageFolder);
	ResetRuns();
	const std::optional<SBuildStateEntry> unrelated = BuildAndRecord(id);
	ASSERT_TRUE(unrelated.has_value());
	EXPECT_EQ(unrelated->StaticKey, base->StaticKey);
	EXPECT_EQ(TotalRuns(), 0u) << "the recorded output still holds";

	// The source: one texel changed, another key.
	std::vector<uint8> texels = MakeNoise(64u, 64u, 12u);
	texels[5] ^= 0x01u;
	WriteFile(*Tree, ImageRelative, MakePng(64u, 64u, texels));
	Rescan(ImageFolder);
	const std::optional<SBuildStateEntry> edited = BuildAndRecord(id);
	ASSERT_TRUE(edited.has_value());
	EXPECT_NE(edited->StaticKey, base->StaticKey);
}

// A variant step's key as built (decision 22): IAssetBuilder::WriteKeySettings sees the file's settings alone (its signature
// is v9 ABI), so every step's Settings record holds the file's resolved ColorSpace, a variant's too, and a variant's own
// space is keyed by its Label, which the build service writes for every sub-asset step. So the main ColorSpace over-keys a
// variant: a change of it rebuilds the variant into the same bytes, and never serves one space's value for another.
TEST_F(TextureBuildServiceTest, AVariantStepIsKeyedByItsLabelAndCarriesTheFilesColorSpaceInSettings)
{
	const std::vector<uint8> png = NoisePng(64u, 64u, 15u);
	WriteImage(*Tree, ImageRelative, ImageGuid, png, "ColorSpace: Linear\nVariants: Normal");
	StartRegistry();
	const SAssetId64 variant = IdOf(ImageGuid, "variant:Normal");
	const std::optional<SBuildStateEntry> linear = BuildAndRecord(variant);
	ASSERT_TRUE(linear.has_value());
	std::vector<FString> fields = DescribeFields(DecodeKeyBlob(linear->KeyBlob));
	EXPECT_NE(std::find(fields.begin(), fields.end(), FString("Label Str=variant:Normal")), fields.end())
		<< "the variant's space";
	EXPECT_NE(std::find(fields.begin(), fields.end(), FString("Settings.ColorSpace Enum=Linear")), fields.end())
		<< "the file's ColorSpace, not the variant's";

	// The file's ColorSpace back at its baseline (Srgb): the variant's key changes (no ColorSpace field now), its bytes do not.
	WriteMeta(*Tree, ImageRelative, ImageGuid, "Variants: Normal");
	Rescan(ImageFolder);
	const std::optional<SBuildStateEntry> srgb = BuildAndRecord(variant);
	ASSERT_TRUE(srgb.has_value());
	EXPECT_NE(srgb->StaticKey, linear->StaticKey);
	fields = DescribeFields(DecodeKeyBlob(srgb->KeyBlob));
	EXPECT_TRUE(std::none_of(
		fields.begin(), fields.end(),
		[] (const FString& Field) { return Field.View().StartsWith("Settings.ColorSpace"); }));
	EXPECT_NE(std::find(fields.begin(), fields.end(), FString("Label Str=variant:Normal")), fields.end());
	ASSERT_EQ(srgb->Locations.size(), linear->Locations.size());
	for (size_t i = 0u; i < srgb->Locations.size(); ++i)
	{
		EXPECT_EQ(srgb->Locations[i].RawHash, linear->Locations[i].RawHash)
			<< "value " << i << ": a Normal variant's bytes either way";
	}
}

// A key holds no path: two checkouts of one project (two worktrees) with the same image under the same GUID key alike,
// so the second checkout's step is a DDC hit that builds nothing.
TEST_F(TextureBuildServiceTest, TwoCheckoutsCopiesOfOneImageKeyAlikeAndTheSecondIsADdcHit)
{
	const std::vector<uint8> png = NoisePng(128u, 128u, 13u);
	WriteImage(*Tree, ImageRelative, ImageGuid, png);
	OtherTrees.push_back(MakeTree("Друга копія"));
	WriteImage(*OtherTrees.back(), ImageRelative, ImageGuid, png);
	StartRegistry();
	StartRegistry(*OtherTrees.back());
	const SAssetId64 id = IdOf(ImageGuid);
	const std::optional<SBuildStateEntry> first = BuildAndRecord(id, 0u);
	ASSERT_TRUE(first.has_value());
	ResetRuns();
	SServiceOptions second;
	second.Registry = 1u;
	CBuildService& service = MakeService(second);
	ASSERT_EQ(Build(service, id), EEnsureResult::Ready) << Failure(service, id).CStr();
	EXPECT_EQ(service.GetCounters().DdcHits, 1u);
	EXPECT_EQ(service.GetCounters().Builds, 0u);
	EXPECT_EQ(TotalRuns(), 0u);
	const std::optional<SBuildStepId> step = service.FindStep(id);
	ASSERT_TRUE(step.has_value());
	const std::optional<SBuildStateEntry> other = EntryOf(*step, 1u);
	ASSERT_TRUE(other.has_value());
	EXPECT_EQ(other->StaticKey, first->StaticKey);
	EXPECT_EQ(other->Key, first->Key);
	EXPECT_EQ(other->Locations, first->Locations);
}

// bNeedsRhi (decision 22): a target without an RHI builds no texture. Win64-Headless's step fails at its planning, naming
// the target; the builder never runs and the DDC is not written.
TEST_F(TextureBuildServiceTest, Win64HeadlessBuildsNothing)
{
	WriteImage(*Tree, ImageRelative, ImageGuid, NoisePng(16u, 16u, 14u));
	StartRegistry();
	SServiceOptions headless;
	headless.Target = ETarget::Win64_Headless;
	CBuildService& service = MakeService(headless);
	const SAssetId64 id = IdOf(ImageGuid);
	EXPECT_FALSE(service.HasBuild(id)) << "no build for this target: assets build counts it skipped";
	EXPECT_EQ(Build(service, id), EEnsureResult::Failed);
	const FString why = Failure(service, id);
	EXPECT_TRUE(why.Contains("the Texture builder needs an RHI, and target Win64-Headless has none")) << why.CStr();
	EXPECT_EQ(TotalRuns(), 0u);
	EXPECT_EQ(service.GetCounters().Builds, 0u);
	EXPECT_EQ(Ddc.GetCounters().RecordWrites, 0u);
	EXPECT_EQ(Ddc.GetCounters().ValueWrites, 0u);
}

// §7.7, decision 48: `assets build --determinism-check` builds each step twice with the DDC bypassed and compares, and
// -Ddc:Verify=100 builds every hit again and compares: over four images - a PNG, a TGA, a BMP and a committed JPEG
// (Demo's smallest, read from the checkout and written into the scratch project) - neither finds a difference (BUILD002).
TEST_F(TextureBuildServiceTest, TheDeterminismCheckAndDdcVerifyOverFourImagesReportNoBuild002)
{
	const std::optional<std::vector<uint8>> jpeg = platform::ReadFileBytes(
		paths::GetEngineDir() / "Templates" / "Demo" / "Content" / "Models" / "Sponza" / "16885566240357350108.jpg");
	ASSERT_TRUE(jpeg.has_value()) << "Demo's committed JPEG";
	WriteImage(*Tree, "Текстури/А.png", ImageGuid, NoisePng(300u, 200u, 15u));
	WriteImage(*Tree, "Текстури/Б.tga", OtherGuids[0], MakeTga(256u, 256u, MakeNoise(256u, 256u, 16u)));
	WriteImage(*Tree, "Текстури/В.bmp", OtherGuids[1], MakeBmp(127u, 129u, MakeNoise(127u, 129u, 17u)));
	WriteImage(*Tree, "Текстури/Г.jpg", OtherGuids[2], *jpeg);
	StartRegistry();
	const SAssetId64 ids[] = { IdOf(ImageGuid), IdOf(OtherGuids[0]), IdOf(OtherGuids[1]), IdOf(OtherGuids[2]) };

	SServiceOptions inMemory;
	inMemory.bState = false;
	CBuildService& check = MakeService(inMemory);
	for (const SAssetId64 id : ids)
	{
		EXPECT_EQ(Build(check, id, EBuildCheck::Determinism), EEnsureResult::Ready) << Failure(check, id).CStr();
	}
	EXPECT_EQ(check.GetCounters().DeterminismChecks, 4u);
	EXPECT_EQ(check.GetCounters().DeterminismMismatches, 0u) << "no BUILD002";
	EXPECT_EQ(check.GetCounters().Builds, 8u);
	EXPECT_EQ(Ddc.GetCounters().RecordWrites, 0u) << "a check writes nothing";

	CBuildService& store = MakeService(inMemory);
	for (const SAssetId64 id : ids)
	{
		ASSERT_EQ(Build(store, id), EEnsureResult::Ready) << Failure(store, id).CStr();
	}
	SServiceOptions verify = inMemory;
	verify.VerifyPercent = 100.0f;
	CBuildService& verifier = MakeService(verify);
	for (const SAssetId64 id : ids)
	{
		ASSERT_EQ(Build(verifier, id), EEnsureResult::Ready) << Failure(verifier, id).CStr();
	}
	const SBuildServiceCounters counters = verifier.GetCounters();
	EXPECT_EQ(counters.DdcHits, 4u);
	EXPECT_EQ(counters.VerifyChecks, 4u);
	EXPECT_EQ(counters.VerifyMismatches, 0u) << "no BUILD002";
}

// Decision 25's fast path admits the real Texture builder: a warm texture step is the build service's main-thread state
// hit. An image whose meta sets ColorSpace and MaxSize off their baselines (so its KeyBlob carries a Settings record the
// fast path must key with) and its variant:Normal are built cold by an owner; then a new owner, and a read-only run over
// the same BuildState, each publish both from Ensure itself, one step at a time - StateHits +1, WorkerStateHits +0, no
// step on a worker - at the cold build's locations, with the source read hook at 0, no image decoded, no DDC read and
// nothing appended to the BuildState.
TEST_F(TextureBuildServiceTest, AWarmTextureStepIsAMainThreadStateHitWithNoSourceRead)
{
	const SImporterDesc* const importer = FindImporter("Texture");
	ASSERT_NE(importer, nullptr);
	ASSERT_NE(importer->GetSettings(), nullptr);
	ASSERT_TRUE(importer->GetSettings()->bAllAnalyzeRelevant) << "every frt.TextureSettings field is Analyze-relevant";
	WriteImage(
		*Tree, ImageRelative, ImageGuid, NoisePng(96u, 64u, 18u), "ColorSpace: Linear\nMaxSize: 32\nVariants: Normal");
	StartRegistry();
	const SAssetId64 ids[] = { IdOf(ImageGuid), IdOf(ImageGuid, "variant:Normal") };

	std::vector<std::vector<SDdcValueLocation>> built;
	{
		CBuildService& cold = MakeService();
		for (const SAssetId64 id : ids)
		{
			ASSERT_EQ(Build(cold, id), EEnsureResult::Ready) << Failure(cold, id).CStr();
			built.push_back(cold.GetLocations(id).value_or(std::vector<SDdcValueLocation> {}));
			ASSERT_FALSE(built.back().empty());
		}
		EXPECT_EQ(cold.GetCounters().Builds, 2u);
		EXPECT_EQ(TotalRuns(), 2u);
		const std::optional<SBuildStepId> steps[] = { cold.FindStep(ids[0]), cold.FindStep(ids[1]) };
		for (const std::optional<SBuildStepId>& step : steps)
		{
			ASSERT_TRUE(step.has_value());
			const std::optional<SBuildStateEntry> entry = EntryOf(*step);   // closes the cold service
			ASSERT_TRUE(entry.has_value());
			EXPECT_NE(entry->AnalyzeStamp, 0u) << "the entry carries the stamp it was built for";
			const std::vector<FString> fields = DescribeFields(DecodeKeyBlob(entry->KeyBlob));
			EXPECT_NE(
				std::find(fields.begin(), fields.end(), FString("Settings.ColorSpace Enum=Linear")), fields.end());
			EXPECT_NE(std::find(fields.begin(), fields.end(), FString("Settings.MaxSize I64")), fields.end());
		}
	}

	const std::filesystem::path statePath = GetBuildStatePath(StateRootOf(0u));
	for (const bool bWriter : { true, false })
	{
		SCOPED_TRACE(bWriter ? "owner" : "read-only");
		const std::optional<std::vector<uint8>> logBefore = platform::ReadFileBytes(statePath);
		ASSERT_TRUE(logBefore.has_value());
		ResetRuns();
		Ddc.ResetCounters();
		const uint64 decodedBefore = GetImagesDecodedCount();
		SServiceOptions options;
		options.bWriter = bWriter;
		CBuildService& warm = MakeService(options);
		for (size_t i = 0u; i < std::size(ids); ++i)
		{
			SCOPED_TRACE(i == 0u ? "the image" : "its variant:Normal");
			EXPECT_EQ(warm.Ensure(ids[i], EBuildPriority::Visible), EEnsureResult::Ready)
				<< "from Ensure itself: " << Failure(warm, ids[i]).CStr();
			EXPECT_EQ(warm.GetLocations(ids[i]), std::optional<std::vector<SDdcValueLocation>>(built[i]));
			const SBuildServiceCounters counters = warm.GetCounters();
			EXPECT_EQ(counters.StateHits, i + 1u) << "+1: the main thread's fast path";
			EXPECT_EQ(counters.WorkerStateHits, 0u);
			EXPECT_EQ(counters.Steps, 0u) << "no step on a worker, so no source read and hashed";
			EXPECT_EQ(counters.Builds, 0u);
			EXPECT_EQ(TotalRuns(), 0u) << "the source read hook counts no read";
		}
		EXPECT_EQ(GetImagesDecodedCount(), decodedBefore) << "no image decoded";
		const SDdcCounters ddc = Ddc.GetCounters();
		EXPECT_EQ(ddc.ManifestHits + ddc.ManifestMisses + ddc.RecordHits + ddc.RecordMisses, 0u) << "no DDC read";
		EXPECT_EQ(warm.GetCounters().StateAppends, 0u);
		EXPECT_TRUE(warm.IsIdle());
		Services.clear();
		Chunks.clear();
		EXPECT_EQ(platform::ReadFileBytes(statePath), logBefore) << "nothing appended";
	}
}


// ---------------- M9c: the translated image and the PSD reader (decisions 9-11, 46) ----------------


namespace
{
// A build context of a record that has a Translate step (HasTranslate): GetIntermediate answers from Values (by name; a name
// it lacks is Missing, NotReady when bNotReady), and the source must never be read. The asset is File's sub-asset Label (its
// mount path "<File>#<Label>"), whose id is IdLabel's (a sub-asset renamed in its meta keeps an older label's id) or else
// Label's own; the main asset when Label is empty.
class CTranslatedContext final : public IBuildContext
{
public:
	explicit CTranslatedContext (
		FStringView Label = FStringView(),
		FStringView File = "/Project/Моделі/Камінь.kra",
		FStringView IdLabel = FStringView())
		: Path(Label.IsEmpty() ? FString(File) : FString::Format("{}#{}", File, Label))
	{
		Asset.Id = SAssetId {
			*SGuid::Parse("0a1b2c3d4e5f4a6b8c7d9e0f1a2b3c4d"),
			Label.IsEmpty() ? 0u : MakeSubId(IdLabel.IsEmpty() ? Label : IdLabel)
		};
		Asset.Id64 = MakeAssetId64(Asset.Id);
		Asset.MountPath = Path.View();
		Asset.AssetType = EAssetTypeIndex::Texture;
	}

	virtual std::span<const uint8> ReadSource () override
	{
		++SourceReads;
		return {};
	}

	virtual EInputResult ReadInputFile (FStringView, std::vector<uint8>&) override
	{
		++OtherInputs;
		return EInputResult::Missing;
	}

	virtual EInputResult GetUpstream (const SAssetId&, FStringView, SBlobView&) override
	{
		++OtherInputs;
		return EInputResult::Missing;
	}

	virtual EInputResult GetConfig (FStringView, FStringView, FString&) override
	{
		++OtherInputs;
		return EInputResult::Missing;
	}

	virtual reflect::TypeId GetType (FStringView) override
	{
		++OtherInputs;
		return reflect::InvalidTypeId;
	}

	virtual SAssetId ResolvePath (FStringView, FStringView) override
	{
		++OtherInputs;
		return SAssetId {};
	}

	virtual uint32 AddReference (const SAssetId&, EDepFlags, FStringView) override
	{
		++OtherInputs;
		return 0u;
	}

	virtual bool PeekForValidation (FStringView, std::vector<uint8>&) override
	{
		++OtherInputs;
		return false;
	}

	virtual void* AllocScratch (size_t, size_t) override { return nullptr; }
	virtual const STargetView& GetTarget () const override { return Target; }
	virtual void Report (const SDiagnostic& Diagnostic) override { Diagnostics.push_back(Diagnostic); }
	virtual bool IsCancelled () const override { return false; }
	virtual const SBuildAssetInfo& GetAsset () const override { return Asset; }

	virtual EInputResult GetIntermediate (FStringView Value, SBlobView& Out) override
	{
		Asked.emplace_back(Value);
		Out = SBlobView {};
		if (bNotReady)
		{
			return EInputResult::NotReady;
		}
		for (const auto& [name, bytes] : Values)
		{
			if (name == Value)
			{
				Out.Bytes = bytes;
				Out.Hash = hash::HashContent(bytes);
				return EInputResult::Ok;
			}
		}
		return EInputResult::Missing;
	}

	virtual bool GetSubAssetRemap (FStringView, SAssetId& Out, EAssetTypeIndex& OutAssetType) override
	{
		Out = SAssetId {};
		OutAssetType = EAssetTypeIndex::Invalid;
		return false;
	}

	virtual EInputResult RunTool (const SToolRequest&, SToolResult&) override
	{
		++OtherInputs;
		return EInputResult::Missing;
	}

	virtual bool HasTranslate () const override { return true; }

	FString Path;
	SBuildAssetInfo Asset;
	STargetView Target { "D3D12", "Win64-D3D12" };
	std::vector<std::pair<FString, std::vector<uint8>>> Values;
	std::vector<FString> Asked;
	std::vector<SDiagnostic> Diagnostics;
	bool bNotReady = false;
	uint32 SourceReads = 0u;
	uint32 OtherInputs = 0u;
};


std::vector<uint8> Translated (ETranslatedImageSpace Space, std::span<const uint8> Image)
{
	std::vector<uint8> value;
	WriteTranslatedImage(Space, Image, value);
	return value;
}

SDirect BuildTranslated (CTranslatedContext& Context, const SResolvedSettings& Settings)
{
	SDirect direct;
	direct.Result = GetTextureBuilder().Build(Context, Settings, direct.Out);
	direct.Diagnostics = Context.Diagnostics;
	EXPECT_EQ(Context.SourceReads, 0u)
		<< "a record with a Translate step builds its translated image, never its source";
	EXPECT_EQ(Context.OtherInputs, 0u);
	return direct;
}

// frt.GltfSettings at their defaults: a model's settings, which name no Texture field.
SResolvedSettings GltfSettings ()
{
	SResolvedSettings settings;
	settings.Table = FindImporter("Model.Gltf")->GetSettings();
	for (uint16 field = 0u; field < settings.Table->Fields.size(); ++field)
	{
		settings.Values.push_back(SSettingValue { field, FString(settings.Table->Fields[field].Default), {} });
	}
	return settings;
}

// The RGBA8 texels MakePsd's samples of an 8-bit RGB file are.
std::vector<uint8> PsdTexels (const test::SPsdSpec& Spec)
{
	std::vector<uint8> texels;
	for (uint32 y = 0u; y < Spec.Height; ++y)
	{
		for (uint32 x = 0u; x < Spec.Width; ++x)
		{
			for (uint32 c = 0u; c < 3u; ++c)
			{
				texels.push_back(static_cast<uint8>(test::PsdSample(Spec, c, x, y)));
			}
			texels.push_back(255u);
		}
	}
	return texels;
}
}


// Decision 11: a record with a Translate step builds `Image` - FromSettings: with the record's settings, for the image and
// each variant (its label's space) - and never reads its source.
TEST(TextureBuilderTest, ARecordWithATranslateStepBuildsItsImageWithTheRecordsSettings)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const std::vector<uint8> png = NoisePng(70u, 50u, 30u);
	const SResolvedSettings settings = MakeSettings({ { "ColorSpace", "Linear" }, { "MaxSize", "32" } });
	for (const FStringView label : { FStringView(), FStringView("variant:Normal") })
	{
		SCOPED_TRACE(label.IsEmpty() ? "the image" : "variant:Normal");
		CTranslatedContext context(label);
		context.Values.emplace_back(
			FString(TranslatedImageValueName), Translated(ETranslatedImageSpace::FromSettings, png));
		const SDirect translated = BuildTranslated(context, settings);
		ASSERT_EQ(translated.Result, EBuildResult::Ok) << Describe(translated.Diagnostics).CStr();
		EXPECT_EQ(context.Asked, (std::vector<FString> { FString("Image") }));
		const SDirect source = BuildDirect(png, settings, label);
		ASSERT_EQ(source.Result, EBuildResult::Ok);
		EXPECT_TRUE(ValuesOf(translated.Out) == ValuesOf(source.Out)) << "the bytes a source of the same PNG builds";
	}
}

// Decision 46's rule: an `image:<label>` sub-asset reads `Image:<label>` and builds in the header's space with the Texture
// defaults, whatever the record's settings (a model's, or Texture settings off their baselines); FromSettings there takes
// the record's settings, which for a model are no Texture's: the defaults.
TEST(TextureBuilderTest, AnEmbeddedImageBuildsInItsHeadersSpaceWithTheTextureDefaults)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const std::vector<uint8> png = NoisePng(40u, 24u, 31u);
	const SResolvedSettings offBaselines =
		MakeSettings({ { "ColorSpace", "Linear" }, { "Mips", "None" }, { "MaxSize", "8" } });
	for (const ETextureColorSpace space : Spaces)
	{
		for (const SResolvedSettings& settings : { GltfSettings(), offBaselines })
		{
			SCOPED_TRACE(GetTextureColorSpaceName(space).ToStdString());
			CTranslatedContext context("image:Rock_d");
			context.Values.emplace_back(MakeImageValueName("Rock_d"), Translated(ToTranslatedImageSpace(space), png));
			const SDirect translated = BuildTranslated(context, settings);
			ASSERT_EQ(translated.Result, EBuildResult::Ok) << Describe(translated.Diagnostics).CStr();
			EXPECT_EQ(context.Asked, (std::vector<FString> { FString("Image:Rock_d") }));
			const SDirect defaults = BuildDirect(png, SpaceSettings(space));
			EXPECT_TRUE(ValuesOf(translated.Out) == ValuesOf(defaults.Out))
				<< "the Texture defaults in the header's space";
		}
	}
	CTranslatedContext context("image:Rock_d");
	context.Values.emplace_back(MakeImageValueName("Rock_d"), Translated(ETranslatedImageSpace::FromSettings, png));
	const SDirect fromSettings = BuildTranslated(context, GltfSettings());
	ASSERT_EQ(fromSettings.Result, EBuildResult::Ok) << Describe(fromSettings.Diagnostics).CStr();
	EXPECT_TRUE(ValuesOf(fromSettings.Out) == ValuesOf(BuildDirect(png, MakeSettings()).Out))
		<< "a model's settings name no Texture field";
}

// The step's label (M9c's cross-piece fix texture-1): a file name and a label may both hold '#' - an unnamed glTF image is
// `image:#0`, a name's second use `image:Albedo#2` (GltfLabels.cpp's CLabelSet) - so the label is the mount path's suffix whose
// id is the asset's, and each such step reads its own `Image:<label>`; a sub-asset renamed in its meta (SubAssets.Renamed)
// keeps an older label's id, and still reads its current label's value - its whole label when that holds another "#image:"
// (`image:Panel#image:Detail`: no file's mount path holds a ':'). (Seen failing at 290572ee, which took what follows the
// last '#': "sub-asset '0' is no variant"; with the renamed image's fallback removed, that case alone: "sub-asset '2' is no
// variant"; and with the fallback taking the last suffix that names an image, as 7941c5a3 did, the renamed image whose label
// holds "#image:" asked for `Image:Detail`, another image's value.)
TEST(TextureBuilderTest, ALabelOrAFileNameHoldingAHashStillNamesItsEmbeddedImage)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const std::vector<uint8> png = NoisePng(20u, 12u, 34u);
	const SDirect expected = BuildDirect(png, SpaceSettings(ETextureColorSpace::Linear));
	ASSERT_EQ(expected.Result, EBuildResult::Ok);
	const struct
	{
		const char* What;
		FStringView File;
		FStringView Label;
		FStringView IdLabel;
	} cases[] = {
		{ "an unnamed image", "/Project/Моделі/Вбудоване.glb", "image:#0", {} },
		{ "a name's second use", "/Project/Моделі/Вбудоване.glb", "image:Albedo#2", {} },
		{ "a file name holding '#'", "/Project/Моделі/Камінь #2.glb", "image:Albedo", {} },
		{ "both", "/Project/Моделі/#Камінь#2.glb", "image:#1", {} },
		{
			"a renamed image, which keeps an older label's id", "/Project/Моделі/Камінь #2.glb", "image:Rock#2",
			"image:Old"
		},
		{
			"a renamed image whose label holds \"#image:\"", "/Project/Моделі/Камінь #2.glb",
			"image:Panel#image:Detail", "image:Old"
		},
	};
	for (const auto& c : cases)
	{
		SCOPED_TRACE(c.What);
		CTranslatedContext context(c.Label, c.File, c.IdLabel);
		const FString value = MakeImageValueName(c.Label.RightChop(FStringView("image:").Len()));
		context.Values.emplace_back(value, Translated(ETranslatedImageSpace::Linear, png));
		const SDirect translated = BuildTranslated(context, GltfSettings());
		ASSERT_EQ(translated.Result, EBuildResult::Ok) << Describe(translated.Diagnostics).CStr();
		EXPECT_EQ(context.Asked, (std::vector<FString> { value }));
		EXPECT_TRUE(ValuesOf(translated.Out) == ValuesOf(expected.Out)) << "the Texture defaults in the header's space";
	}
}

TEST(TextureBuilderTest, AnIntermediateNotReadyMissingOrNotATranslatedImageFailsAsItShould)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const std::vector<uint8> png = NoisePng(8u, 8u, 32u);
	{
		CTranslatedContext context;
		context.bNotReady = true;
		EXPECT_EQ(BuildTranslated(context, MakeSettings()).Result, EBuildResult::NeedInputs);
	}
	{
		CTranslatedContext context;   // the Translate step wrote no `Image`: one consequence, without a code
		const SDirect direct = BuildTranslated(context, MakeSettings());
		EXPECT_EQ(direct.Result, EBuildResult::Failed);
		ASSERT_EQ(direct.Diagnostics.size(), 1u) << Describe(direct.Diagnostics).CStr();
		EXPECT_EQ(direct.Diagnostics[0].Code, 0u);
		EXPECT_TRUE(direct.Diagnostics[0].Message.Contains("'Image'")) << direct.Diagnostics[0].Message.CStr();
	}
	{
		CTranslatedContext context;   // a raw PNG, not a translated image
		context.Values.emplace_back(FString(TranslatedImageValueName), png);
		const SDirect direct = BuildTranslated(context, MakeSettings());
		EXPECT_EQ(direct.Result, EBuildResult::Failed);
		ASSERT_EQ(direct.Diagnostics.size(), 1u) << Describe(direct.Diagnostics).CStr();
		EXPECT_EQ(direct.Diagnostics[0].Code, Build001);
	}
	{
		// An embedded image's step of a record without a Translate step has nothing to read.
		const SDirect direct = BuildDirect(png, MakeSettings(), "image:Rock_d");
		EXPECT_EQ(direct.Result, EBuildResult::Failed);
		ASSERT_EQ(direct.Diagnostics.size(), 1u) << Describe(direct.Diagnostics).CStr();
		EXPECT_EQ(direct.Diagnostics[0].Code, Build001);
	}
}

// Decisions 9 and 10: a PSD decodes through the PSD reader - the bytes a PNG of the same texels builds - and one it refuses
// fails with IMP011 and its fix.
TEST(TextureBuilderTest, APsdSourceBuildsThroughThePsdReaderAndAnUnsupportedOneIsImp011)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	test::SPsdSpec spec;
	spec.Width = 37u;
	spec.Height = 21u;
	const SDirect psd = BuildDirect(test::MakePsd(spec), MakeSettings());
	ASSERT_EQ(psd.Result, EBuildResult::Ok) << Describe(psd.Diagnostics).CStr();
	const SDirect png = BuildDirect(MakePng(spec.Width, spec.Height, PsdTexels(spec)), MakeSettings());
	EXPECT_TRUE(ValuesOf(psd.Out) == ValuesOf(png.Out));

	spec.ColorMode = 4u;   // CMYK
	spec.Channels = 4u;
	const SDirect cmyk = BuildDirect(test::MakePsd(spec), MakeSettings());
	EXPECT_EQ(cmyk.Result, EBuildResult::Failed);
	ASSERT_EQ(cmyk.Diagnostics.size(), 1u) << Describe(cmyk.Diagnostics).CStr();
	EXPECT_EQ(cmyk.Diagnostics[0].Code, Imp011);
	EXPECT_TRUE(cmyk.Diagnostics[0].Message.Contains("convert to RGB")) << cmyk.Diagnostics[0].Message.CStr();
}

// §17 R3 through the service for a Krita record (decisions 8, 11): its image and variant steps read the Translate step's
// `Image` and give exactly the bytes a `.png` record of the same PNG and settings gives; the record is translated once.
TEST_F(TextureBuildServiceTest, AKritaRecordsStepsGiveTheBytesAPngRecordOfTheSamePngGives)
{
	const std::vector<uint8> png = NoisePng(120u, 80u, 33u);
	WriteImage(
		*Tree, "Текстури/Камінь.kra", ImageGuid, test::MakeKra(png, test::EZipEncoding::FixedHuffman),
		"ColorSpace: Linear\nVariants: Normal");
	WriteImage(*Tree, "Текстури/Плитка.png", OtherGuids[0], png, "ColorSpace: Linear\nVariants: Normal");
	StartRegistry();
	CBuildService& service = MakeService();
	for (const FStringView label : { FStringView(), FStringView("variant:Normal") })
	{
		SCOPED_TRACE(label.IsEmpty() ? "the image" : "variant:Normal");
		const SAssetId64 kra = IdOf(ImageGuid, label);
		const SAssetId64 plain = IdOf(OtherGuids[0], label);
		ASSERT_EQ(Build(service, kra), EEnsureResult::Ready) << Failure(service, kra).CStr();
		ASSERT_EQ(Build(service, plain), EEnsureResult::Ready) << Failure(service, plain).CStr();
		EXPECT_TRUE(ReadValues(service, kra) == ReadValues(service, plain)) << "a .kra's merged PNG builds as the .png";
	}
	const SBuildServiceCounters counters = service.GetCounters();
	EXPECT_EQ(counters.Translated, 1u) << "one Translate step for the record's two steps";
	EXPECT_EQ(counters.Builds, 4u);
	EXPECT_TRUE(service.GetProblems().empty());
}

// Decision 8's early cutoff: a Krita save that keeps the merged PNG's bytes (another layer, the same flattened image)
// translates again and rebuilds no texture; one that changes them rebuilds the image and its variant.
TEST_F(TextureBuildServiceTest, AKritaSaveThatKeepsThePngsBytesRebuildsNoTexture)
{
	const std::vector<uint8> png = NoisePng(64u, 48u, 34u);
	const FStringView relative = "Текстури/Камінь.kra";
	WriteImage(*Tree, relative, ImageGuid, test::MakeKra(png), "Variants: Normal");
	StartRegistry();
	const SAssetId64 ids[] = { IdOf(ImageGuid), IdOf(ImageGuid, "variant:Normal") };
	const auto buildAll = [&] ()
	{
		Services.clear();   // one owner of the BuildState at a time
		Chunks.clear();
		CBuildService& service = MakeService();
		for (const SAssetId64 id : ids)
		{
			EXPECT_EQ(Build(service, id), EEnsureResult::Ready) << Failure(service, id).CStr();
		}
		return service.GetCounters();
	};
	const SBuildServiceCounters cold = buildAll();
	EXPECT_EQ(cold.Translated, 1u);
	EXPECT_EQ(cold.Builds, 2u);

	// Another layer's bytes, the same merged PNG: the archive (the source) differs, its Image value does not.
	test::SZipSpec saved;
	saved.Entries = test::MakeKraEntries(std::span<const uint8>(png));
	saved.Entries.push_back(test::SZipEntrySpec { "Unnamed/layers/layer2", std::vector<uint8>(500u, uint8(0x33)) });
	WriteFile(*Tree, relative, test::MakeZip(saved));
	Rescan(ImageFolder);
	const SBuildServiceCounters same = buildAll();
	EXPECT_EQ(same.Translated, 1u) << "the source changed: translated again";
	EXPECT_EQ(same.Builds, 0u) << "the same PNG bytes: no texture rebuilt";

	// Another merged PNG: both steps rebuild.
	WriteFile(*Tree, relative, test::MakeKra(NoisePng(64u, 48u, 35u)));
	Rescan(ImageFolder);
	const SBuildServiceCounters changed = buildAll();
	EXPECT_EQ(changed.Translated, 1u);
	EXPECT_EQ(changed.Builds, 2u);
}

// Decision 9 through the service: a PSD record's values are a PNG record's of the same texels.
TEST_F(TextureBuildServiceTest, APsdRecordBuildsThePngRecordsBytesOfTheSameTexels)
{
	test::SPsdSpec spec;
	spec.Width = 50u;
	spec.Height = 30u;
	spec.LayerCount = 2;
	WriteImage(*Tree, "Текстури/Камінь.psd", ImageGuid, test::MakePsd(spec));
	WriteImage(*Tree, "Текстури/Плитка.png", OtherGuids[0], MakePng(spec.Width, spec.Height, PsdTexels(spec)));
	StartRegistry();
	CBuildService& service = MakeService();
	ASSERT_EQ(Build(service, IdOf(ImageGuid)), EEnsureResult::Ready) << Failure(service, IdOf(ImageGuid)).CStr();
	ASSERT_EQ(Build(service, IdOf(OtherGuids[0])), EEnsureResult::Ready)
		<< Failure(service, IdOf(OtherGuids[0])).CStr();
	EXPECT_TRUE(ReadValues(service, IdOf(ImageGuid)) == ReadValues(service, IdOf(OtherGuids[0])));
	EXPECT_EQ(service.GetCounters().Translated, 0u) << "Texture.Psd has no Translate step";
}
