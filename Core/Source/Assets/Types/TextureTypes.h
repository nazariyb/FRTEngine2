#pragma once

#include <array>
#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Types/CookedLayout.h"
#include "Containers/String.h"


/**
 * What a cooked texture is (AssetManager-Design §7.13, §11.3, §14.2; M8 decisions 21, 23, 24, 26; piece S0b): the one
 * colour-space enum, FRT's own format enum, the D3D12 copy layout of its mips computed without a device, the plan of its
 * bulk chunks, the Header payload's codec and the `Variants` setting's parser. The Texture builder writes through these,
 * the texture asset type, `dump asset` and the cook read through them, the GPU pool and the GPU scene use the enum: one
 * definition, so the writer and every reader agree (§16.1 item 6). A builder source (the Texture row of
 * Assets/BuilderVersions.inl lists TextureTypes.*): pure functions of their arguments, any thread, no device, no D3D12 name.
 *
 * The layout (decision 23). Each mip is laid out as D3D12's GetCopyableFootprints lays out an RGBA8 subresource: rows of
 * Width * 4 bytes padded to TexturePitchAlignment (256), the last row unpadded, and consecutive subresources of one range
 * at offsets aligned to TexturePlacementAlignment (512) from the range's start. A chunk's size is the footprint total of
 * its range (DirectStorage's UncompressedSize rule for a texture destination). The chunks, in chunk order:
 *   - `Mip<k>`: a mip whose footprint is at least TextureTailMaxBytes and at most TextureChunkMaxBytes, alone;
 *   - `Mip<k>Band<b>`: a mip whose footprint passes TextureChunkMaxBytes, split into bands of whole rows, each band the
 *     largest number of rows whose footprint (as a one-mip texture of the band's width and rows: the TEXTURE_REGION source
 *     layout) fits TextureChunkMaxBytes, the last band the rest;
 *   - `Tail`: every mip whose footprint is fewer than TextureTailMaxBytes bytes (they are the smallest, so the last ones),
 *     as one subresource range from offset 0.
 * Footprints shrink with each mip, so a texture's chunks are its large mips in order, then its tail.
 *
 * The Header payload (SCookedTexture), little endian, fixed width, zeroed padding, after the container's bulk table
 * (Assets/Types/CookedLayout.h; ImportCount 0, TypeId XXH3("frt.Texture"), TypeVersion TextureTypeVersion, SchemaHash and
 * LayoutHash 0; one SCookedBulk per chunk: Index = chunk index, Kind Bulk, Destination GpuTexture, Flags 0, RawSize):
 *
 *   offset  0  u16 Format (ETextureFormat)       2  u8 ColorSpace (ETextureColorSpace)     3  u8 MipCount
 *           4  u32 Width                         8  u32 Height
 *          12  u16 ArraySize 1                  14  u16 Reserved 0
 *          16  u32 MeanColorBits[4]: the mean colour's four floats as raw bit patterns (decision 14)
 *          32  u64 TightBytes: the sum over the mips of width * height * 4 (the upload budget's charge, decision 7)
 *          40  u64 FootprintBytes: the whole chain's footprint total from offset 0 (the GPU budget's charge, decision 8)
 *          48  SCookedTextureMip[MipCount], 32 bytes each:
 *                0 u32 Width   4 u32 Height   8 u32 RowPitch   12 u32 RowCount
 *               16 u16 FirstBulk (its first chunk's place in the bulk table)   18 u16 BulkCount (1, or its bands)
 *               20 u32 RowsPerBand (RowCount unless banded)   24 u64 OffsetInBulk (0, or its offset in the Tail)
 *
 * A reader accepts a payload only when its mip table, sizes and every chunk's RawSize are exactly what PlanTextureChunks
 * gives for its width, height and mip count: a changed layout rule is a new TextureTypeVersion.
 */
namespace frt::assets
{
/**
 * The colour space of a texture (decision 21): the one enum of the settings (`frt.TextureSettings`' ColorSpace, reflected
 * as frt.TextureColorSpace in Pipeline/ImporterTable.cpp), the kernel, the builder, the cooked header, the GPU pool and the
 * GPU scene. The values are stored in cooked headers: pinned.
 */
enum class ETextureColorSpace : uint8
{
	Srgb = 0,     // colour data (base colour, emissive): an sRGB view, mips filtered in linear space
	Linear = 1,   // data (metallic-roughness, occlusion)
	Normal = 2,   // a tangent-space normal map: mips renormalised
};
static_assert(
	static_cast<uint8>(ETextureColorSpace::Srgb) == 0u && static_cast<uint8>(ETextureColorSpace::Linear) == 1u
		&& static_cast<uint8>(ETextureColorSpace::Normal) == 2u,
	"cooked texture headers store these values");
inline constexpr uint32 TextureColorSpaceCount = 3u;

// A cooked texture's texel format: FRT's own numbering, never a DXGI value (§16.5: no cooked format assumes D3D12's).
enum class ETextureFormat : uint16
{
	Rgba8Unorm = 1,   // 4 bytes a texel; the view is RGBA8 or, for Srgb, sRGB RGBA8
};

// frt.Texture's payload layout version (SCookedHeader::TypeVersion).
inline constexpr uint16 TextureTypeVersion = 1u;
inline constexpr FStringLiteral TextureTypeName = "frt.Texture";
// D3D12's copy layout: a row's pitch, a subresource's offset within a range (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT and
// D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, by value: no D3D12 name here).
inline constexpr uint32 TexturePitchAlignment = 256u;
inline constexpr uint32 TexturePlacementAlignment = 512u;
// A mip whose footprint is fewer bytes joins the Tail.
inline constexpr uint32 TextureTailMaxBytes = 65536u;
// The largest chunk: one I/O request (platform::MaxIoRequestBytes, §11.4). A larger mip is split into bands.
inline constexpr uint32 TextureChunkMaxBytes = 16u << 20u;
// The most mips a texture keeps (the kernel caps its chain there) and the largest width or height a texture may have
// (the 2D texture limit of D3D12 and of every desktop Vulkan device).
inline constexpr uint32 MaxTextureMips = 16u;
inline constexpr uint32 MaxTextureDimension = 16384u;
inline constexpr uint32 TextureBytesPerTexel = 4u;
inline constexpr uint32 CookedTexturePayloadBytes = 48u;   // SCookedTexture before its mip table
inline constexpr uint32 CookedTextureMipBytes = 32u;       // one SCookedTextureMip

// "Srgb", "Linear", "Normal": the enum entry names the settings write.
[[nodiscard]] FRT_CORE_API FStringView GetTextureColorSpaceName (ETextureColorSpace Space) noexcept;
// The colour space an entry name names, byte for byte; nullopt for any other text.
[[nodiscard]] FRT_CORE_API std::optional<ETextureColorSpace> ParseTextureColorSpaceName (FStringView Name) noexcept;

// The full mip chain of a Width x Height texture: floor(log2(max(Width, Height))) + 1 (each mip max(1, size >> k)).
[[nodiscard]] FRT_CORE_API uint32 ComputeTextureMipCount (uint32 Width, uint32 Height) noexcept;


// One subresource of a range as GetCopyableFootprints lays out RGBA8 (decision 24).
struct STextureFootprint
{
	uint64 Offset = 0u;     // from the range's start: 0 for the first, then each aligned to TexturePlacementAlignment
	uint32 Width = 0u;      // max(1, Width >> mip)
	uint32 Height = 0u;     // max(1, Height >> mip)
	uint32 RowPitch = 0u;   // RowBytes aligned up to TexturePitchAlignment
	uint32 RowCount = 0u;   // Height (an uncompressed format: one row a texel row)
	uint32 RowBytes = 0u;   // Width * 4: a row's tight bytes, and the last row's whole size

	constexpr bool operator== (const STextureFootprint&) const noexcept = default;
};


/**
 * The footprints of mips [FirstMip, FirstMip + Count) of a Width x Height RGBA8 texture laid out as one range from offset 0,
 * and their total: the last one's offset plus its rows at RowPitch with the last row unpadded (GetCopyableFootprints'
 * TotalBytes). Out receives Count entries, or is empty when only the total is wanted. 0 for an empty range, a zero size or
 * a range past the full chain (ComputeTextureMipCount).
 */
FRT_CORE_API uint64 ComputeTextureFootprints (
	uint32 Width,
	uint32 Height,
	uint32 FirstMip,
	uint32 Count,
	std::span<STextureFootprint> Out) noexcept;

// The footprint total of Rows rows of RowBytes tight bytes at RowPitch: a band's size, or a whole mip's (Rows >= 1).
[[nodiscard]] constexpr uint64 GetTextureRowsBytes (uint32 RowPitch, uint32 RowBytes, uint32 Rows) noexcept
{
	return Rows == 0u ? 0u : static_cast<uint64>(RowPitch) * (Rows - 1u) + RowBytes;
}


// One mip in a cooked header (see the layout above).
struct SCookedTextureMip
{
	uint32 Width = 0u;
	uint32 Height = 0u;
	uint32 RowPitch = 0u;
	uint32 RowCount = 0u;
	uint16 FirstBulk = 0u;      // the bulk table's index of its first chunk (its chunk index is FirstBulk + 1)
	uint16 BulkCount = 0u;      // 1, or its bands
	uint32 RowsPerBand = 0u;    // RowCount unless banded: band b holds rows [b * RowsPerBand, min((b + 1) * RowsPerBand, RowCount))
	uint64 OffsetInBulk = 0u;   // its offset in its first chunk: 0, or its footprint offset in the Tail

	constexpr bool operator== (const SCookedTextureMip&) const noexcept = default;
};


enum class ETextureChunkKind : uint8
{
	Mip,    // one mip, alone
	Band,   // rows of a mip too large for one chunk
	Tail,   // the smallest mips, one subresource range
};


// One bulk chunk of a planned texture, in chunk order (its place in the plan is its place in the bulk table).
struct STextureChunk
{
	ETextureChunkKind Kind = ETextureChunkKind::Mip;
	uint32 Mip = 0u;        // its mip (a band's too); the Tail's first mip
	uint32 MipCount = 1u;   // the Tail's mips; 1 otherwise
	uint32 Band = 0u;       // a band's index within its mip; 0 otherwise
	uint32 FirstRow = 0u;   // a band's first row; 0 otherwise
	uint32 RowCount = 0u;   // a band's rows; a Mip chunk's mip rows; 0 for the Tail
	uint64 RawSize = 0u;    // its bytes: the footprint total of its range

	constexpr bool operator== (const STextureChunk&) const noexcept = default;
};


// A texture's layout (PlanTextureChunks): its mips' table entries and its chunks, with the charges its header records.
struct STexturePlan
{
	uint32 Width = 0u;
	uint32 Height = 0u;
	uint32 MipCount = 0u;
	std::vector<SCookedTextureMip> Mips;   // MipCount entries
	std::vector<STextureChunk> Chunks;     // in chunk order
	uint64 TightBytes = 0u;
	uint64 FootprintBytes = 0u;
};


/**
 * The chunks of a Width x Height texture of MipCount mips (its mip 0 is Width x Height) by decision 23's rules (see the
 * layout above). False with OutError for a zero size, a side past MaxTextureDimension, or a MipCount of 0, past
 * MaxTextureMips or past the full chain.
 */
[[nodiscard]] FRT_CORE_API bool PlanTextureChunks (
	uint32 Width,
	uint32 Height,
	uint32 MipCount,
	STexturePlan& Out,
	FString* OutError = nullptr);

// The builder's value name of a chunk: "Mip<k>", "Mip<k>Band<b>" or "Tail".
[[nodiscard]] FRT_CORE_API FString GetTextureChunkName (const STextureChunk& Chunk);

/**
 * The bytes of Chunk (one of Plan's) from the texture's tight mips (TightMips[k]: mip k's rows of width_k * 4 bytes, no
 * padding, Plan.MipCount of them), in the footprint layout with every padding byte zero. Out is replaced by Chunk.RawSize
 * bytes. False when a mip's size is not its tight size.
 */
[[nodiscard]] FRT_CORE_API bool WriteTextureChunk (
	const STexturePlan& Plan,
	const STextureChunk& Chunk,
	std::span<const std::vector<uint8>> TightMips,
	std::vector<uint8>& Out);

/**
 * The inverse: mip Mip's tight rows, gathered from its chunks (Bulk[i]: the raw bytes of bulk chunk i, in chunk order) as
 * Plan lays them out. Out is replaced by width * height * 4 bytes. False when a chunk Plan names is missing or of another
 * size.
 */
[[nodiscard]] FRT_CORE_API bool ReadTextureMipTight (
	const STexturePlan& Plan,
	uint32 Mip,
	std::span<const std::span<const uint8>> Bulk,
	std::vector<uint8>& Out);


// A cooked texture's Header payload (see the layout above).
struct SCookedTexture
{
	ETextureFormat Format = ETextureFormat::Rgba8Unorm;
	ETextureColorSpace ColorSpace = ETextureColorSpace::Srgb;
	uint32 Width = 0u;
	uint32 Height = 0u;
	uint16 ArraySize = 1u;
	uint32 MeanColorBits[4] = {};
	uint64 TightBytes = 0u;
	uint64 FootprintBytes = 0u;
	std::vector<SCookedTextureMip> Mips;   // its mip count is Mips.size()

	[[nodiscard]] uint32 GetMipCount () const noexcept { return static_cast<uint32>(Mips.size()); }
	// The mean colour (decision 14): the floats whose bits MeanColorBits holds.
	[[nodiscard]] FRT_CORE_API std::array<float, 4> GetMeanColor () const noexcept;
	FRT_CORE_API void SetMeanColor (const float (&Color)[4]) noexcept;
};


// The cooked texture of a plan, in ColorSpace, with no mean colour yet: what a builder fills and writes.
[[nodiscard]] FRT_CORE_API SCookedTexture MakeCookedTexture (const STexturePlan& Plan, ETextureColorSpace ColorSpace);

// XXH3_64 of "frt.Texture": a cooked texture's SCookedHeader::TypeId.
[[nodiscard]] FRT_CORE_API uint64 GetTextureTypeId () noexcept;

// Appends Texture's payload (CookedTexturePayloadBytes, then its mip table).
FRT_CORE_API void WriteCookedTexturePayload (const SCookedTexture& Texture, std::vector<uint8>& Out);

/**
 * Reads a cooked texture from its Header chunk as ReadCookedContainer viewed it: the container's fields (TypeId,
 * TypeVersion, no import, no schema or layout hash), the payload (format, colour space, sizes, array size, reserved bytes,
 * mip count, its exact size) and that its mip table, its charges and its bulk table (one entry per chunk: Index, Kind
 * Bulk, Destination GpuTexture, no flag, RawSize) are exactly what PlanTextureChunks gives for its size and mip count.
 * False with Error naming the first field that is not.
 */
[[nodiscard]] FRT_CORE_API bool ReadCookedTexturePayload (
	const SCookedContainerView& Container,
	SCookedTexture& Out,
	FString& Error);

/**
 * Appends Texture's whole Header chunk through WriteCookedContainer: the container (one bulk entry per chunk of its plan)
 * and the payload. False with OutError, appending nothing, when its size and mip count plan no texture or its mip table is
 * not the plan's.
 */
[[nodiscard]] FRT_CORE_API bool WriteCookedTextureHeader (
	const SCookedTexture& Texture,
	std::vector<uint8>& Out,
	FString* OutError = nullptr);
// ReadCookedContainer, then ReadCookedTexturePayload.
[[nodiscard]] FRT_CORE_API bool ReadCookedTextureHeader (
	std::span<const uint8> Header,
	SCookedTexture& Out,
	FString& Error);


/**
 * `Settings.Variants` (decision 26): a String setting of space-separated colour-space names ("Linear", "Linear Normal"),
 * each a sub-asset `variant:<Space>` built in that space beside the main asset, which is built in the main ColorSpace.
 * Out receives the listed spaces in enum order (Srgb, Linear, Normal). False, with Error saying which name, for a name
 * that is no colour space (names are matched byte for byte, as enum settings are), a name listed twice, or Main itself.
 * Empty text: no variant. Separators are spaces and tabs.
 */
[[nodiscard]] FRT_CORE_API bool ParseTextureVariants (
	FStringView Text,
	ETextureColorSpace Main,
	std::vector<ETextureColorSpace>& Out,
	FString& Error);
// A variant's sub-asset label: "variant:Srgb", "variant:Linear", "variant:Normal".
[[nodiscard]] FRT_CORE_API FStringView TextureVariantLabel (ETextureColorSpace Space) noexcept;
// The colour space a variant label names, byte for byte; nullopt for any other label.
[[nodiscard]] FRT_CORE_API std::optional<ETextureColorSpace> ParseTextureVariantLabel (FStringView Label) noexcept;
}
