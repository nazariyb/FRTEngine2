#include "Assets/Pipeline/Importers/ImporterUtils.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <optional>
#include <span>
#include <vector>

// The implementation is compiled once, in the texture kernel (Pipeline/Builders/TextureKernel.cpp): this file sees only the
// declarations (stbi_failure_reason after GetImageInfo, on this thread).
#include <stb_image.h>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/KritaTranslate.h"
#include "Assets/Pipeline/Importers/TextureImport.h"
#include "Assets/Pipeline/ZipRead.h"
#include "Assets/Types/TextureTypes.h"
#include "Platform/BlockingFileReader.h"
#include "Platform/FileSystem.h"


namespace frt::assets::importers
{
namespace
{
#if FRT_WITH_DEV_TOOLS
std::atomic<void (*) (const std::filesystem::path&, uint32)> ReadHook { nullptr };
#endif

// The most of a mimetype entry read: its value is one of two short names.
constexpr uint64 MaxMimetypeBytes = 256u;

/**
 * The importer's one ranged-read helper (M9c decision 6): every read of Analyze - the tail, an entry's local header, its data
 * - goes through it, and it stats the file before the first read and after the last. Krita's own save removes the target
 * and copies its temporary over it, so the folder sees a non-atomic copy, which a slow copy can leave still longer than the
 * watcher's settle window: a fault found while the stat moved is a file still being written (the registry retries after the
 * settle window), one found with a stable stat is a damaged archive.
 */
class CRangedReads
{
public:
	// Stats and opens Path; false with Error when it cannot (bInUse: it is being written, or went, since the stat).
	bool Open (const std::filesystem::path& Path, FString& Error)
	{
		File = Path;
		Before = platform::Stat(Path, &Error);
		if (!Before.has_value() || Before->bDirectory)
		{
			Error = Before.has_value() ? FString("it is a directory") : Error;
			return false;
		}
		if (!Reader.Open(Path, &Error))
		{
			bInUse = Reader.GetLastFailure() == platform::EFileFailure::InUse || Reader.GetLastFailure() == platform::EFileFailure::NotFound;
			return false;
		}
		bMoved = Reader.GetSize() != Before->Size;
		return true;
	}

	[[nodiscard]] uint64 GetSize () const noexcept { return Before.has_value() ? Before->Size : 0u; }
	[[nodiscard]] bool WasInUse () const noexcept { return bInUse; }

	// Exactly Length bytes at Offset into Out; false with Error when the read fails or the file holds fewer there.
	bool Read (uint64 Offset, uint64 Length, std::vector<uint8>& Out, FString& Error)
	{
#if FRT_WITH_DEV_TOOLS
		if (Reads > 0u)
		{
			if (void (*const hook) (const std::filesystem::path&, uint32) = ReadHook.load(std::memory_order_acquire); hook != nullptr)
			{
				hook(File, Reads);
			}
		}
#endif
		++Reads;
		Out.resize(static_cast<size_t>(Length));
		const std::optional<uint64> read = Reader.ReadAt(Offset, Out, &Error);
		if (!read.has_value())
		{
			bMoved = bMoved || Reader.GetLastFailure() == platform::EFileFailure::InUse;
			Out.clear();
			return false;
		}
		if (*read != Length)
		{
			// Shorter than the stat said: truncated while it was read.
			bMoved = true;
			Error = FString::Format("{} bytes at {} hold only {}", Length, Offset, *read);
			Out.clear();
			return false;
		}
		return true;
	}

	// Closes the file and stats it again: true when every read came from one version of it (size, write time, identity).
	bool Finish ()
	{
		Reader.Close();
		const std::optional<platform::SFileStat> after = platform::Stat(File);
		return !bMoved && after.has_value() && Before.has_value() && after->Size == Before->Size && after->LastWriteTime == Before->LastWriteTime
			&& after->Identity == Before->Identity && !after->bDirectory;
	}

private:
	std::filesystem::path File;
	std::optional<platform::SFileStat> Before;
	platform::CBlockingFileReader Reader;
	uint32 Reads = 0u;
	bool bMoved = false;
	bool bInUse = false;
};

// What the archive's reads gave.
enum class EArchive : uint8
{
	Ok,
	Fault,            // a read failed, or the archive is damaged (Error says what): torn or damaged by the stat
	NoMergedImage,    // a whole archive without a root mergedimage.png: IMP011
	TooLarge,         // its mergedimage.png is past decision 5's cap, as its directory says (Error says what): no damage
};

// Entry's local header, read through Reads and checked against the central directory: OutDataOffset, where its data starts.
bool ReadLocalHeader (CRangedReads& Reads, const SZipEntry& Entry, uint64& OutDataOffset, FString& Error)
{
	std::vector<uint8> header;
	const uint64 length = (std::min)(uint64 { ZipLocalHeaderBytes } + Entry.NameBytes, Reads.GetSize() - Entry.LocalHeaderOffset);
	if (!Reads.Read(Entry.LocalHeaderOffset, length, header, Error))
	{
		Error = FString::Format("the local header of '{}' cannot be read: {}", Entry.Name, Error);
		return false;
	}
	return ReadZipLocalHeader(header, Entry, Reads.GetSize(), OutDataOffset, Error) == EZipRead::Ok;
}

// Entry whole, with decision 5's cap: its local header and data read as one range and extracted (its CRC-32 checked).
// ExtractZipEntry's answer (Unsupported: encrypted, or a method FRT does not read), and Damaged for a read that fails too
// (Error says which; the helper's stat tells a torn file from a damaged one).
EZipRead ReadWholeEntry (CRangedReads& Reads, const SZipEntry& Entry, std::vector<uint8>& Out, FString& Error)
{
	uint64 dataOffset = 0u;
	if (!ReadLocalHeader(Reads, Entry, dataOffset, Error))
	{
		return EZipRead::Damaged;
	}
	if (Entry.UncompressedSize > ZipEntryMaxBytes || Entry.CompressedSize > ZipEntryMaxBytes)
	{
		// Refused before its region is read (decision 5's cap).
		Error = FString::Format("'{}' is {} bytes uncompressed ({} compressed): FRT extracts at most {} MiB",
			Entry.Name, Entry.UncompressedSize, Entry.CompressedSize,
			ZipEntryMaxBytes / (1024u * 1024u));
		return EZipRead::TooLarge;
	}
	std::vector<uint8> region;
	if (!Reads.Read(Entry.LocalHeaderOffset, dataOffset + Entry.CompressedSize - Entry.LocalHeaderOffset, region, Error))
	{
		return EZipRead::Damaged;
	}
	SZipEntry local = Entry;
	local.LocalHeaderOffset = 0u;
	return ExtractZipEntry(region, local, Out, Error);
}

/**
 * The archive's facts through Reads (decisions 5-7): its tail and directory (a longer tail when the directory starts before
 * it), the mimetype entry when there is one (OutMimetypeWarning when it is neither Krita's nor OpenRaster's, or cannot be
 * read), and the root merged image's header from the first decoded bytes of its entry - the whole entry when they do not
 * suffice (a paletted PNG whose PLTE or tRNS follows large ancillary chunks) or its bounded data does not decide them.
 */
EArchive ReadArchive (CRangedReads& Reads, SImageInfo& OutInfo, FString& OutMimetypeWarning, FString& Error)
{
	const uint64 size = Reads.GetSize();
	std::vector<uint8> tail;
	if (!Reads.Read(size - GetZipTailBytes(size), GetZipTailBytes(size), tail, Error))
	{
		Error = FString::Format("its end cannot be read: {}", Error);
		return EArchive::Fault;
	}
	SZipDirectory directory;
	// A directory before the tail asks for a longer one; a ZIP64 end record before it asks first for itself, and then its
	// directory may ask again. Each ask is longer than the last and bounded (ReadZipDirectory refuses past
	// ZipDirectoryMaxBytes), so this reads at most twice more.
	bool bDirectory = ReadZipDirectory(tail, size, directory, Error);
	while (!bDirectory && directory.TailBytesNeeded > tail.size() && directory.TailBytesNeeded <= size)
	{
		const uint64 longer = directory.TailBytesNeeded;
		if (!Reads.Read(size - longer, longer, tail, Error))
		{
			return EArchive::Fault;
		}
		bDirectory = ReadZipDirectory(tail, size, directory, Error);
	}
	if (!bDirectory)
	{
		return EArchive::Fault;
	}
	uint32 count = 0u;
	const SZipEntry* const merged = FindKritaMergedImage(directory, count);
	if (merged == nullptr)
	{
		return EArchive::NoMergedImage;
	}
	if (count > 1u)
	{
		Error = FString::Format("it holds {} entries named {} at its root", count, FStringView(KritaMergedImageName));
		return EArchive::Fault;
	}

	// The mimetype: optional, and only ever a warning (decision 6).
	if (const SZipEntry* const mimetype = directory.Find(KritaMimetypeName))
	{
		if (mimetype->UncompressedSize > MaxMimetypeBytes || mimetype->CompressedSize > ZipPrefixInputBytes)
		{
			OutMimetypeWarning = FString::Format("its mimetype entry is {} bytes, not {} or {}: not a Krita or OpenRaster file, read for its {} alone",
				mimetype->UncompressedSize, FStringView(KritaMimetype), FStringView(OpenRasterMimetype), FStringView(KritaMergedImageName));
		}
		else
		{
			std::vector<uint8> value;
			FString mimetypeError;
			const EZipRead read = ReadWholeEntry(Reads, *mimetype, value, mimetypeError);
			if (read == EZipRead::Unsupported)
			{
				// Encrypted, or compressed by a method FRT does not read: neither Krita's nor OpenRaster's, and no damage.
				OutMimetypeWarning = FString::Format("its mimetype entry cannot be read ({}): not a Krita or OpenRaster file, read for its {} alone",
					mimetypeError, FStringView(KritaMergedImageName));
			}
			else if (read != EZipRead::Ok)
			{
				Error = FString::Format("its mimetype entry cannot be read: {}", mimetypeError);
				return EArchive::Fault;
			}
			const FStringView text(reinterpret_cast<const char*>(value.data()), value.size());
			if (read == EZipRead::Ok && text != FStringView(KritaMimetype) && text != FStringView(OpenRasterMimetype))
			{
				OutMimetypeWarning = FString::Format("its mimetype is \"{}\", not {} or {}: not a Krita or OpenRaster file, read for its {} alone",
					FString::FromUtf8Lossy(text), FStringView(KritaMimetype), FStringView(OpenRasterMimetype), FStringView(KritaMergedImageName));
			}
		}
	}

	// The merged image's first decoded bytes (decision 7), from at most ZipPrefixInputBytes of its data.
	uint64 dataOffset = 0u;
	if (!ReadLocalHeader(Reads, *merged, dataOffset, Error))
	{
		return EArchive::Fault;
	}
	std::vector<uint8> data;
	if (!Reads.Read(dataOffset, (std::min)(merged->CompressedSize, uint64 { ZipPrefixInputBytes }), data, Error))
	{
		Error = FString::Format("its {} cannot be read: {}", FStringView(KritaMergedImageName), Error);
		return EArchive::Fault;
	}
	std::vector<uint8> prefix;
	const EZipRead prefixRead = DecodeZipEntryPrefix(data, *merged, prefix, Error);
	if (prefixRead == EZipRead::TooLarge)
	{
		return EArchive::TooLarge;   // the Translate's extraction would refuse it from the same directory facts
	}
	if (prefixRead != EZipRead::Ok && prefixRead != EZipRead::Undecided)
	{
		return EArchive::Fault;
	}
	std::optional<SImageInfo> info = prefixRead == EZipRead::Ok ? GetImageInfo(prefix) : std::nullopt;
	bool bEmpty = prefixRead == EZipRead::Ok && prefix.empty();
	// The whole entry when the bounded data does not decide (a stream that needs more of it than any encoder writes), or the
	// prefix holds no header that a longer one may (a paletted PNG's PLTE or tRNS after large chunks).
	if (prefixRead == EZipRead::Undecided
		|| (!info.has_value() && MayNeedMoreThanThePrefix(prefix) && prefix.size() < merged->UncompressedSize))
	{
		std::vector<uint8> whole;
		if (const EZipRead read = ReadWholeEntry(Reads, *merged, whole, Error); read != EZipRead::Ok)
		{
			return read == EZipRead::TooLarge ? EArchive::TooLarge : EArchive::Fault;
		}
		info = GetImageInfo(whole);
		bEmpty = whole.empty();
	}
	if (bEmpty)
	{
		// GetImageInfo asks stb nothing about no bytes: its failure reason would be whatever this thread's last stb call left.
		Error = FString::Format("its {} holds no bytes", FStringView(KritaMergedImageName));
		return EArchive::Fault;
	}
	if (!info.has_value())
	{
		const char* const reason = stbi_failure_reason();
		Error = FString::Format("its {} is no image stb_image reads: {}", FStringView(KritaMergedImageName),
			reason != nullptr ? FStringView(reason) : FStringView("unknown format"));
		return EArchive::Fault;
	}
	OutInfo = *info;
	return EArchive::Ok;
}

/**
 * Texture.Krita (§7.11, §7.12; M9c decisions 5-8, 12): a Krita document (`.kra`) or an OpenRaster image (`.ora`) - a zip
 * archive whose root mergedimage.png is the flattened image - is a texture with the Texture importer's record and settings
 * (TextureImport.h). Analyze reads the archive's directory and the start of the merged PNG (about 5 ms, §7.1) - the whole
 * entry only for a paletted PNG whose palette lies past that start, or a stream whose start does not decide (one no deflate
 * encoder writes): the header facts come from the Texture importer's own reader (GetImageInfo), so a `.kra`'s merged PNG and a
 * `.png` get them from one function; ContentHash stays nullopt (the file was not read whole). A whole archive without the
 * entry is IMP011; a fault found while the file changed is bSourceChanged, one found with a stable stat a damaged archive
 * (AnalyzeFailed, recovered by the watcher's next Modified once the rest of the file lands); an entry past decision 5's cap
 * is AnalyzeFailed naming the cap, as the extraction would refuse it. A mimetype that is neither Krita's nor OpenRaster's is
 * a warning. The Translate step extracts the PNG as the record's translated image
 * (KritaTranslate.h), which the Texture builder decodes for the image and each variant (GetBuilds: TextureImport's shape).
 * This file is in no builder row: Translate is KritaTranslate.cpp's.
 */
class CKritaImporter final : public IAssetImporter
{
public:
	const SImporterDesc& GetInfo () const noexcept override
	{
		static const SImporterDesc* const desc = FindImporter("Texture.Krita");
		return *desc;
	}

	bool Analyze (const SAnalyzeInput& In, const SResolvedSettings& Settings, SAnalyzeResult& Out) const override
	{
		std::vector<ETextureColorSpace> variants;
		if (!ReadTextureVariants(In, Settings, Out, variants))
		{
			return false;
		}
		CRangedReads reads;
		FString error;
		if (!reads.Open(In.Path, error))
		{
			Out.bSourceChanged = reads.WasInUse();
			Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("cannot open the archive: {}", error)));
			return false;
		}
		SImageInfo info;
		FString mimetypeWarning;
		const EArchive archive = ReadArchive(reads, info, mimetypeWarning, error);
		if (!reads.Finish())
		{
			Out.bSourceChanged = true;
			Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error,
				"the archive changed while it was read (a save still copying it?): it is read again once it settles"));
			return false;
		}
		if (archive == EArchive::NoMergedImage)
		{
			Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("the archive has no {} at its root, the flattened "
				"image a texture is built from: save it again from Krita, whose saves store one", FStringView(KritaMergedImageName)), Imp011));
			return false;
		}
		if (archive == EArchive::TooLarge)
		{
			// No damage: the Translate's extraction would refuse it (decision 5's cap), so Analyze does, naming the cap.
			Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("the archive's {} is too large to extract: {}",
				FStringView(KritaMergedImageName), error)));
			return false;
		}
		if (archive != EArchive::Ok)
		{
			Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Error, FString::Format("the archive is damaged: {}", error)));
			return false;
		}
		if (!mimetypeWarning.IsEmpty())
		{
			Out.Diagnostics.push_back(MakeFileDiagnostic(In, ESeverity::Warning, std::move(mimetypeWarning)));
		}
		AddTextureRecord(Out, info.Width, info.Height, info.Channels, info.Channels == 2 || info.Channels == 4, variants);
		return true;
	}

	void GetBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out) const override
	{
		GetTextureBuilds(Analysis, Out);
	}

	EBuildResult Translate (IBuildContext& Context, const SResolvedSettings& /*Settings*/, SBuildOutputs& Out) const override
	{
		return TranslateKritaImage(Context, Out);
	}
};
}

const IAssetImporter& GetKritaImporter () noexcept
{
	static const CKritaImporter importer;
	return importer;
}

#if FRT_WITH_DEV_TOOLS
void SetKritaReadHookForTest (void (*Hook) (const std::filesystem::path& File, uint32 Read))
{
	ReadHook.store(Hook, std::memory_order_release);
}
#endif
}
