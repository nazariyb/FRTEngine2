#include "Assets/Pipeline/Importers/KritaTranslate.h"

#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/Builders/TranslatedImage.h"


// A source of the Translate:Texture.Krita row (Assets/BuilderVersions.inl): pure, reached through IBuildContext only.
namespace frt::assets
{
namespace
{
// A Translate problem about the record (Subject: the build service's, the asset).
void Report (IBuildContext& Context, uint32 Code, FString Message)
{
	SDiagnostic diagnostic;
	diagnostic.Severity = ESeverity::Error;
	diagnostic.Code = Code;
	diagnostic.Message = std::move(Message);
	Context.Report(diagnostic);
}
}


const SZipEntry* FindKritaMergedImage (const SZipDirectory& Directory, uint32& OutCount) noexcept
{
	return Directory.Find(KritaMergedImageName, &OutCount);
}

EBuildResult TranslateKritaImage (IBuildContext& Context, SBuildOutputs& Out)
{
	if (Context.IsCancelled())
	{
		return EBuildResult::Cancelled;
	}
	const std::span<const uint8> archive = Context.ReadSource();
	SZipDirectory directory;
	FString error;
	if (!ReadZipDirectory(archive, archive.size(), directory, error))
	{
		Report(Context, Build001, FString::Format("the archive cannot be read: {}", error));
		return EBuildResult::Failed;
	}
	uint32 count = 0u;
	const SZipEntry* const merged = FindKritaMergedImage(directory, count);
	if (merged == nullptr)
	{
		Report(
			Context, Imp011,
			FString::Format(
				"the archive has no {} at its root, the flattened image a texture is built from: save it again "
				"from Krita, whose saves store one",
				FStringView(KritaMergedImageName)));
		return EBuildResult::Failed;
	}
	if (count > 1u)
	{
		Report(
			Context, Build001,
			FString::Format(
				"the archive is damaged: it holds {} entries named {} at its root", count,
				FStringView(KritaMergedImageName)));
		return EBuildResult::Failed;
	}
	std::vector<uint8> png;
	if (ExtractZipEntry(archive, *merged, png, error) != EZipRead::Ok)
	{
		Report(
			Context, Build001,
			FString::Format("its {} cannot be extracted: {}", FStringView(KritaMergedImageName), error));
		return EBuildResult::Failed;
	}
	if (Context.IsCancelled())
	{
		return EBuildResult::Cancelled;
	}
	// The PNG byte for byte, behind the translated image's header: equal bytes, an equal value (the early cutoff).
	std::vector<uint8>& value = Out.Add(TranslatedImageValueName);
	value.reserve(TranslatedImageHeaderBytes + png.size());
	WriteTranslatedImage(ETranslatedImageSpace::FromSettings, png, value);
	return EBuildResult::Ok;
}
}
