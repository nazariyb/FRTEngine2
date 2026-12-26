#include "Assets/Pipeline/Importers/ImporterUtils.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <optional>
#include <span>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/Builders/PsdKernel.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/TextureImport.h"
#include "Assets/Types/TextureTypes.h"
#include "Platform/BlockingFileReader.h"
#include "Platform/FileSystem.h"


namespace frt::assets::importers
{
namespace
{
#if FRT_WITH_DEV_TOOLS
std::atomic<void (*)(const std::filesystem::path&, uint32)> ReadHook { nullptr };
#endif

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
 * walked block header by block header, never their data, nor anything past the composite's two-byte compression field, the
 * file stat'ed before and after (a change, or a read shorter than its size, is bSourceChanged) - then CheckPsdSupported (the one check the build makes too, so both report the same IMP011 text) and the tags: Width,
 * Height, Channels (the composite's colour channels, plus one when it carries the merged result's transparency) and HasAlpha
 * (true only then). It decodes and hashes nothing (ContentHash nullopt). The Texture builder decodes the composite (PsdKernel.h); GetBuilds is
 * TextureImport's shape. `.psb` stays unclaimed. In no builder row.
 */
class CPsdImporter final : public IAssetImporter
{
public:
	virtual const SImporterDesc& GetInfo () const noexcept override
	{
		static const SImporterDesc* const desc = FindImporter("Texture.Psd");
		return *desc;
	}

	virtual bool Analyze (
		const SAnalyzeInput& In,
		const SResolvedSettings& Settings,
		SAnalyzeResult& Out) const override
	{
		std::vector<ETextureColorSpace> variants;
		if (!ReadTextureVariants(In, Settings, Out, variants))
		{
			return false;
		}
		// The file is stat'ed before the first read and after the last, as Krita's ranged reads are (decision 6): a save that
		// removes the target and copies a temporary over it (Krita's, whose exports include PSD) is read while it is written,
		// and fields from two versions of the file - the header from one, the layer count from the next - describe neither.
		FString error;
		const std::optional<platform::SFileStat> before = platform::Stat(In.Path, &error);
		if (!before.has_value() || before->bDirectory)
		{
			Out.Diagnostics.push_back(MakeFileDiagnostic(
				In, ESeverity::Error,
				FString::Format("cannot open the PSD: {}", before.has_value() ? FString("it is a directory") : error)));
			return false;
		}
		platform::CBlockingFileReader reader;
		if (!reader.Open(In.Path, &error))
		{
			Out.bSourceChanged = reader.GetLastFailure() == platform::EFileFailure::InUse
				|| reader.GetLastFailure() == platform::EFileFailure::NotFound;
			Out.Diagnostics.push_back(
				MakeFileDiagnostic(In, ESeverity::Error, FString::Format("cannot open the PSD: {}", error)));
			return false;
		}
		const uint64 size = reader.GetSize();
		bool bMoved = size != before->Size;   // the file changed, or a read found it shorter than its size
		// The file's bytes for ReadPsdInfo, a range at a time: a field inside the range in hand is a span of it, any other
		// reads a range at its offset (decision 9's bounded reads; at most MaxReadBytes in all).
		std::vector<uint8> range;
		uint64 rangeAt = 0u;
		uint64 readBytes = 0u;
		uint32 reads = 0u;
		enum class EReadFault : uint8
		{
			None,
			Failed,    // ReadAt failed (readError says why)
			TooMuch,   // MaxReadBytes reached
		};
		EReadFault fault = EReadFault::None;
		FString readError;
		const auto bytes = [&] (uint64 Offset, uint64 Length, FString& Error) -> std::optional<std::span<const uint8>>
		{
			if (Offset >= rangeAt && Offset - rangeAt <= range.size() && range.size() - (Offset - rangeAt) >= Length)
			{
				return std::span<const uint8>(range).subspan(
					static_cast<size_t>(Offset - rangeAt), static_cast<size_t>(Length));
			}
			// Offset + Length <= size: ReadPsdInfo checked it.
			const uint64 length =
				(std::min)(size - Offset, (std::max)(Length, readBytes == 0u ? FirstRangeBytes : RangeBytes));
			if (readBytes + length > MaxReadBytes)
			{
				fault = EReadFault::TooMuch;
				Error = FString::Format(
					"FRT reads at most {} MiB of a PSD's header sections", MaxReadBytes / (1024u * 1024u));
				return std::nullopt;
			}
#if FRT_WITH_DEV_TOOLS
			if (reads > 0u)
			{
				if (void (*const hook)(const std::filesystem::path&, uint32) = ReadHook.load(std::memory_order_acquire);
					hook != nullptr)
				{
					hook(In.Path, reads);
				}
			}
#endif
			++reads;
			range.resize(static_cast<size_t>(length));
			rangeAt = Offset;
			const std::optional<uint64> read = reader.ReadAt(Offset, range, &readError);
			if (!read.has_value())
			{
				fault = EReadFault::Failed;
				bMoved = bMoved || reader.GetLastFailure() == platform::EFileFailure::InUse;
				range.clear();
				Error = readError;
				return std::nullopt;
			}
			readBytes += *read;
			range.resize(static_cast<size_t>(*read));
			if (*read < length)
			{
				// Fewer bytes than the size said lie there, whether or not the field is among them: the file is shrinking.
				bMoved = true;
			}
			if (*read < Length)
			{
				Error = FString::Format("{} bytes at {} hold only {}", Length, Offset, *read);
				return std::nullopt;
			}
			return std::span<const uint8>(range).first(static_cast<size_t>(Length));
		};
		SPsdInfo info;
		const bool bRead = ReadPsdInfo(bytes, size, info, error);
		reader.Close();
		const std::optional<platform::SFileStat> after = platform::Stat(In.Path);
		if (bMoved || !after.has_value() || after->bDirectory || after->Size != before->Size
			|| after->LastWriteTime != before->LastWriteTime || !(after->Identity == before->Identity))
		{
			Out.bSourceChanged = true;
			Out.Diagnostics.push_back(MakeFileDiagnostic(
				In, ESeverity::Error,
				"the PSD changed while it was read (a save still copying it?): it is read again once it settles"));
			return false;
		}
		if (!bRead)
		{
			Out.Diagnostics.push_back(MakeFileDiagnostic(
				In, ESeverity::Error,
				fault == EReadFault::Failed
					? FString::Format("cannot read the PSD: {}", readError)
					: FString::Format("the PSD cannot be read: {}", error)));
			return false;
		}
		FString unsupported;
		if (!CheckPsdSupported(info, unsupported))
		{
			Out.Diagnostics.push_back(MakeFileDiagnostic(
				In, ESeverity::Error, FString::Format("the PSD's composite cannot be read: {}", unsupported), Imp011));
			return false;
		}
		const bool bAlpha = info.HasMergedAlpha();
		AddTextureRecord(Out, info.Width, info.Height, info.GetColorChannels() + (bAlpha ? 1u : 0u), bAlpha, variants);
		return true;
	}

	virtual void GetBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out) const override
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

#if FRT_WITH_DEV_TOOLS
void SetPsdReadHookForTest (void (*Hook)(const std::filesystem::path& File, uint32 Read))
{
	ReadHook.store(Hook, std::memory_order_release);
}
#endif
}
