// A glTF buffer whose URI's escapes decode to another name, from Analyze to the cook (Model.Gltf's Analyze,
// Assets/Cook/Cooker.h; M9a decisions 15, 18, 38; the cross-piece review's G1-2), over a scratch project of its own
// (CModelProjectTest: non-ASCII paths, the real registry and build service, a DDC of its own, never the machine's). Dev
// builds only: the cook drives the build service and Translate. Invariant: Translate's I/O reads a buffer by its name as
// written, else by its escapes decoded (AssimpRecordingIo's Find), at every Translate, while Analyze runs again only when
// the glTF or its settings change; Analyze names the buffer's companion in both spellings, so when a file appears at the
// spelling it did not pick, which Translate then reads, that file's FILES row is a Companion (the companion watch's feed), the
// cook's CookedSources.txt lists it with the model, and no .bin is left for a package's raw copy of Content/ (the packager
// drops what CookedSources.txt lists, Premake/tools.lua): a package ships no model source. At 41658316 Analyze named the
// decoded spelling alone, so the file Translate read was Unclaimed and a package shipped it raw. And neither spelling is a
// companion when an importer claims its file (a legacy material of its own, say), whichever one Analyze picks - which
// the order the files arrive in decides: its row stays an asset's, the cook does not list it and a package ships it by
// its own record's rule. Every case judges the raw copy by the CookedSources.txt the cook wrote, which the packager
// reads.
// Three cases, each a scan and a cook of a one-quad model (the first also two builds of its mesh, the third a second scan):
// 0.09 s, 0.07 s and 0.07 s in Development, 0.13 s, 0.09 s and 0.09 s in Debug (2026-12-08, other worktrees building);
// skipped in Release (dev tools).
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
constexpr FStringLiteral DecodedRelative = "Моделі/буфер моделі.bin";   // its escapes decoded: where the exporter put it
constexpr FStringLiteral DecodedPath = "/Project/Моделі/буфер моделі.bin";
constexpr FStringLiteral WrittenRelative = "Моделі/буфер%20моделі.bin";   // the name as written: Translate's first try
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

	// A cook of the project for Win64-D3D12 through a new service: its result, and in OutManifest the lines of the
	// Metadata/CookedSources.txt it wrote, which the packager reads (Premake/tools.lua) - the manifest on disk, not the
	// result's list in memory.
	SCookResult CookProject (std::vector<FString>& OutManifest)
	{
		SCookDesc desc;
		desc.Registry = Registry.get();
		desc.Service = &MakeService();
		desc.OutputDir = GetCookedDir(Tree->Tree.Root / FStringView("Кук").ToPath(), ETarget::Win64_D3D12);
		desc.Options.BuildWaitSeconds = 60.0;
		SCookResult result = RunCook(desc);
		OutManifest.clear();
		const std::optional<FString> text = platform::ReadFileText(
			desc.OutputDir / "Metadata" / CookedSourcesFileName.ToPath(), ETextFileEncoding::Raw);
		EXPECT_TRUE(text.has_value() || !result.bSucceeded) << "a cook that succeeded wrote no CookedSources.txt";
		for (FStringView rest = text ? text->View() : FStringView(); !rest.IsEmpty();)
		{
			const SStringSplit split = rest.SplitFirst('\n');
			OutManifest.emplace_back(split.Left);
			rest = split.bFound ? split.Right : FStringView();
		}
		return result;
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
			const FString path = FString::Format(
				"/Project/{}",
				FString(platform::GetRelativePath(it->path(), content).value_or(FString())).Replace("\\", "/"));
			if (!path.View().EndsWith(".meta")
				&& std::find(CookedSources.begin(), CookedSources.end(), path) == CookedSources.end())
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
	ASSERT_EQ(ClassOf(DecodedPath), EFileClass::Companion)
		<< "the premise: the decoded spelling holds the file Analyze picked";

	CBuildService& service = MakeService();
	const SAssetId64 mesh = IdOf(FString::Format("{}#{}", ModelPath, FlatMeshLabel).View());
	FString failure;
	ASSERT_EQ(Build(service, mesh, &failure), EEnsureResult::Ready) << failure.CStr();
	const std::vector<std::vector<uint8>> fromDecoded = ValuesOf(service, mesh);
	ASSERT_EQ(fromDecoded.size(), 4u) << "Header, Vertices, Indices, RtVertices";

	// The file at the name as written: the registry sees it (no Analyze of the model), and Translate reads it.
	WriteBytes(WrittenRelative, writtenBuffer);
	Rescan({ WrittenPath });
	EXPECT_EQ(ClassOf(WrittenPath), EFileClass::Companion)
		<< "a companion of the model, so the companion watch sees its edits";
	ASSERT_EQ(Build(service, mesh, &failure), EEnsureResult::Ready) << failure.CStr();
	const std::vector<std::vector<uint8>> fromWritten = ValuesOf(service, mesh);
	ASSERT_EQ(fromWritten.size(), 4u);
	EXPECT_NE(fromWritten[1], fromDecoded[1])
		<< "the premise: Translate now reads the name as written, the other buffer";
	EXPECT_EQ(service.GetCounters().Translated, 2u);
	EndServices();

	std::vector<FString> manifest;
	const SCookResult result = CookProject(manifest);
	ASSERT_TRUE(result.bSucceeded) << (result.Problems.empty() ? FString() : result.Problems[0].Message).CStr();
	std::vector<FString> expected { FString(ModelPath), FString(DecodedPath), FString(WrittenPath) };
	std::sort(
		expected.begin(), expected.end(),
		[] (const FString& A, const FString& B) { return binary::CompareBytes(A.View(), B.View()) < 0; });
	EXPECT_EQ(result.CookedSources, expected)
		<< "the model and its buffer in both spellings, the one Translate read among them";
	EXPECT_EQ(manifest, expected) << "CookedSources.txt, which the packager reads, lists the same";
	EXPECT_EQ(RawCopied(manifest), std::vector<FString> {}) << "a package's raw copy of Content/ takes no model source";
}

// The review of G1-2's fix: a buffer URI whose escape decodes to the name of a file an importer claims - here the
// buffer at the name as written, "Фарба%2Efrtmat.yml", which Translate reads, and a legacy material of its own at the
// decoded "Фарба.frtmat.yml" - does not name that file as a companion. The legacy material keeps its FILES row's class
// and its record, the cook's CookedSources.txt lists the model and the buffer but not the legacy material, and a
// package's raw copy of Content/ ships the legacy material as a file the cook leaves out (nothing builds it) and
// nothing of the model. At 4b348ba1 Analyze declared both spellings: the legacy material's row was a Companion, the
// cook listed it, and the packager dropped it.
TEST_F(
	GltfCompanionSpellingTest, AFileAnImporterClaimsAtABufferUrisOtherSpellingIsNoCompanionAndThePackageShipsItsOwnWay)
{
	constexpr FStringLiteral BufferPath = "/Project/Моделі/Фарба%2Efrtmat.yml";
	constexpr FStringLiteral MaterialPath = "/Project/Моделі/Фарба.frtmat.yml";
	SGltfDesc exported;
	exported.BufferUri = FString("Фарба%2Efrtmat.yml");
	exported.Meshes.push_back({ MakeQuad(0.0f, 1.0f, -1) });
	WriteGltf(ModelRelative, exported);   // the buffer at the name as written
	WriteMeta(ModelRelative, ModelGuid);
	WriteContent("Моделі/Фарба.frtmat.yml", "albedo: [1, 0, 0]\n");
	StartRegistry();
	EXPECT_EQ(ClassOf(BufferPath), EFileClass::Companion) << "the buffer Translate reads";
	EXPECT_EQ(ClassOf(MaterialPath), EFileClass::Asset) << "a legacy material of its own, no companion of the model";
	EXPECT_TRUE(IdOf(MaterialPath).IsValid()) << "it keeps its record";

	std::vector<FString> manifest;
	const SCookResult result = CookProject(manifest);
	ASSERT_TRUE(result.bSucceeded) << (result.Problems.empty() ? FString() : result.Problems[0].Message).CStr();
	std::vector<FString> expected { FString(ModelPath), FString(BufferPath) };
	std::sort(
		expected.begin(), expected.end(),
		[] (const FString& A, const FString& B) { return binary::CompareBytes(A.View(), B.View()) < 0; });
	EXPECT_EQ(result.CookedSources, expected) << "the model and the buffer Translate read, not the legacy material";
	EXPECT_EQ(manifest, expected) << "CookedSources.txt, which the packager reads, lists the same";
	EXPECT_EQ(RawCopied(manifest), std::vector<FString> { FString(MaterialPath) })
		<< "a package ships the legacy material raw and no model source";
}

// The review of that fix (xf1-refix-1): the same files, arriving in the other order. The .gltf and the legacy material
// are there at the first scan and the buffer is not yet (a copy or a sync that lands the .gltf first), so Analyze picks
// the decoded spelling, the legacy material's; then the buffer appears at the name as written, which the registry sees
// with no new Analyze of the model (a companion's change only notes its owner) and which Translate reads (its I/O's
// first try). A file an importer claims is no companion whichever spelling Analyze picks, so the registry, the cook and
// a package's raw copy are what the files on disk give in the case above: the legacy material keeps its row's class and
// its record, CookedSources.txt lists the model and the buffer, and the legacy material ships by its own record's rule.
// At 9d39aa49 Analyze declared the picked spelling with no claim check: the legacy material's row was a Companion until
// the .gltf changed, the cook listed it, and the packager dropped it.
TEST_F(
	GltfCompanionSpellingTest,
	AFileAnImporterClaimsAtABufferUrisPickedSpellingIsNoCompanionWhicheverOrderTheFilesArriveIn)
{
	constexpr FStringLiteral BufferRelative = "Моделі/Фарба%2Efrtmat.yml";
	constexpr FStringLiteral BufferPath = "/Project/Моделі/Фарба%2Efrtmat.yml";
	constexpr FStringLiteral MaterialPath = "/Project/Моделі/Фарба.frtmat.yml";
	SGltfDesc exported;
	exported.BufferUri = FString("Фарба%2Efrtmat.yml");
	exported.Meshes.push_back({ MakeQuad(0.0f, 1.0f, -1) });
	std::vector<uint8> buffer;
	const FString json = WriteGltfJson(exported, buffer);
	WriteContent(ModelRelative, json.View());   // the .gltf, its buffer at neither spelling yet
	WriteMeta(ModelRelative, ModelGuid);
	WriteContent("Моделі/Фарба.frtmat.yml", "albedo: [1, 0, 0]\n");
	StartRegistry();
	EXPECT_EQ(ClassOf(MaterialPath), EFileClass::Asset)
		<< "the spelling Analyze picked is a legacy material of its own, no companion";
	EXPECT_TRUE(IdOf(MaterialPath).IsValid()) << "it keeps its record";

	// The buffer at the name as written: the registry sees it, and the model is not analyzed again.
	WriteBytes(BufferRelative, buffer);
	Rescan({ BufferPath });
	EXPECT_EQ(ClassOf(BufferPath), EFileClass::Companion) << "the buffer Translate reads, a companion of the model";
	EXPECT_EQ(ClassOf(MaterialPath), EFileClass::Asset) << "still a legacy material of its own";

	std::vector<FString> manifest;
	const SCookResult result = CookProject(manifest);
	ASSERT_TRUE(result.bSucceeded) << (result.Problems.empty() ? FString() : result.Problems[0].Message).CStr();
	std::vector<FString> expected { FString(ModelPath), FString(BufferPath) };
	std::sort(
		expected.begin(), expected.end(),
		[] (const FString& A, const FString& B) { return binary::CompareBytes(A.View(), B.View()) < 0; });
	EXPECT_EQ(result.CookedSources, expected) << "the model and the buffer Translate read, not the legacy material";
	EXPECT_EQ(manifest, expected) << "CookedSources.txt, which the packager reads, lists the same";
	EXPECT_EQ(RawCopied(manifest), std::vector<FString> { FString(MaterialPath) })
		<< "a package ships the legacy material raw and no model source";
}
