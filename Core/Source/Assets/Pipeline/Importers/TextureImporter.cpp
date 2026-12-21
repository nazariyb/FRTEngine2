#include "Assets/Pipeline/Importers/ImporterUtils.h"

#include <algorithm>
#include <iterator>
#include <span>
#include <vector>

// The implementation is compiled once, in the texture kernel (Pipeline/Builders/TextureKernel.cpp, M8 decision 20): this
// file sees only the declarations (stbi_failure_reason after GetImageInfo, on this thread).
#include <stb_image.h>

#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/TextureImport.h"
#include "Assets/Types/TextureTypes.h"
#include "Platform/BlockingFileReader.h"


namespace frt::assets::importers
{
namespace
{
// Enough for the header of every format stb reads: PNG's IHDR, TGA's and BMP's fixed headers, and JPEG's SOF
// after the usual APP segments.
constexpr uint32 HeaderPrefixBytes = 64u * 1024u;
// Only two formats can keep what stb needs past the prefix: a JPEG's SOF after large APP segments (an EXIF
// thumbnail, an ICC profile) and a paletted PNG's PLTE / tRNS after large ancillary chunks. Such a file is read
// further in growing steps (x4 from 256 KiB) up to this cap; anything else - or a file whose signature is neither
// - fails from the prefix, so a large misnamed or corrupt file costs a worker 64 KiB, not the whole file.
constexpr uint64 FirstLongerReadBytes = 256u * 1024u;
constexpr uint64 MaxHeaderReadBytes = 16u * 1024u * 1024u;

/**
 * Texture (§7.11, Analyze in M3): the image's header facts - Width, Height, Channels as stored in the file (1
 * grey, 2 grey + alpha, 3 RGB, 4 RGBA, as stb_image counts them: a palette with transparency counts 4) and
 * HasAlpha (2 or 4 channels). Reads a header prefix through Platform/ (a JPEG or PNG further, up to 16 MiB, when
 * its header lies past it) and hands stb bytes only, never a file name; decodes and hashes nothing. Since M8 it also
 * declares one sub-asset `variant:<Space>` per name of Settings.Variants (decision 26), after checking them first, before
 * any read, and names the Texture builder (Pipeline/Builders/TextureBuilder.h) for the image and each variant (decision
 * 22). The mean colour is the cooked header's, published at residency; its registry tag (MeanColor) arrives with its
 * first reader, M11 (M8 decision 14). Since M9c, bytes starting with `8BPS` (a `.psd` pinned to this importer) are analyzed
 * as Texture.Psd analyzes them, since stb's PSD path is compiled out and the build reads them with the PSD reader.
 */
class CTextureImporter final : public IAssetImporter
{
public:
	const SImporterDesc& GetInfo () const noexcept override
	{
		static const SImporterDesc* const desc = FindImporter("Texture");
		return *desc;
	}

	bool Analyze (const SAnalyzeInput& In, const SResolvedSettings& Settings, SAnalyzeResult& Out) const override
	{
		std::vector<ETextureColorSpace> variants;
		if (!ReadTextureVariants(In, Settings, Out, variants))
		{
			return false;
		}
		platform::CBlockingFileReader reader;
		FString error;
		if (!reader.Open(In.Path, &error))
		{
			Out.bSourceChanged = reader.GetLastFailure() == platform::EFileFailure::InUse;
			Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("cannot open the image: {}", error)));
			return false;
		}
		const uint64 size = reader.GetSize();
		std::vector<uint8> bytes;
		// Reads the file's bytes up to Length (or its end) into `bytes`; false on a read failure, reported.
		const auto readUpTo = [&] (uint64 Length)
		{
			const size_t had = bytes.size();
			bytes.resize(static_cast<size_t>(std::min(Length, size)));
			const std::optional<uint64> read = had < bytes.size()
				? reader.ReadAt(had, std::span<uint8>(bytes).subspan(had), &error) : std::optional<uint64>(0u);
			if (!read)
			{
				Out.bSourceChanged = reader.GetLastFailure() == platform::EFileFailure::InUse;
				Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("cannot read the image: {}", error)));
				return false;
			}
			bytes.resize(had + static_cast<size_t>(*read));
			return true;
		};
		if (!readUpTo(HeaderPrefixBytes))
		{
			return false;
		}
		// A Photoshop file - a `.psd` a rule or a meta pins to this importer, or one under another extension - is read as
		// Texture.Psd reads it: stb's PSD path is compiled out (M9c decision 9), and the build decodes it with the PSD reader
		// (DecodeTextureImage's `8BPS` dispatch), so its tags and IMP011 come from the same reader.
		static constexpr uint8 PsdSignature[] = { '8', 'B', 'P', 'S' };
		if (bytes.size() >= std::size(PsdSignature) && std::equal(std::begin(PsdSignature), std::end(PsdSignature), bytes.begin()))
		{
			reader.Close();
			return GetPsdImporter().Analyze(In, Settings, Out);
		}
		std::optional<SImageInfo> info = GetImageInfo(bytes);
		if (!info && MayNeedMoreThanThePrefix(bytes))
		{
			for (uint64 length = FirstLongerReadBytes; !info && bytes.size() < size && length <= MaxHeaderReadBytes; length *= 4u)
			{
				const size_t had = bytes.size();
				if (!readUpTo(length))
				{
					return false;
				}
				if (bytes.size() == had)
				{
					break;   // the file ended early (it is shrinking)
				}
				info = GetImageInfo(bytes);
			}
			if (!info && bytes.size() < size)
			{
				Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format(
					"stb_image found no image header in the first {} of the image's {} bytes (it reads at most {} MiB for one)",
					bytes.size(), size, MaxHeaderReadBytes / (1024u * 1024u))));
				return false;
			}
		}
		reader.Close();
		if (!info && size == 0u)
		{
			Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, "the image file is empty"));
			return false;
		}
		if (!info)
		{
			const char* reason = stbi_failure_reason();
			Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("stb_image cannot read the image's header: {}",
				reason != nullptr ? FStringView(reason) : FStringView("unknown format"))));
			return false;
		}

		AddTextureRecord(Out, info->Width, info->Height, info->Channels, info->Channels == 2 || info->Channels == 4, variants);
		return true;
	}

	// The Texture builder for the image (SubId 0) and for each `variant:<Space>` sub-asset Analyze declared (M8 decisions
	// 22, 26): every one a step of its own, built in its own space. A sub-entry of another label names no build.
	void GetBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out) const override
	{
		GetTextureBuilds(Analysis, Out);
	}
};
}

const IAssetImporter& GetTextureImporter () noexcept
{
	static const CTextureImporter importer;
	return importer;
}
}
