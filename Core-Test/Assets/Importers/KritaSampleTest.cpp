// Krita's own files through the Texture.Krita importer (M9c decision 54, I28's "reads sample .kra files saved by Krita"; piece
// V): the `.kra` templates a Krita install ships (<Krita>/share/krita/templates/*/.source/*.kra; 32 in Krita 5.3.5), read in
// place, never copied or committed. Krita is found as the tools find Blender in Steam (Assets/Tools/ToolLocate.h's Steam library
// list: platform::FindSteamRoot, then ListSteamLibraries, steamapps/common/Krita); it is never started. Invariants, each file
// judged alone:
// - a file with a root mergedimage.png is Analyzed with the Texture importer's tags (Width, Height from the PNG's IHDR, no
//   IMP011), its Translate step (Translate:Texture.Krita) writes `Image`, whose PNG's header has those sizes, and the PNG decodes
//   (DecodeTextureImage) to exactly them - every image in Development and Release, those of at most 4096x4096 in Debug (the
//   largest template, TsukirinoF.kra, decodes to about 387 MB of texels);
// - a file without one is AnalyzeFailed with IMP011, its directory read on its own (ReadZipDirectory) holds no root merged image,
//   and its Translate step fails with IMP011 too;
// - at least one file of each kind; the counts are printed, never asserted (19 with a merged image and 13 without on
//   2026-12-15: Steam updates Krita).
// Each file is judged alone: its checks run in a lambda of their own, so a fatal check of one file (an ASSERT) ends that
// file's checks only, the others are still judged and the counts still printed.
// Without Krita the test skips with "Krita not found: <why>", which fails the gate on PC-ROG in Debug and Development
// (decision 54; the orchestrator reads every skip's reason from the XML report). While Steam updates Krita (its app manifest's
// StateFlags not 4, the rule verify's steam_state keeps for Blender) it skips with "Steam is updating Krita (...)" instead:
// its files may be changing under the reads.
// Seen failing (Development, 2026-12-21): with KritaTranslate.h's KritaMergedImageName "mergedimage.PNG" every template was IMP011
// ("0 with a root mergedimage.png ... 32 without") and the at-least-one checks failed; with the decode cap at 0 texels, "0
// decoded" failed the decode check; with the Steam folder looked for as "Krita-gone" the test skipped with "Krita not found: no
// Krita templates folder in the Steam libraries of ..." naming the three libraries.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <system_error>
#include <utility>
#include <vector>

#include "ImporterTestUtils.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/TextureKernel.h"
#include "Assets/Pipeline/Builders/TranslatedImage.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/KritaTranslate.h"
#include "Assets/Pipeline/Importers/TextureImport.h"
#include "Assets/Pipeline/ZipRead.h"
#include "Assets/Tools/ToolLocate.h"
#include "BuildConfig.h"
#include "Platform/FileSystem.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::importers;


namespace
{
constexpr const char* Prefix = "[krita]";

// Debug decodes images of at most 4096 x 4096 texels; Development and Release decode every one.
constexpr uint64 DecodeMaxTexels = FRT_BUILD_DEBUG ? 4096ull * 4096ull : ~0ull;

// Where Krita keeps its templates below a Steam library.
const std::filesystem::path KritaTemplates =
	std::filesystem::path("steamapps") / "common" / "Krita" / "krita" / "share" / "krita" / "templates";

// Steam's state of the Krita a library installed (its steamapps/appmanifest_*.acf whose "installdir" is "Krita"): the
// manifest's "StateFlags" (4: fully installed; anything else an update pending or running, which may be replacing the very
// files read here - the brief's machine section: "Steam updates Blender and Krita by itself"), and the manifest's name; nullopt
// when no manifest of that library names Krita (a copy Steam does not manage).
std::optional<std::pair<uint32, FString>> ReadKritaSteamState (const std::filesystem::path& Library)
{
	// One quoted value of an .acf's "Key" "Value" line (a flat search: the keys read here occur once in an app manifest).
	const auto value = [] (FStringView Text, FStringView Key) -> std::optional<FStringView>
	{
		const FString quoted = FString::Format("\"{}\"", Key);
		uint32 at = Text.Find(quoted.View());
		at = at == FStringView::NotFound ? at : Text.Find('"', at + quoted.View().Len());
		const uint32 end = at == FStringView::NotFound ? at : Text.Find('"', at + 1u);
		return end == FStringView::NotFound
			? std::nullopt
			: std::optional<FStringView>(Text.Mid(at + 1u, end - at - 1u));
	};
	std::error_code ec;
	std::vector<std::filesystem::path> manifests;
	for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(Library / "steamapps", ec))
	{
		const FString name = FString::FromPath(entry.path().filename());
		if (name.View().StartsWith("appmanifest_") && name.View().EndsWith(".acf"))
		{
			manifests.push_back(entry.path());
		}
	}
	std::sort(manifests.begin(), manifests.end());
	for (const std::filesystem::path& manifest : manifests)
	{
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(manifest);
		const FString text = bytes.has_value()
			? FString::FromUtf8Lossy(FStringView(reinterpret_cast<const char*>(bytes->data()), bytes->size()))
			: FString();
		const std::optional<FStringView> folder = value(text.View(), "installdir");
		if (!folder.has_value() || !folder->Equals<ESearchCase::IgnoreCaseAscii>("Krita"))
		{
			continue;
		}
		// A value that is no number reads as 0, which is not 4: "updating", as before.
		const std::optional<FStringView> flags = value(text.View(), "StateFlags");
		return std::pair<uint32, FString>(
			flags.has_value() ? flags->ToUInt32().value_or(0u) : 0u, FString::FromPath(manifest.filename()));
	}
	return std::nullopt;
}

// The templates folder of the first Steam library that has one; else nullopt and Why says what was looked at. Library: that
// Steam library.
std::optional<std::filesystem::path> FindKritaTemplates (FString& Why, std::filesystem::path* Library = nullptr)
{
	const std::optional<std::filesystem::path> steam = platform::FindSteamRoot();
	if (!steam.has_value())
	{
		Why = "no Steam install (platform::FindSteamRoot), where Krita is looked for";
		return std::nullopt;
	}
	FString looked;
	for (const std::filesystem::path& library : ListSteamLibraries(*steam))
	{
		const std::filesystem::path templates = library / KritaTemplates;
		std::error_code ec;
		if (std::filesystem::is_directory(templates, ec))
		{
			if (Library != nullptr)
			{
				*Library = library;
			}
			return templates;
		}
		looked += looked.IsEmpty() ? FString::FromPath(templates) : ", " + FString::FromPath(templates);
	}
	Why = FString::Format(
		"no Krita templates folder in the Steam libraries of {} ({})", FString::FromPath(*steam), looked);
	return std::nullopt;
}

// Every <Templates>/<category>/.source/*.kra, by path.
std::vector<std::filesystem::path> ListKritaFiles (const std::filesystem::path& Templates)
{
	std::vector<std::filesystem::path> files;
	std::error_code ec;
	for (const std::filesystem::directory_entry& category : std::filesystem::directory_iterator(Templates, ec))
	{
		std::error_code inner;
		const std::filesystem::path source = category.path() / ".source";
		if (!std::filesystem::is_directory(source, inner))
		{
			continue;
		}
		for (const std::filesystem::directory_entry& file : std::filesystem::directory_iterator(source, inner))
		{
			if (file.is_regular_file(inner)
				&& FString::FromPath(file.path().extension()).View().Equals<ESearchCase::IgnoreCaseAscii>(".kra"))
			{
				files.push_back(file.path());
			}
		}
	}
	std::sort(files.begin(), files.end());
	return files;
}


// A build context of a Translate step over Source: the bytes, and nothing else answered.
class CSampleTranslateContext final : public IBuildContext
{
public:
	CSampleTranslateContext (std::span<const uint8> InSource, FStringView MountPath)
		: Source(InSource)
		, Path(MountPath)
	{
		Asset.MountPath = Path.View();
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

	virtual EInputResult GetIntermediate (FStringView, SBlobView& Out) override
	{
		Out = SBlobView {};
		return EInputResult::Missing;
	}

	virtual bool GetSubAssetRemap (FStringView, SAssetId& Out, EAssetTypeIndex& OutAssetType) override
	{
		Out = SAssetId {};
		OutAssetType = EAssetTypeIndex::Invalid;
		return false;
	}

	virtual EInputResult RunTool (const SToolRequest&, SToolResult&) override { return EInputResult::Missing; }
	virtual bool HasTranslate () const override { return true; }

	std::vector<SDiagnostic> Diagnostics;

private:
	std::span<const uint8> Source;
	FString Path;
	SBuildAssetInfo Asset;
	STargetView Target { "D3D12", "Win64-D3D12" };
};


bool HasCode (std::span<const SDiagnostic> Diagnostics, uint32 Code)
{
	return std::any_of(
		Diagnostics.begin(), Diagnostics.end(),
		[Code] (const SDiagnostic& Diagnostic) { return Diagnostic.Code == Code; });
}

FString Describe (std::span<const SDiagnostic> Diagnostics)
{
	FString text;
	for (const SDiagnostic& diagnostic : Diagnostics)
	{
		text.AppendFormat("[{}] {}; ", FormatDiagnosticCode(diagnostic.Code), diagnostic.Message);
	}
	return text;
}
}


TEST(KritaSampleTest, EveryKritaTemplateIsATextureOrIsImp011OnItsOwn)
{
	FString why;
	std::filesystem::path library;
	const std::optional<std::filesystem::path> templates = FindKritaTemplates(why, &library);
	if (!templates.has_value())
	{
		GTEST_SKIP() << "Krita not found: " << why.CStr();
	}
	// Never while Steam updates Krita: its files may be half written or gone, which would read as an importer's fault. A reason
	// of its own, which the orchestrator tells from "Krita not found".
	if (const std::optional<std::pair<uint32, FString>> steam = ReadKritaSteamState(library);
		steam.has_value() && steam->first != 4u)
	{
		GTEST_SKIP() << "Steam is updating Krita (" << steam->second.CStr() << ": StateFlags " << steam->first
			<< ", not 4): its templates are not "
				"read meanwhile; run the test again once the update is done";
	}
	const std::vector<std::filesystem::path> files = ListKritaFiles(*templates);
	ASSERT_FALSE(files.empty()) << "Krita's templates folder holds no .source/*.kra file: "
		<< FString::FromPath(*templates).CStr();
	const SImporterDesc* const krita = FindImporter("Texture.Krita");
	ASSERT_NE(krita, nullptr);

	uint32 merged = 0u;
	uint32 missing = 0u;
	uint32 decoded = 0u;
	uint32 undecoded = 0u;   // Debug's cap
	uint64 largestTexels = 0u;
	FString largest;
	uint32 judged = 0u;   // files whose every check ran (a fatal check of one file ends that file's checks alone)
	const auto start = std::chrono::steady_clock::now();
	// One file's checks: an ASSERT returns from this lambda only, so the next file is judged all the same.
	const auto judge = [&] (const std::filesystem::path& file)
	{
		const FString name = FString::FromPath(file.lexically_relative(*templates));
		SCOPED_TRACE(name.CStr());
		SAnalyzeInput input;
		input.FileMountPath = FString::Format("/Project/{}", name.Replace("\\", "/"));
		input.Path = file;
		input.SourceFile = FString::FromPath(file);
		SAnalyzeResult result;
		(void)AnalyzeFile(input, MakeSettings(krita), result);
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(file);
		ASSERT_TRUE(bytes.has_value()) << "the file cannot be read";

		// The directory on its own: is there one root mergedimage.png? (The whole file is the tail: the largest template is a few MB.)
		SZipDirectory directory;
		FString zipError;
		const bool bDirectory = ReadZipDirectory(*bytes, bytes->size(), directory, zipError);
		uint32 rootMerged = 0u;
		if (bDirectory)
		{
			(void)FindKritaMergedImage(directory, rootMerged);
		}
		EXPECT_TRUE(bDirectory) << "its zip directory: " << zipError.CStr();

		CSampleTranslateContext context(*bytes, input.FileMountPath);
		SBuildOutputs out;
		const EBuildResult translated = TranslateKritaImage(context, out);

		if (result.Status == EImportStatus::Analyzed)
		{
			++merged;
			EXPECT_EQ(rootMerged, 1u) << "Analyzed, but its directory holds " << rootMerged << " root "
				<< KritaMergedImageName.CStr();
			EXPECT_FALSE(HasCode(result.Diagnostics, Imp011)) << DescribeDiagnostics(result).CStr();
			const std::optional<int64> width = GetIntTag(result.Tags, "Width");
			const std::optional<int64> height = GetIntTag(result.Tags, "Height");
			ASSERT_TRUE(width.has_value() && height.has_value() && *width > 0 && *height > 0)
				<< DescribeDiagnostics(result).CStr();
			ASSERT_EQ(translated, EBuildResult::Ok) << Describe(context.Diagnostics).CStr();
			const SBuildOutputValue* value = out.Find(TranslatedImageValueName);
			ASSERT_NE(value, nullptr) << "the Translate step wrote no "
				<< FStringView(TranslatedImageValueName).ToStdString();
			const std::optional<STranslatedImage> image = ReadTranslatedImage(value->Bytes);
			ASSERT_TRUE(image.has_value()) << "its value is no translated image";
			const std::optional<assets::importers::SImageInfo> header = assets::importers::GetImageInfo(image->Image);
			ASSERT_TRUE(header.has_value()) << "the merged PNG has no header stb reads";
			EXPECT_EQ(header->Width, *width);
			EXPECT_EQ(header->Height, *height);
			const uint64 texels = static_cast<uint64>(*width) * static_cast<uint64>(*height);
			if (texels > largestTexels)
			{
				largestTexels = texels;
				largest = FString::Format("{} {}x{}", name, *width, *height);
			}
			if (texels > DecodeMaxTexels)
			{
				++undecoded;
				++judged;
				return;
			}
			STextureImage decodedImage;
			FString decodeError;
			ASSERT_TRUE(DecodeTextureImage(image->Image, decodedImage, decodeError)) << decodeError.CStr();
			EXPECT_EQ(decodedImage.Width, static_cast<uint32>(*width));
			EXPECT_EQ(decodedImage.Height, static_cast<uint32>(*height));
			EXPECT_EQ(decodedImage.Texels.size(), static_cast<size_t>(texels) * 4u);
			++decoded;
			++judged;
			return;
		}
		if (result.Status == EImportStatus::AnalyzeFailed && HasCode(result.Diagnostics, Imp011))
		{
			++missing;
			EXPECT_EQ(rootMerged, 0u) << "IMP011, but its directory holds a root " << KritaMergedImageName.CStr();
			EXPECT_EQ(translated, EBuildResult::Failed);
			EXPECT_TRUE(HasCode(context.Diagnostics, Imp011))
				<< "its Translate step: " << Describe(context.Diagnostics).CStr();
			++judged;
			return;
		}
		ADD_FAILURE() << "neither a texture nor IMP011: status " << static_cast<uint32>(result.Status) << "; "
			<< DescribeDiagnostics(result).CStr();
	};
	for (const std::filesystem::path& file : files)
	{
		judge(file);
	}
	const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	std::printf(
		"%s %u file(s) in %s: %u with a root mergedimage.png (%u decoded to their IHDR's size%s; the largest %s), %u without (IMP011); "
		"%u judged to the end; %.1f s\n",
		Prefix, static_cast<uint32>(files.size()), FString::FromPath(*templates).CStr(), merged, decoded,
		undecoded != 0u ? FString::Format(", {} over 4096x4096 not decoded in Debug", undecoded).CStr() : "",
		largest.CStr(), missing, judged, seconds);
	EXPECT_GE(merged, 1u) << "no template with a merged image: the importer's main case went unseen";
	EXPECT_GE(missing, 1u) << "no template without a merged image: IMP011's case went unseen";
	EXPECT_GE(decoded, 1u) << "no merged image was decoded";
	EXPECT_EQ(merged + missing, files.size());
	EXPECT_EQ(judged, files.size()) << "a file's checks stopped at a fatal one (its SCOPED_TRACE names it)";
}
