#pragma once

#include <optional>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Pipeline/Builders/TextureKernel.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"


/**
 * The PSD composite reader (M9c decisions 9 and 10; AssetManager-Design §7.12's Texture.Psd row as amended): the engine's
 * own reader of a Photoshop file's flattened composite - the "image data" section after the layers, which Photoshop writes
 * when "Maximize Compatibility" is on - instead of stb_image's PSD path, which TextureKernel.cpp compiles out (STBI_NO_PSD).
 * stb 2.30 refuses Grayscale, decodes 16-bit RLE wrongly (it unpacks w bytes of a 2w-byte row) and takes every fourth channel
 * for transparency, un-matting it against white; in a PSD that channel is the merged result's transparency only when the
 * layer count is negative, and otherwise a saved alpha channel or selection.
 *
 * What it reads: version 1 (PSD) only; colour modes RGB (3) and Grayscale (1, expanded to RGB); 8 or 16 bits per channel
 * (16 to 8 by `>> 8`, stb's rule); a composite stored raw (0) or PackBits RLE (1, its row byte counts read per channel and
 * row, a 16-bit row 2w bytes). The first channel past the colour ones is alpha only when the layer count is negative - the
 * layer info's, or in a 16- or 32-bit file whose layer info is empty, that of its `Lr16` / `Lr32` block - and then the
 * colour is un-matted against white exactly as stb does (the same float arithmetic, so an 8-bit RGBA composite decodes to
 * stb's bytes); otherwise alpha is 255 and every channel past the colour ones is ignored. A missing version info resource
 * (0x0421) means a real composite: Photoshop always writes one, GIMP, Krita and others often do not; only an explicit
 * hasRealMergedData of 0 is the blank composite of a file saved without "Maximize Compatibility".
 *
 * Every read is bounds-checked: a truncated file is a failure naming its offset, never a read past the bytes given. Pure -
 * spans in, std::vector out - and a source of the Texture row (Assets/BuilderVersions.inl): the Texture.Psd importer's
 * Analyze reads the header through ReadPsdInfo (its ranged reads) and CheckPsdSupported, and the Texture builder decodes through
 * DecodeTextureImage, which sends a file starting with `8BPS` here. Any thread.
 */
namespace frt::assets
{
// The fixed header ("8BPS", version, reserved, channels, height, width, depth, colour mode).
inline constexpr uint32 PsdHeaderBytes = 26u;

// The colour modes of the file header (Adobe's numbers).
enum class EPsdColorMode : uint16
{
	Bitmap = 0,
	Grayscale = 1,
	Indexed = 2,
	Rgb = 3,
	Cmyk = 4,
	Multichannel = 7,
	Duotone = 8,
	Lab = 9,
};


// What ReadPsdInfo read of a file: its header, the version info resource, the layer count and where the composite is.
struct SPsdInfo
{
	uint16 Version = 0u;    // 1 PSD, 2 PSB (the large document format)
	uint16 Channels = 0u;   // the composite's channels: the colour ones, then alpha and spot channels
	uint32 Width = 0u;
	uint32 Height = 0u;
	uint16 Depth = 0u;                // bits per channel
	uint16 ColorMode = 0u;            // EPsdColorMode's numbers
	bool bVersionInfo = false;        // image resource 0x0421 is present
	bool bRealMergedData = true;      // its hasRealMergedData; true without one
	uint64 LayerSectionOffset = 0u;   // the layer and mask section's data, after its length
	uint64 LayerSectionLength = 0u;
	int32 LayerCount = 0;                // negative: the first alpha channel is the merged result's transparency
	uint64 CompositeOffset = 0u;         // the composite: its 2-byte compression, then the data
	std::optional<uint16> Compression;   // read when the bytes given reach it (else the caller reads CompositeOffset's two)
	// Set (non-zero) by a ReadPsdInfo over a prefix that failed only because the prefix ends before what it must read next:
	// call again with at least the file's first PrefixBytesNeeded bytes (a later field may ask again). 0 for every other failure.
	uint64 PrefixBytesNeeded = 0u;

	// The colour channels: 1 for Grayscale, 3 otherwise.
	[[nodiscard]] uint32 GetColorChannels () const noexcept
	{
		return ColorMode == static_cast<uint16>(EPsdColorMode::Grayscale) ? 1u : 3u;
	}

	// Whether the composite carries the merged result's transparency (a negative layer count, and a channel for it).
	[[nodiscard]] bool HasMergedAlpha () const noexcept { return LayerCount < 0 && Channels > GetColorChannels(); }
};


// Where ReadPsdInfo gets a PSD's bytes: Length bytes at Offset (ReadPsdInfo checked they lie inside the file), valid until
// the next call, or an empty optional with OutError saying why they cannot be had. Asked for field by field, at most 12 bytes
// at a time.
using FPsdBytes = TFunctionRef<std::optional<std::span<const uint8>>(uint64 Offset, uint64 Length, FString& OutError)>;

/**
 * The header of a PSD file of FileSize bytes through Bytes: the header, the colour mode data's length, the image resources
 * walked block header by block header to resource 0x0421 (a block's data is passed over by its size, never asked for: a
 * thumbnail, an ICC profile or Photoshop's XMP of any size costs nothing), the layer and mask section's length and its layer
 * count's sign, the composite's offset and its compression. A version 2 file stops after the header (CheckPsdSupported
 * refuses it). False with OutError for a file that is no PSD or is damaged (an RGB or Grayscale header with fewer channels
 * than its colour ones, a section or a resource block passing the file's end, a block of the layer section - the layer info,
 * the global layer mask info, a tagged block before the layer count - passing that section's end, with its offset), or when
 * Bytes fails (its error, with the field and offset asked for).
 */
[[nodiscard]] FRT_CORE_API bool ReadPsdInfo (FPsdBytes Bytes, uint64 FileSize, SPsdInfo& Out, FString& OutError);

/**
 * ReadPsdInfo over Prefix, the file's first bytes (the whole file at most): the composite's compression only when Prefix
 * reaches it. A field past Prefix fails the call with Out.PrefixBytesNeeded set: call again with at least the file's first
 * PrefixBytesNeeded bytes (a later field may ask again; never past the composite's compression field).
 */
[[nodiscard]] FRT_CORE_API bool ReadPsdInfo (
	std::span<const uint8> Prefix,
	uint64 FileSize,
	SPsdInfo& Out,
	FString& OutError);

/**
 * Whether the reader takes Info's composite (decision 10), else false with OutMessage the IMP011 text - one function, so
 * Analyze and the build say the same: version 2 ("large document format: save as PSD"); a colour mode other than RGB and
 * Grayscale ("convert to RGB"); a depth other than 8 and 16, 32-bit float included ("convert to 8 or 16 bits per channel");
 * hasRealMergedData 0, or a composite compression other than raw and RLE ("re-save with Maximize Compatibility"). An
 * unknown Compression is not checked.
 */
[[nodiscard]] FRT_CORE_API bool CheckPsdSupported (const SPsdInfo& Info, FString& OutMessage);

/**
 * The composite of the PSD File (the whole file) as RGBA8, rows top to bottom (STextureImage). False with OutError for a
 * file ReadPsdInfo refuses, one CheckPsdSupported refuses (then *bOutUnsupported is set: IMP011), and composite data that is
 * damaged or cut short (with its offset; every channel the header counts must be in the file, the ones past the planes read
 * too), or an image of more than INT_MAX bytes as RGBA8 (stb's limit).
 */
[[nodiscard]] FRT_CORE_API bool DecodePsdComposite (
	std::span<const uint8> File,
	STextureImage& Out,
	FString& OutError,
	bool* bOutUnsupported = nullptr);
}
