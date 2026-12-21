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
// The ranges Analyze reads: the first holds the header and the usual image resources; a field past the range in hand reads
// a smaller one at its offset, so a large resource block's data (a thumbnail, an ICC profile, Photoshop's XMP with its
// document ancestors) is passed over unread.
constexpr uint64 FirstRangeBytes = 64u * 1024u;
constexpr uint64 RangeBytes = 4u * 1024u;
// The most Analyze reads of a file in all, as the Texture importer's header reads stop at 16 MiB. A real file needs a few
// ranges (one per large resource block, and the layer section's fields); only a damaged walk of thousands of far-apart
// blocks reaches it, and fails.
constexpr uint64 MaxReadBytes = 16u * 1024u * 1024u;

/**
 * Texture.Psd (§7.11, §7.12; M9c decisions 9, 10 and 12): a Photoshop file's flattened composite is a texture with the
 * Texture importer's record and settings (TextureImport.h). Analyze reads the header sections through ReadPsdInfo over
 * bounded ReadAt ranges - the file's first 64 KiB, then 4 KiB at each field past the range in hand: the image resources are
 * walked block header by block header, never their data, nor anything past the composite's two-byte compression field -
 * then CheckPsdSupported (the one check the build makes too, so both report the same IMP011 text) and the tags: Width,
 * Height, Channels (the composite's colour channels, plus one when it carries the merged result's transparency) and HasAlpha
 * (true only then). It decodes and hashes nothing (ContentHash nullopt). The Texture builder decodes the composite (PsdKernel.h); GetBuilds is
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
		// The file's bytes for ReadPsdInfo, a range at a time: a field inside the range in hand is a span of it, any other
		// reads a range at its offset (decision 9's bounded reads; at most MaxReadBytes in all).
		std::vector<uint8> range;
		uint64 rangeAt = 0u;
		uint64 readBytes = 0u;
		enum class EReadFault : uint8
		{
			None,
			Failed,    // ReadAt failed (readError says why)
			Short,     // the file held fewer bytes than its size said: it is being written
			TooMuch,   // MaxReadBytes reached
		};
		EReadFault fault = EReadFault::None;
		FString readError;
		const auto bytes = [&] (uint64 Offset, uint64 Length, FString& Error) -> std::optional<std::span<const uint8>>
		{
			if (Offset >= rangeAt && Offset - rangeAt <= range.size() && range.size() - (Offset - rangeAt) >= Length)
			{
				return std::span<const uint8>(range).subspan(static_cast<size_t>(Offset - rangeAt), static_cast<size_t>(Length));
			}
			// Offset + Length <= size: ReadPsdInfo checked it.
			const uint64 length = (std::min)(size - Offset, (std::max)(Length, readBytes == 0u ? FirstRangeBytes : RangeBytes));
			if (readBytes + length > MaxReadBytes)
			{
				fault = EReadFault::TooMuch;
				Error = FString::Format("FRT reads at most {} MiB of a PSD's header sections", MaxReadBytes / (1024u * 1024u));
				return std::nullopt;
			}
			range.resize(static_cast<size_t>(length));
			rangeAt = Offset;
			const std::optional<uint64> read = reader.ReadAt(Offset, range, &readError);
			if (!read.has_value())
			{
				fault = EReadFault::Failed;
				range.clear();
				Error = readError;
				return std::nullopt;
			}
			readBytes += *read;
			range.resize(static_cast<size_t>(*read));
			if (*read < Length)
			{
				fault = EReadFault::Short;
				Error = FString::Format("{} bytes at {} hold only {}", Length, Offset, *read);
				return std::nullopt;
			}
			return std::span<const uint8>(range).first(static_cast<size_t>(Length));
		};
		SPsdInfo info;
		if (!ReadPsdInfo(bytes, size, info, error))
		{
			switch (fault)
			{
				case EReadFault::Failed:
					Out.bSourceChanged = reader.GetLastFailure() == platform::EFileFailure::InUse;
					Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("cannot read the PSD: {}", readError)));
					break;
				case EReadFault::Short:
					Out.bSourceChanged = true;
					Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, "the PSD changed while it was read: it is read again once it settles"));
					break;
				case EReadFault::TooMuch:
				case EReadFault::None:
					Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("the PSD cannot be read: {}", error)));
					break;
			}
			return false;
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
