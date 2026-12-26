#include "Assets/Types/TextureTypes.h"

#include <algorithm>
#include <bit>
#include <cstring>

#include "Asserts.h"
#include "Platform/IoBackend.h"


// A cooked texture's formats (TextureTypes.h; AssetManager-Design §7.13, §11.3, §14.2; M8 decisions 21, 23, 24, 26). A
// builder source (the Texture row of Assets/BuilderVersions.inl): pure functions of their arguments, integer arithmetic
// only.
namespace frt::assets
{
static_assert(TextureChunkMaxBytes == platform::MaxIoRequestBytes, "a chunk is at most one I/O request (§11.4)");
static_assert(CookedTexturePayloadBytes == 2u + 1u + 1u + 4u + 4u + 2u + 2u + 16u + 8u + 8u);
static_assert(CookedTextureMipBytes == 4u * 4u + 2u * 2u + 4u + 8u);
static_assert(
	(TexturePitchAlignment & (TexturePitchAlignment - 1u)) == 0u
	&& (TexturePlacementAlignment & (TexturePlacementAlignment - 1u)) == 0u);


namespace
{
constexpr FStringLiteral ColorSpaceNames[TextureColorSpaceCount] = { "Srgb", "Linear", "Normal" };
constexpr FStringLiteral VariantLabels[TextureColorSpaceCount] = { "variant:Srgb", "variant:Linear", "variant:Normal" };
constexpr FStringLiteral VariantLabelPrefix = "variant:";

constexpr uint64 AlignUp (uint64 Value, uint64 Alignment) noexcept
{
	return (Value + Alignment - 1u) / Alignment * Alignment;
}

constexpr uint32 MipSize (uint32 Size, uint32 Mip) noexcept
{
	return Mip >= 32u ? 1u : (std::max)(1u, Size >> Mip);
}

STextureFootprint MakeFootprint (uint32 Width, uint32 Height, uint32 Mip, uint64 Offset) noexcept
{
	STextureFootprint footprint;
	footprint.Offset = Offset;
	footprint.Width = MipSize(Width, Mip);
	footprint.Height = MipSize(Height, Mip);
	footprint.RowBytes = footprint.Width * TextureBytesPerTexel;
	footprint.RowPitch = static_cast<uint32>(AlignUp(footprint.RowBytes, TexturePitchAlignment));
	footprint.RowCount = footprint.Height;
	return footprint;
}

uint64 FootprintEnd (const STextureFootprint& Footprint) noexcept
{
	return Footprint.Offset + GetTextureRowsBytes(Footprint.RowPitch, Footprint.RowBytes, Footprint.RowCount);
}

bool Fail (FString* OutError, FString Message)
{
	if (OutError != nullptr)
	{
		*OutError = std::move(Message);
	}
	return false;
}

bool FailText (FString& Error, FString Message)
{
	Error = std::move(Message);
	return false;
}

// The rows of a footprint copied between its tight form (Tight: RowBytes a row) and its layout in Laid (RowPitch a row,
// from Offset); FirstRow and Rows select rows of the mip, laid from the footprint's start.
void CopyRowsToLayout (
	const STextureFootprint& Footprint,
	std::span<const uint8> Tight,
	uint32 FirstRow,
	uint32 Rows,
	uint8* Laid) noexcept
{
	for (uint32 row = 0u; row < Rows; ++row)
	{
		std::memcpy(
			Laid + static_cast<size_t>(row) * Footprint.RowPitch,
			Tight.data() + static_cast<size_t>(FirstRow + row) * Footprint.RowBytes, Footprint.RowBytes);
	}
}

void CopyRowsFromLayout (
	const STextureFootprint& Footprint,
	const uint8* Laid,
	uint32 FirstRow,
	uint32 Rows,
	uint8* Tight) noexcept
{
	for (uint32 row = 0u; row < Rows; ++row)
	{
		std::memcpy(
			Tight + static_cast<size_t>(FirstRow + row) * Footprint.RowBytes,
			Laid + static_cast<size_t>(row) * Footprint.RowPitch, Footprint.RowBytes);
	}
}
}


FStringView GetTextureColorSpaceName (ETextureColorSpace Space) noexcept
{
	const uint32 index = static_cast<uint32>(Space);
	return index < TextureColorSpaceCount ? FStringView(ColorSpaceNames[index]) : FStringView();
}

std::optional<ETextureColorSpace> ParseTextureColorSpaceName (FStringView Name) noexcept
{
	for (uint32 i = 0u; i < TextureColorSpaceCount; ++i)
	{
		if (Name == FStringView(ColorSpaceNames[i]))
		{
			return static_cast<ETextureColorSpace>(i);
		}
	}
	return std::nullopt;
}

uint32 ComputeTextureMipCount (uint32 Width, uint32 Height) noexcept
{
	uint32 levels = 1u;
	uint32 size = (std::max)(Width, Height);
	while (size > 1u)
	{
		size >>= 1u;
		++levels;
	}
	return levels;
}

uint64 ComputeTextureFootprints (
	uint32 Width,
	uint32 Height,
	uint32 FirstMip,
	uint32 Count,
	std::span<STextureFootprint> Out) noexcept
{
	if (Width == 0u || Height == 0u || Count == 0u || FirstMip >= ComputeTextureMipCount(Width, Height)
		|| Count > ComputeTextureMipCount(Width, Height) - FirstMip)
	{
		return 0u;
	}
	frt_assert(Out.empty() || Out.size() >= Count);
	uint64 offset = 0u;
	uint64 total = 0u;
	for (uint32 i = 0u; i < Count; ++i)
	{
		const STextureFootprint footprint = MakeFootprint(Width, Height, FirstMip + i, offset);
		if (!Out.empty())
		{
			Out[i] = footprint;
		}
		total = FootprintEnd(footprint);
		offset = AlignUp(total, TexturePlacementAlignment);
	}
	return total;
}

bool PlanTextureChunks (uint32 Width, uint32 Height, uint32 MipCount, STexturePlan& Out, FString* OutError)
{
	Out = STexturePlan {};
	if (Width == 0u || Height == 0u)
	{
		return Fail(OutError, FString::Format("a {}x{} texture has no texel", Width, Height));
	}
	if (Width > MaxTextureDimension || Height > MaxTextureDimension)
	{
		return Fail(
			OutError,
			FString::Format("a {}x{} texture is larger than {} on a side", Width, Height, MaxTextureDimension));
	}
	const uint32 chain = ComputeTextureMipCount(Width, Height);
	if (MipCount == 0u || MipCount > chain || MipCount > MaxTextureMips)
	{
		return Fail(
			OutError,
			FString::Format(
				"{} mips for a {}x{} texture, whose chain has {} (at most {})", MipCount, Width, Height, chain,
				MaxTextureMips));
	}
	Out.Width = Width;
	Out.Height = Height;
	Out.MipCount = MipCount;
	Out.Mips.resize(MipCount);
	Out.FootprintBytes = ComputeTextureFootprints(Width, Height, 0u, MipCount, {});

	// The first mip of the tail: footprints shrink with each mip, so the tail is the last mips.
	uint32 tailStart = MipCount;
	while (tailStart > 0u)
	{
		const STextureFootprint footprint = MakeFootprint(Width, Height, tailStart - 1u, 0u);
		if (FootprintEnd(footprint) >= TextureTailMaxBytes)
		{
			break;
		}
		--tailStart;
	}

	for (uint32 mip = 0u; mip < MipCount; ++mip)
	{
		const STextureFootprint footprint = MakeFootprint(Width, Height, mip, 0u);
		Out.TightBytes += static_cast<uint64>(footprint.RowBytes) * footprint.RowCount;
		SCookedTextureMip& entry = Out.Mips[mip];
		entry.Width = footprint.Width;
		entry.Height = footprint.Height;
		entry.RowPitch = footprint.RowPitch;
		entry.RowCount = footprint.RowCount;
		entry.RowsPerBand = footprint.RowCount;
		entry.BulkCount = 1u;
		if (mip >= tailStart)
		{
			continue;   // the tail's chunk follows the large mips'
		}
		entry.FirstBulk = static_cast<uint16>(Out.Chunks.size());
		const uint64 bytes = FootprintEnd(footprint);
		if (bytes <= TextureChunkMaxBytes)
		{
			Out.Chunks.push_back(STextureChunk { ETextureChunkKind::Mip, mip, 1u, 0u, 0u, footprint.RowCount, bytes });
			continue;
		}
		// Bands: the most whole rows whose footprint fits one chunk, the last band the rest. A row fits a chunk, as a side
		// is at most MaxTextureDimension texels.
		const uint32 rowsPerBand =
			static_cast<uint32>((TextureChunkMaxBytes - footprint.RowBytes) / footprint.RowPitch + 1u);
		entry.RowsPerBand = rowsPerBand;
		entry.BulkCount = static_cast<uint16>((footprint.RowCount + rowsPerBand - 1u) / rowsPerBand);
		for (uint32 band = 0u; band < entry.BulkCount; ++band)
		{
			const uint32 first = band * rowsPerBand;
			const uint32 rows = (std::min)(rowsPerBand, footprint.RowCount - first);
			Out.Chunks.push_back(STextureChunk {
				ETextureChunkKind::Band, mip, 1u, band, first, rows,
				GetTextureRowsBytes(footprint.RowPitch, footprint.RowBytes, rows)
			});
		}
	}
	if (tailStart < MipCount)
	{
		const uint32 count = MipCount - tailStart;
		std::vector<STextureFootprint> footprints(count);
		const uint64 bytes = ComputeTextureFootprints(Width, Height, tailStart, count, footprints);
		const uint16 bulk = static_cast<uint16>(Out.Chunks.size());
		for (uint32 i = 0u; i < count; ++i)
		{
			Out.Mips[tailStart + i].FirstBulk = bulk;
			Out.Mips[tailStart + i].OffsetInBulk = footprints[i].Offset;
		}
		Out.Chunks.push_back(STextureChunk { ETextureChunkKind::Tail, tailStart, count, 0u, 0u, 0u, bytes });
	}
	return true;
}

FString GetTextureChunkName (const STextureChunk& Chunk)
{
	switch (Chunk.Kind)
	{
		case ETextureChunkKind::Band: return FString::Format("Mip{}Band{}", Chunk.Mip, Chunk.Band);
		case ETextureChunkKind::Tail: return FString("Tail");
		default: return FString::Format("Mip{}", Chunk.Mip);
	}
}

bool WriteTextureChunk (
	const STexturePlan& Plan,
	const STextureChunk& Chunk,
	std::span<const std::vector<uint8>> TightMips,
	std::vector<uint8>& Out)
{
	Out.assign(static_cast<size_t>(Chunk.RawSize), 0u);
	if (TightMips.size() < Plan.MipCount || Chunk.Mip + Chunk.MipCount > Plan.MipCount)
	{
		return false;
	}
	std::vector<STextureFootprint> footprints(Chunk.MipCount);
	(void)ComputeTextureFootprints(Plan.Width, Plan.Height, Chunk.Mip, Chunk.MipCount, footprints);
	for (uint32 i = 0u; i < Chunk.MipCount; ++i)
	{
		const STextureFootprint& footprint = footprints[i];
		const std::vector<uint8>& tight = TightMips[Chunk.Mip + i];
		if (tight.size() != static_cast<size_t>(footprint.RowBytes) * footprint.RowCount)
		{
			return false;
		}
		const uint32 firstRow = Chunk.Kind == ETextureChunkKind::Band ? Chunk.FirstRow : 0u;
		const uint32 rows = Chunk.Kind == ETextureChunkKind::Band ? Chunk.RowCount : footprint.RowCount;
		CopyRowsToLayout(footprint, tight, firstRow, rows, Out.data() + footprint.Offset);
	}
	return true;
}

bool ReadTextureMipTight (
	const STexturePlan& Plan,
	uint32 Mip,
	std::span<const std::span<const uint8>> Bulk,
	std::vector<uint8>& Out)
{
	Out.clear();
	if (Mip >= Plan.MipCount)
	{
		return false;
	}
	const SCookedTextureMip& entry = Plan.Mips[Mip];
	const STextureFootprint footprint = MakeFootprint(Plan.Width, Plan.Height, Mip, entry.OffsetInBulk);
	Out.assign(static_cast<size_t>(footprint.RowBytes) * footprint.RowCount, 0u);
	for (uint32 band = 0u; band < entry.BulkCount; ++band)
	{
		const uint32 bulk = entry.FirstBulk + band;
		if (bulk >= Plan.Chunks.size() || bulk >= Bulk.size() || Bulk[bulk].size() != Plan.Chunks[bulk].RawSize)
		{
			Out.clear();
			return false;
		}
		const uint32 first = band * entry.RowsPerBand;
		const uint32 rows = (std::min)(entry.RowsPerBand, footprint.RowCount - first);
		CopyRowsFromLayout(footprint, Bulk[bulk].data() + footprint.Offset, first, rows, Out.data());
	}
	return true;
}


std::array<float, 4> SCookedTexture::GetMeanColor () const noexcept
{
	return {
		std::bit_cast<float>(MeanColorBits[0]), std::bit_cast<float>(MeanColorBits[1]),
		std::bit_cast<float>(MeanColorBits[2]), std::bit_cast<float>(MeanColorBits[3])
	};
}

void SCookedTexture::SetMeanColor (const float (&Color)[4]) noexcept
{
	for (uint32 i = 0u; i < 4u; ++i)
	{
		MeanColorBits[i] = std::bit_cast<uint32>(Color[i]);
	}
}

SCookedTexture MakeCookedTexture (const STexturePlan& Plan, ETextureColorSpace ColorSpace)
{
	SCookedTexture texture;
	texture.ColorSpace = ColorSpace;
	texture.Width = Plan.Width;
	texture.Height = Plan.Height;
	texture.TightBytes = Plan.TightBytes;
	texture.FootprintBytes = Plan.FootprintBytes;
	texture.Mips = Plan.Mips;
	return texture;
}

uint64 GetTextureTypeId () noexcept
{
	return GetCookedTypeId(FStringView(TextureTypeName));
}

void WriteCookedTexturePayload (const SCookedTexture& Texture, std::vector<uint8>& Out)
{
	AppendCookedLe(Out, static_cast<uint16>(Texture.Format), 2u);
	AppendCookedLe(Out, static_cast<uint8>(Texture.ColorSpace), 1u);
	AppendCookedLe(Out, Texture.Mips.size(), 1u);
	AppendCookedLe(Out, Texture.Width, 4u);
	AppendCookedLe(Out, Texture.Height, 4u);
	AppendCookedLe(Out, Texture.ArraySize, 2u);
	AppendCookedLe(Out, 0u, 2u);   // Reserved
	for (const uint32 bits : Texture.MeanColorBits)
	{
		AppendCookedLe(Out, bits, 4u);
	}
	AppendCookedLe(Out, Texture.TightBytes, 8u);
	AppendCookedLe(Out, Texture.FootprintBytes, 8u);
	for (const SCookedTextureMip& mip : Texture.Mips)
	{
		AppendCookedLe(Out, mip.Width, 4u);
		AppendCookedLe(Out, mip.Height, 4u);
		AppendCookedLe(Out, mip.RowPitch, 4u);
		AppendCookedLe(Out, mip.RowCount, 4u);
		AppendCookedLe(Out, mip.FirstBulk, 2u);
		AppendCookedLe(Out, mip.BulkCount, 2u);
		AppendCookedLe(Out, mip.RowsPerBand, 4u);
		AppendCookedLe(Out, mip.OffsetInBulk, 8u);
	}
}

bool ReadCookedTexturePayload (const SCookedContainerView& Container, SCookedTexture& Out, FString& Error)
{
	Out = SCookedTexture {};
	if (Container.TypeId != GetTextureTypeId())
	{
		return FailText(
			Error,
			FString::Format(
				"the payload is of another type than {} (type id {:016x})", TextureTypeName, Container.TypeId));
	}
	if (Container.TypeVersion != TextureTypeVersion)
	{
		return FailText(
			Error,
			FString::Format(
				"texture payload layout version {}, this build reads {}", Container.TypeVersion, TextureTypeVersion));
	}
	if (Container.ImportCount != 0u || Container.SchemaHash != 0u || Container.LayoutHash != 0u)
	{
		return FailText(Error, FString("a texture's header names imports, a schema or a layout"));
	}
	const std::span<const uint8> payload = Container.Payload;
	if (payload.size() < CookedTexturePayloadBytes)
	{
		return FailText(
			Error,
			FString::Format(
				"the texture payload has {} bytes, fewer than its {}-byte header", payload.size(),
				CookedTexturePayloadBytes));
	}
	const uint64 format = ReadCookedLe(payload, 0u, 2u);
	if (format != static_cast<uint16>(ETextureFormat::Rgba8Unorm))
	{
		return FailText(Error, FString::Format("texture format {} is not one this build reads", format));
	}
	const uint64 space = ReadCookedLe(payload, 2u, 1u);
	if (space >= TextureColorSpaceCount)
	{
		return FailText(Error, FString::Format("colour space {} is no ETextureColorSpace", space));
	}
	const uint32 mipCount = static_cast<uint32>(ReadCookedLe(payload, 3u, 1u));
	const uint32 width = static_cast<uint32>(ReadCookedLe(payload, 4u, 4u));
	const uint32 height = static_cast<uint32>(ReadCookedLe(payload, 8u, 4u));
	if (ReadCookedLe(payload, 12u, 2u) != 1u)
	{
		return FailText(Error, FString::Format("array size {}, not 1", ReadCookedLe(payload, 12u, 2u)));
	}
	if (ReadCookedLe(payload, 14u, 2u) != 0u)
	{
		return FailText(Error, FString("the texture payload's reserved bytes are not zero"));
	}
	STexturePlan plan;
	FString planError;
	if (!PlanTextureChunks(width, height, mipCount, plan, &planError))
	{
		return FailText(Error, FString::Format("no texture: {}", planError));
	}
	const uint64 expectedSize = CookedTexturePayloadBytes + static_cast<uint64>(mipCount) * CookedTextureMipBytes;
	if (payload.size() != expectedSize)
	{
		return FailText(
			Error,
			FString::Format(
				"the texture payload has {} bytes, not the {} of {} mips", payload.size(), expectedSize, mipCount));
	}
	Out.Format = ETextureFormat::Rgba8Unorm;
	Out.ColorSpace = static_cast<ETextureColorSpace>(space);
	Out.Width = width;
	Out.Height = height;
	Out.ArraySize = 1u;
	for (uint32 i = 0u; i < 4u; ++i)
	{
		Out.MeanColorBits[i] = static_cast<uint32>(ReadCookedLe(payload, 16u + 4u * i, 4u));
	}
	Out.TightBytes = ReadCookedLe(payload, 32u, 8u);
	Out.FootprintBytes = ReadCookedLe(payload, 40u, 8u);
	if (Out.TightBytes != plan.TightBytes || Out.FootprintBytes != plan.FootprintBytes)
	{
		const FString message = FString::Format(
			"tight bytes {} and footprint bytes {}, not the {} and {} of a {}x{} texture of {} mips", Out.TightBytes,
			Out.FootprintBytes, plan.TightBytes, plan.FootprintBytes, width, height, mipCount);
		Out = SCookedTexture {};
		return FailText(Error, message);
	}
	Out.Mips.resize(mipCount);
	for (uint32 mip = 0u; mip < mipCount; ++mip)
	{
		const uint64 at = CookedTexturePayloadBytes + static_cast<uint64>(mip) * CookedTextureMipBytes;
		SCookedTextureMip& entry = Out.Mips[mip];
		entry.Width = static_cast<uint32>(ReadCookedLe(payload, at, 4u));
		entry.Height = static_cast<uint32>(ReadCookedLe(payload, at + 4u, 4u));
		entry.RowPitch = static_cast<uint32>(ReadCookedLe(payload, at + 8u, 4u));
		entry.RowCount = static_cast<uint32>(ReadCookedLe(payload, at + 12u, 4u));
		entry.FirstBulk = static_cast<uint16>(ReadCookedLe(payload, at + 16u, 2u));
		entry.BulkCount = static_cast<uint16>(ReadCookedLe(payload, at + 18u, 2u));
		entry.RowsPerBand = static_cast<uint32>(ReadCookedLe(payload, at + 20u, 4u));
		entry.OffsetInBulk = ReadCookedLe(payload, at + 24u, 8u);
		if (!(entry == plan.Mips[mip]))
		{
			Out = SCookedTexture {};
			return FailText(
				Error,
				FString::Format(
					"mip {}'s table entry is not the layout of a {}x{} texture of {} mips", mip, width, height,
					mipCount));
		}
	}
	if (Container.BulkCount != plan.Chunks.size())
	{
		const FString message = FString::Format(
			"{} bulk chunks, not the {} of a {}x{} texture of {} mips", Container.BulkCount, plan.Chunks.size(), width,
			height, mipCount);
		Out = SCookedTexture {};
		return FailText(Error, message);
	}
	for (uint32 i = 0u; i < Container.BulkCount; ++i)
	{
		const SCookedBulkEntry bulk = Container.GetBulk(i);
		const SCookedBulkEntry expected {
			static_cast<uint16>(i + 1u), CookedBulkKindBulk, CookedDestinationGpuTexture, 0u, plan.Chunks[i].RawSize
		};
		if (!(bulk == expected))
		{
			const FString message = FString::Format(
				"bulk entry {} (chunk {}, kind {}, destination {}, flags {}, {} bytes) is not {}'s: chunk {}, "
				"a GPU texture bulk value of {} bytes",
				i, bulk.Index, bulk.Kind, bulk.Destination, bulk.Flags, bulk.RawSize,
				GetTextureChunkName(plan.Chunks[i]), expected.Index, expected.RawSize);
			Out = SCookedTexture {};
			return FailText(Error, message);
		}
	}
	return true;
}

bool WriteCookedTextureHeader (const SCookedTexture& Texture, std::vector<uint8>& Out, FString* OutError)
{
	STexturePlan plan;
	if (!PlanTextureChunks(Texture.Width, Texture.Height, Texture.GetMipCount(), plan, OutError))
	{
		return false;
	}
	if (Texture.Mips != plan.Mips || Texture.TightBytes != plan.TightBytes
		|| Texture.FootprintBytes != plan.FootprintBytes || Texture.ArraySize != 1u
		|| Texture.Format != ETextureFormat::Rgba8Unorm)
	{
		return Fail(
			OutError,
			FString::Format(
				"the texture's mip table or charges are not the layout of a {}x{} texture of {} mips", Texture.Width,
				Texture.Height, Texture.GetMipCount()));
	}
	std::vector<SCookedBulkEntry> bulk;
	bulk.reserve(plan.Chunks.size());
	for (size_t i = 0u; i < plan.Chunks.size(); ++i)
	{
		bulk.push_back(SCookedBulkEntry {
			static_cast<uint16>(i + 1u), CookedBulkKindBulk, CookedDestinationGpuTexture, 0u, plan.Chunks[i].RawSize
		});
	}
	std::vector<uint8> payload;
	WriteCookedTexturePayload(Texture, payload);
	SCookedContainerDesc desc;
	desc.TypeVersion = TextureTypeVersion;
	desc.TypeId = GetTextureTypeId();
	desc.Bulk = bulk;
	desc.Payload = payload;
	WriteCookedContainer(desc, Out);
	return true;
}

bool ReadCookedTextureHeader (std::span<const uint8> Header, SCookedTexture& Out, FString& Error)
{
	SCookedContainerView view;
	if (!ReadCookedContainer(Header, view, Error))
	{
		Out = SCookedTexture {};
		return false;
	}
	return ReadCookedTexturePayload(view, Out, Error);
}


bool ParseTextureVariants (
	FStringView Text,
	ETextureColorSpace Main,
	std::vector<ETextureColorSpace>& Out,
	FString& Error)
{
	Out.clear();
	bool listed[TextureColorSpaceCount] = {};
	uint32 at = 0u;
	while (at < Text.Len())
	{
		const uint32 start = Text.FindFirstNotOf(" \t", at);
		if (start == FStringView::NotFound)
		{
			break;
		}
		uint32 end = Text.FindFirstOf(" \t", start);
		if (end == FStringView::NotFound)
		{
			end = Text.Len();
		}
		const FStringView name = Text.Mid(start, end - start);
		at = end;
		const std::optional<ETextureColorSpace> space = ParseTextureColorSpaceName(name);
		if (!space.has_value())
		{
			Out.clear();
			return FailText(Error, FString::Format("'{}' is no colour space (Srgb, Linear or Normal)", name));
		}
		if (*space == Main)
		{
			Out.clear();
			return FailText(Error, FString::Format("'{}' is the main ColorSpace: a variant is another space", name));
		}
		bool& seen = listed[static_cast<uint32>(*space)];
		if (seen)
		{
			Out.clear();
			return FailText(Error, FString::Format("'{}' is listed twice", name));
		}
		seen = true;
	}
	for (uint32 i = 0u; i < TextureColorSpaceCount; ++i)
	{
		if (listed[i])
		{
			Out.push_back(static_cast<ETextureColorSpace>(i));
		}
	}
	return true;
}

FStringView TextureVariantLabel (ETextureColorSpace Space) noexcept
{
	const uint32 index = static_cast<uint32>(Space);
	return index < TextureColorSpaceCount ? FStringView(VariantLabels[index]) : FStringView();
}

std::optional<ETextureColorSpace> ParseTextureVariantLabel (FStringView Label) noexcept
{
	if (!Label.StartsWith(FStringView(VariantLabelPrefix)))
	{
		return std::nullopt;
	}
	return ParseTextureColorSpaceName(Label.Mid(VariantLabelPrefix.Len()));
}
}
