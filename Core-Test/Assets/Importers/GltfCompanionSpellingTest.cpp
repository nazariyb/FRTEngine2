// A glTF buffer whose URI's escapes decode to another name, from Analyze to the cook (Model.Gltf's Analyze,
// Assets/Cook/Cooker.h; M9a decisions 15, 18, 38; the cross-piece review's G1-2), over a scratch project of its own
// (CModelProjectTest: non-ASCII paths, the real registry and build service, a DDC of its own, never the machine's). Dev
// builds only: the cook drives the build service and Translate. Invariant: Translate's I/O reads a buffer by its name as
// written, else by its escapes decoded (AssimpRecordingIo's Find), at every Translate, while Analyze runs again only when
// the glTF or its settings change; Analyze names the buffer's companion in both spellings, so when a file appears at the
// spelling it did not pick, which Translate then reads, that file's FILES row is a Companion (the companion watch's feed), the
// cook's CookedSources.txt lists it with the model, and no .bin is left for a package's raw copy of Content/ (the packager
// drops what CookedSources.txt lists, Premake/tools.lua): a package ships no model source. At 41658316 Analyze named the
// decoded spelling alone, so the file Translate read was Unclaimed and a package shipped it raw.
// One case: a scan, two builds of the mesh and a cook of a one-quad model, 0.13 s in Development and in Debug (2026-12-08,
// other worktrees building).
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <system_error>
#include <vector>

#include "Assets/Builders/ModelBuildTestSupport.h"

#include "Assets/ByteStream.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Registry/RegistryView.h"
#include "Platform/FileSystem.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::models;


namespace
{
constexpr FStringLiteral ModelRelative = "Моделі/Модель.gltf";
constexpr FStringLiteral ModelPath = "/Project/Моделі/Модель.gltf";
constexpr FStringLiteral ModelGuid = "3f6b2a1c9d8e47f0a1b2c3d4e5f60718";
constexpr FStringLiteral BufferUri = "буфер%20моделі.bin";              // as the glTF writes it
constexpr FStringLiteral DecodedRelative = "Моделі/буфер моделі.bin";    // its escapes decoded: where the exporter put it
constexpr FStringLiteral DecodedPath = "/Project/Моделі/буфер моделі.bin";
constexpr FStringLiteral WrittenRelative = "Моделі/буфер%20моделі.bin";  // the name as written: Translate's first try
constexpr FStringLiteral WrittenPath = "/Project/Моделі/буфер%20моделі.bin";

class GltfCompanionSpellingTest : public CModelProjectTest
{
protected:
	// The FILES row class of MountPath, or nullopt when the registry has no row for it.
	[[nodiscard]] std::optional<EFileClass> ClassOf (FStringView MountPath) const
	{
		SFileData file;
		const std::optional<uint32> row = Registry->Live().FindFile(MountPath);
		return row && Registry->Live().GetFile(*row, file) ? std::optional<EFileClass>(file.Class) : std::nullopt;
	}

	// The mount paths of every file under the project's Content/ that a package's raw copy would take: all but the metas and
	// what the cook lists (the packager's rule, Premake/tools.lua: packageSkippedSuffixes and cookedSourcesBelow).
	[[nodiscard]] std::vector<FString> RawCopied (const std::vector<FString>& CookedSources) const
	{
		std::vector<FString> raw;
		std::error_code ec;
		const std::filesystem::path content = Tree->Tree.ProjectContent();
		for (std::filesystem::recursive_directory_iterator it(content, ec), end; !ec && it != end; it.increment(ec))
		{
			if (!it->is_regular_file(ec))
			{
				continue;
			}
			const FString path = FString::Format("/Project/{}", FString(platform::GetRelativePath(it->path(), content).value_or(FString())).Replace("\\", "/"));
			if (!path.View().EndsWith(".meta") && std::find(CookedSources.begin(), CookedSources.end(), path) == CookedSources.end())
			{
				raw.push_back(path);
			}
		}
		return raw;
	}
};
}


// The exporter wrote the buffer beside the model under its decoded name, the URI escaped ("буфер%20моделі.bin"); the first scan
// finds that file alone. Then a file appears at the name as written, which Translate reads from then on (its I/O's first try)
// with no new Analyze: it is a companion of the model, the cook lists it with the decoded one, and nothing of the model's
// sources is left for a package.
TEST_F(GltfCompanionSpellingTest, ABufferThatAppearsAtTheOtherSpellingIsTheModelsCompanionAndTheCookListsIt)
{
	SGltfDesc exported;
	exported.BufferUri = FString(BufferUri);
	exported.Meshes.push_back({ MakeQuad(0.0f, 1.0f, -1) });
	SGltfDesc written = exported;
	written.Meshes[0][0].Uvs = { 0.5f, 0.5f, 1.0f, 0.5f, 1.0f, 0.0f, 0.5f, 0.0f };   // another buffer of the same length
	std::vector<uint8> exportedBuffer;
	std::vector<uint8> writtenBuffer;
	const FString json = WriteGltfJson(exported, exportedBuffer);
	ASSERT_EQ(WriteGltfJson(written, writtenBuffer), json) << "the premise: one .gltf for either buffer";
	ASSERT_NE(exportedBuffer, writtenBuffer);
	WriteContent(ModelRelative, json.View());
	WriteMeta(ModelRelative, ModelGuid);
	WriteBytes(DecodedRelative, exportedBuffer);
	StartRegistry();
	ASSERT_EQ(ClassOf(DecodedPath), EFileClass::Companion) << "the premise: the decoded spelling holds the file Analyze picked";

	CBuildService& service = MakeService();
	const SAssetId64 mesh = IdOf(FString::Format("{}#{}", ModelPath, FlatMeshLabel).View());
	FString failure;
	ASSERT_EQ(Build(service, mesh, &failure), EEnsureResult::Ready) << failure.CStr();
	const std::vector<std::vector<uint8>> fromDecoded = ValuesOf(service, mesh);
	ASSERT_EQ(fromDecoded.size(), 4u) << "Header, Vertices, Indices, RtVertices";

	// The file at the name as written: the registry sees it (no Analyze of the model), and Translate reads it.
	WriteBytes(WrittenRelative, writtenBuffer);
	Rescan({ WrittenPath });
	EXPECT_EQ(ClassOf(WrittenPath), EFileClass::Companion) << "a companion of the model, so the companion watch sees its edits";
	ASSERT_EQ(Build(service, mesh, &failure), EEnsureResult::Ready) << failure.CStr();
	const std::vector<std::vector<uint8>> fromWritten = ValuesOf(service, mesh);
	ASSERT_EQ(fromWritten.size(), 4u);
	EXPECT_NE(fromWritten[1], fromDecoded[1]) << "the premise: Translate now reads the name as written, the other buffer";
	EXPECT_EQ(service.GetCounters().Translated, 2u);
	EndServices();

	SCookDesc desc;
	desc.Registry = Registry.get();
	desc.Service = &MakeService();
	desc.OutputDir = GetCookedDir(Tree->Tree.Root / FStringView("Кук").ToPath(), ETarget::Win64_D3D12);
	desc.Options.BuildWaitSeconds = 60.0;
	const SCookResult result = RunCook(desc);
	ASSERT_TRUE(result.bSucceeded) << (result.Problems.empty() ? FString() : result.Problems[0].Message).CStr();
	std::vector<FString> expected { FString(ModelPath), FString(DecodedPath), FString(WrittenPath) };
	std::sort(expected.begin(), expected.end(), [] (const FString& A, const FString& B) { return binary::CompareBytes(A.View(), B.View()) < 0; });
	EXPECT_EQ(result.CookedSources, expected) << "the model and its buffer in both spellings, the one Translate read among them";
	EXPECT_EQ(RawCopied(result.CookedSources), std::vector<FString> {}) << "a package's raw copy of Content/ takes no model source";
}
