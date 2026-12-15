#include "Assets/Pipeline/Importers/ImporterUtils.h"

#include <algorithm>
#include <span>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/Builders/PsdKernel.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/TextureImport.h"
#include "Assets/Types/TextureTypes.h"
#include "Platform/BlockingFileReader.h"


namespace frt::assets::importers
{
namespace
{
// The first read, and the step the prefix grows by: the header and the usual image resources fit in one.
constexpr uint64 PrefixBlockBytes = 64u * 1024u;
// The most of a file's start Analyze reads for its header sections (the image resources - thumbnails, an ICC profile, XMP -
// and the layer count), as the Texture importer's header reads stop at 16 MiB: a file whose sections pass it fails, saying so.
constexpr uint64 MaxPrefixBytes = 16u * 1024u * 1024u;

/**
 * Texture.Psd (§7.11, §7.12; M9c decisions 9, 10 and 12): a Photoshop file's flattened composite is a texture with the
 * Texture importer's record and settings (TextureImport.h). Analyze reads the file's start through bounded ReadAt calls - a
 * 64 KiB block, then grown block by block while the image resources or the layer section's length and count need it, never
 * past the composite's offset - and the composite's two-byte compression field, then ReadPsdInfo and CheckPsdSupported (the
 * one check the build makes too, so both report the same IMP011 text) and the tags: Width, Height, Channels (the composite's
 * colour channels, plus one when it carries the merged result's transparency) and HasAlpha (true only then). It decodes and
 * hashes nothing (ContentHash nullopt). The Texture builder decodes the composite (PsdKernel.h); GetBuilds is
 * TextureImport's shape. `.psb` stays unclaimed. In no builder row.
 */
class CPsdImporter final : public IAssetImporter
{
public:
	const SImporterDesc& GetInfo () const noexcept override
	{
		static const SImporterDesc* const desc = FindImporter("Texture.Psd");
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
			Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("cannot open the PSD: {}", error)));
			return false;
		}
		const uint64 size = reader.GetSize();
		// Reads Length bytes at Offset into Out (whatever the file holds there); false on a read failure, reported.
		const auto readAt = [&] (uint64 Offset, uint64 Length, std::vector<uint8>& Bytes, size_t At)
		{
			Bytes.resize(At + static_cast<size_t>(Length));
			const std::optional<uint64> read = reader.ReadAt(Offset, std::span<uint8>(Bytes).subspan(At), &error);
			if (!read)
			{
				Out.bSourceChanged = reader.GetLastFailure() == platform::EFileFailure::InUse;
				Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("cannot read the PSD: {}", error)));
				return false;
			}
			Bytes.resize(At + static_cast<size_t>(*read));
			return true;
		};

		std::vector<uint8> prefix;
		if (!readAt(0u, (std::min)(size, PrefixBlockBytes), prefix, 0u))
		{
			return false;
		}
		SPsdInfo info;
		while (!ReadPsdInfo(prefix, size, info, error))
		{
			if (info.PrefixBytesNeeded == 0u)
			{
				Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("the PSD cannot be read: {}", error)));
				return false;
			}
			if (info.PrefixBytesNeeded > MaxPrefixBytes)
			{
				Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format(
					"the PSD's header sections need its first {} bytes; FRT reads at most {} MiB of them ({})", info.PrefixBytesNeeded,
					MaxPrefixBytes / (1024u * 1024u), error)));
				return false;
			}
			// Whole blocks up to what ReadPsdInfo needs, never past the file's end.
			const uint64 want = (std::min)(size, (info.PrefixBytesNeeded + PrefixBlockBytes - 1u) / PrefixBlockBytes * PrefixBlockBytes);
			const size_t had = prefix.size();
			if (!readAt(had, want - had, prefix, had))
			{
				return false;
			}
			if (prefix.size() < info.PrefixBytesNeeded)
			{
				Out.bSourceChanged = true;   // shorter than its size said: it is being written
				Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, "the PSD changed while it was read: it is read again once it settles"));
				return false;
			}
		}
		if (!info.Compression.has_value() && info.Version == 1u)
		{
			std::vector<uint8> field;
			if (!readAt(info.CompositeOffset, 2u, field, 0u))
			{
				return false;
			}
			if (field.size() < 2u)
			{
				Out.bSourceChanged = true;
				Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, "the PSD changed while it was read: it is read again once it settles"));
				return false;
			}
			info.Compression = static_cast<uint16>((field[0] << 8u) | field[1]);
		}
		reader.Close();
		FString unsupported;
		if (!CheckPsdSupported(info, unsupported))
		{
			Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("the PSD's composite cannot be read: {}", unsupported), Imp011));
			return false;
		}
		const bool bAlpha = info.HasMergedAlpha();
		AddTextureRecord(Out, info.Width, info.Height, info.GetColorChannels() + (bAlpha ? 1u : 0u), bAlpha, variants);
		return true;
	}

	void GetBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out) const override
	{
		GetTextureBuilds(Analysis, Out);
	}
};
}

const IAssetImporter& GetPsdImporter () noexcept
{
	static const CPsdImporter importer;
	return importer;
}
}
