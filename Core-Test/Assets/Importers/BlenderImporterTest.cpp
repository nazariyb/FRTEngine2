// Model.Blender (Importers/BlenderImporter.cpp, BlenderTranslate.{h,cpp}; AssetManager-Design §7.12; M9c decisions 25-37), with
// S0's in-process fake tool (test::CFakeExternalTool) standing for Blender through CExternalTools::SetToolForTest: its canned
// export - a .gltf, its .bin, a pass-through copy of a texture of the mount and an image the export wrote - over a scratch
// project with non-ASCII paths, the real registry (its tree cache over the test's own DDC: the label index), build service and
// pending-label resolver. Invariants:
// - Analyze reads the header first: a file that is no .blend is AnalyzeFailed ("not a .blend file") whatever the tool's state,
//   and with Blender missing a header-only file is ImporterUnavailable with IMP010 (a warning, DescribeToolUnavailable's
//   text), its BlenderVersion tag and no sub-entries; Analyze never starts the tool (the fake's starts and runs stay 0);
// - a hit of the label index - S's commit's record, under the key Analyze computes from the same terms (S's request 3) - gives
//   the record the last export's sub-entries (mesh:#flat, material:#default, the glTF's meshes, materials and images: the
//   written image flagged Embedded), its own Hard edges to its mesh and materials (AddOwnSubAssetEdge, as Model.Gltf's: R's
//   R-5), the pass-through image's Build|Path edge to its texture's record, an upstream Build|Declared edge to a reported
//   input an importer claims (the linked library) from the record and from each sub-entry with a build, a companion for one
//   nobody claims (a missing cache file), and the facts from the label table (MeshCount, MaterialCount, ImageCount,
//   VertexCount, TriangleCount) beside BlenderVersion; a miss of an available tool is LabelsPending;
// - a Build:File input's edit (the library rewritten) or a missing input created is a miss; a pass-through image's repaint is
//   still a hit (its content never changes the labels), and none of these analyses starts the tool; a .blend moved to another
//   folder, its identity and stat kept, is a miss too (the label index's key holds its mount path: its relative references
//   resolve elsewhere now), never a hit naming inputs beside its old path; a missing input whose
//   path is a folder is missing still (no miss); an input in another mount (/Engine) is checked through the registry's mount
//   table with no process-wide table installed, so its edit is a miss too, and an input in a mount the registry no longer has
//   (a plugin removed) is a miss;
// - the Translate over the canned export writes the intermediate a .gltf of the same files writes (its pass-through image's
//   slot naming the same mount path), and its Labels value is the label table of DescribeGltfLabels over the canned JSON; a
//   written image's slot names the model's own image:<label>, whose value Image:<label> the step writes; a pass-through image
//   whose source no record answers names no image and is never embedded from the export's copy;
// - inputs: one outside every mount is IMP012 and the model's load fails with it; the library's edit and a missing input's
//   creation each translate the model again;
// - settings: the four of frt.BlenderSettings reach the request by name, resolved; a Model.Gltf/* preset and a For: Model.Gltf
//   rule apply to a .blend (derived matching, decision 31), while a For: Model.Blender rule never reaches a .gltf;
// - a file saved by a newer Blender than the located one is a warning of Analyze (decision 33);
// - with Blender missing, an edit of the folder's Types or Validation lists (the documented `Validation: { IMP010: Info }`)
//   keeps a labelled ImporterUnavailable record's sub-entries: the label index's key takes the settings' own AnalyzeHash,
//   without the filter hash the stamp folds in (unavailable-1);
// - an input's edit reaches a labelled record that Analyze would not see again (labels-2): ResolveNow, AssetTool's step before
//   a build or a cook, analyzes every Blender record again first, so a ship adopted from a snapshot whose library was edited
//   since is exported again and gets the new labels; and in a live host the library's commit asks the ship's re-analysis
//   (its upstream edge), which makes it pending at once;
// - a label miss that persists after a Ready export (N1: the record evicted before each re-analysis): the resolver warns once
//   and counts it, ResolveNow returns, and a blocking ensure of the record ends Failed with "its export succeeded but its
//   labels were not found by its re-analysis" - with the resolver's hook and without one (AssetTool after its resolution);
//   with the labels it kept from an earlier export its plans fail so too, and a Retry exports it once more; a miss because an
//   input the export read changed since (saved before the re-analysis, or a labelled record with no sub-entry made pending by
//   its library's commit) is no such miss: exported again, never warned of (the XF3 review);
// - in a live host a removed library and an edited companion (a cache) ask the ship that read them, and a change set the
//   registry's ring cannot list analyzes every Blender record again; ResolveNow is false when its re-check outlasts its deadline;
// - a meta broken by hand, its GUID kept, gives the export its last good copy's settings, as it gives the record (§4.6);
// - a meta's SubAssets entries are no "the file has no sub-asset" while the labels are unknown (LabelsPending, or Blender
//   missing and no label index entry), and are checked against the labels once the export gave them, Blender missing or not;
// - through the manager (BlenderImporterLoadTest): a blocking load of a first import ends Ready, interactive and deterministic
//   (R's R-6), and a linked library's edit reloads the held model's mesh.
// Seen failing: see each case. Dev builds only (the build service, the seams and the fake are dev tools); every wait bounded.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <tuple>
#include <vector>

#include "TestCommon.h"
#include "Assets/Builders/ModelBuildTestSupport.h"
#include "Assets/DccFixtures.h"
#include "Assets/Runtime/BoundedWaits.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"
#include "Assets/Tools/FakeExternalTool.h"
#include "Assets/Types/RecordingGeometryPool.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/BuildState.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Pipeline/Importers/BlenderTranslate.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Pipeline/PendingLabels.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Pipeline/TreeCache.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Tools/ToolLabelIndex.h"
#include "Assets/Types/MeshType.h"
#include "Assets/Types/ModelType.h"
#include "Graphics/Model.h"
#include "BuildConfig.h"
#include "Platform/FileSystem.h"
#include "Platform/IoBackend.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::models;


#if FRT_WITH_DEV_TOOLS
namespace
{
constexpr FStringView ShipRelative = "Кораблі/Ship.blend";
constexpr FStringView ShipPath = "/Project/Кораблі/Ship.blend";
constexpr FStringView ShipGuid = "3b5d7f9a1c2e4f60b8a2c4e6f8a0b2c4";
constexpr FStringView LibRelative = "Бібліотеки/Lib.blend";
constexpr FStringView LibPath = "/Project/Бібліотеки/Lib.blend";
constexpr FStringView HullRelative = "Текстури/Hull.png";
constexpr FStringView HullPath = "/Project/Текстури/Hull.png";
constexpr FStringView CacheRelative = "Кеш/cache.abc";
constexpr FStringView CachePath = "/Project/Кеш/cache.abc";
constexpr FStringView BlenderVersionString = "5.3.1 6dba84d904e6 io_scene_gltf2 5.3.43";

// A .blend as Blender 5.x writes its first bytes (the 17-byte header, Version major * 100 + minor), then Body.
std::vector<uint8> MakeBlend (uint16 Version, FStringView Body = "REND fake blocks")
{
	const FString text = FString::Format("BLENDER17-01v{:04}{}", Version, Body);
	const std::span<const uint8> bytes = text.View().AsBytes();
	return std::vector<uint8>(bytes.begin(), bytes.end());
}

std::vector<uint8> BytesOf (FStringView Text)
{
	const std::span<const uint8> bytes = Text.AsBytes();
	return std::vector<uint8>(bytes.begin(), bytes.end());
}

// A small PNG of one colour, so every image's bytes differ.
std::vector<uint8> MakeColourPng (uint8 R, uint8 G, uint8 B)
{
	std::vector<uint8> texels;
	for (uint32 i = 0u; i < 4u * 4u; ++i)
	{
		texels.insert(texels.end(), { R, G, B, 255u });
	}
	return test::MakePng(4u, 4u, texels);
}

/**
 * The canned export's glTF: two quads, mesh 0 drawn with material Hull (its base colour the image Hull, "Hull.png") and mesh 1
 * with Sail (with bSail, its base colour the image Sail, "Sail.png"), as Blender's GLTF_SEPARATE writes one: "export.gltf"
 * and "export.bin". Images named, so their labels are image:Hull and image:Sail.
 */
FString MakeExportJson (bool bSail, std::vector<uint8>& OutBuffer, float HullX = 0.0f)
{
	SGltfDesc desc;
	desc.BufferUri = "export.bin";
	desc.Materials.resize(2u);
	desc.Materials[0].Name = "Hull";
	desc.Materials[0].BaseColorUri = "Hull.png";
	desc.Materials[1].Name = "Sail";
	desc.Materials[1].BaseColor[1] = 0.5f;
	if (bSail)
	{
		desc.Materials[1].BaseColorUri = "Sail.png";
	}
	desc.Meshes.push_back({ MakeQuad(HullX, 1.0f, 0) });
	desc.Meshes.push_back({ MakeQuad(2.0f, 1.0f, 1) });
	return WriteGltfJson(desc, OutBuffer)
		.Replace("{\"uri\":\"Hull.png\"}", "{\"name\":\"Hull\",\"uri\":\"Hull.png\"}")
		.Replace("{\"uri\":\"Sail.png\"}", "{\"name\":\"Sail\",\"uri\":\"Sail.png\"}");
}


// One reading of a record: what Analyze gave it, as the registry holds it.
struct SRecordReading
{
	EImportStatus Status = EImportStatus::NotAnalyzed;
	ERecordFlags Flags = ERecordFlags::None;
	std::map<FString, ERecordFlags> Subs;                                  // label -> flags
	std::vector<std::tuple<FString, FString, EDepFlags, FString>> Edges;   // from label ("" the record), target path, flags, field
	std::vector<FString> Companions;
	std::map<FString, STagValue> Tags;
	std::vector<SDiagnostic> Problems;
	bool bFound = false;

	[[nodiscard]] bool HasEdge (FStringView From, FStringView Target, EDepFlags EdgeFlags, FStringView Field) const
	{
		return std::find(
			Edges.begin(), Edges.end(),
			std::make_tuple(FString(From), FString(Target), EdgeFlags, FString(Field))) != Edges.end();
	}

	[[nodiscard]] FString Describe () const
	{
		FString text =
			FString::Format("status {} flags {:x}; subs:", static_cast<uint32>(Status), static_cast<uint32>(Flags));
		for (const auto& [label, flags] : Subs)
		{
			text.AppendFormat(" {}({:x})", label, static_cast<uint32>(flags));
		}
		text += "; edges:";
		for (const auto& [from, target, flags, field] : Edges)
		{
			text.AppendFormat(" [{} -> {} {:x} {}]", from, target, static_cast<uint32>(flags), field);
		}
		text += "; problems:";
		for (const SDiagnostic& problem : Problems)
		{
			text.AppendFormat(" [{}]", problem.Message);
		}
		return text;
	}
};


class BlenderImporterTest : public CModelProjectTest
{
protected:
	virtual void SetUp () override
	{
		CModelProjectTest::SetUp();
		if (IsSkipped() || HasFatalFailure())
		{
			return;
		}
		SToolIdentity identity = Tool.GetIdentity();
		identity.Version = BlenderVersionString;
		Tool.SetIdentity(identity);
		CExternalTools::Get().SetToolForTest(&Tool);
	}

	virtual void TearDown () override
	{
		Resolver.reset();
		CModelProjectTest::TearDown();
		CExternalTools::Get().ResetForTest();
	}

	// The registry with the DDC as its tree cache's store: the label index Analyze reads (decision 29). A writer writes its
	// snapshot at ShutDown, which the next start adopts.
	void StartRegistryWithDdc (bool bWriter = false)
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		desc.Pool = Pool.get();
		desc.Ddc = &Ddc;
		desc.bWriter = bWriter;
		desc.AnalyzeBatchFiles = AnalyzeBatchFiles;
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		ASSERT_TRUE(Settle());
	}

	// A service and its pending-label resolver (the hosts' pair: its hook re-analyzes a record once its export committed).
	CBuildService& StartService ()
	{
		CBuildService& service = MakeService();
		Resolver.emplace(*Registry, service);
		return service;
	}

	void EndAll ()
	{
		Resolver.reset();
		EndServices();
	}

	// Every LabelsPending record exported and analyzed again (AssetTool's ResolveNow).
	::testing::AssertionResult Resolve ()
	{
		if (!Resolver->ResolveNow(60.0))
		{
			return ::testing::AssertionFailure() << "pending labels did not resolve";
		}
		return Settle()
			? ::testing::AssertionSuccess()
			: ::testing::AssertionFailure() << "the registry did not settle";
	}

	// The file at MountPath scanned (a new, changed or removed file committed), then analyzed again when it is there, committed.
	void Reanalyze (FStringView MountPath)
	{
		ASSERT_TRUE(Registry->ScanPathsSynchronous(std::vector<FString> { FString(MountPath) }, 60.0));
		ASSERT_TRUE(Settle());
		if (Registry->RequestAnalyze(MountPath))
		{
			ASSERT_TRUE(Settle());
		}
	}

	// The exports the fake made of the ship (the library, a .blend of its own, is exported too).
	[[nodiscard]] uint32 ShipExports () const
	{
		const std::filesystem::path ship = platform::NormalizePath(ContentPath(ShipRelative));
		const std::vector<SToolRequest> requests = Tool.GetRequests();
		return static_cast<uint32>(std::count_if(requests.begin(), requests.end(), [&ship] (const SToolRequest& Request)
		{
			return platform::NormalizePath(Request.Source.ToPath()) == ship;
		}));
	}

	[[nodiscard]] SRecordReading Read (FStringView MountPath) const
	{
		SRecordReading reading;
		const CRegistryView& view = Registry->Live();
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		const std::optional<SStoredFile> stored = FindStoredFile(view, MountPath);
		if (!record || !stored)
		{
			return reading;
		}
		reading.bFound = true;
		reading.Status = stored->ImportStatus;
		reading.Flags = stored->Flags;
		std::map<uint64, FString> labels;
		view.ForEachSubEntry(*record, [&] (SRecordId Sub)
		{
			SAssetData data;
			if (view.GetRecord(Sub, data))
			{
				reading.Subs[data.Name] = data.Flags & ~ERecordFlags::HasProblems;
				labels[data.Id.SubId] = data.Name;
			}
		});
		view.ForEachDependency(*record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			const auto from = labels.find(Edge.FromSub);
			reading.Edges.emplace_back(
				Edge.FromSub == 0u ? FString() : from != labels.end() ? from->second : FString("?"),
				FString(Edge.TargetPath), Edge.Flags & ~EDepFlags::Unresolved, FString(Edge.FieldPath));
		});
		view.ForEachCompanion(*record, [&] (FStringView Path) { reading.Companions.emplace_back(Path); });
		view.ForEachTag(*record, [&] (FStringView Key, const STagValue& Value) { reading.Tags[FString(Key)] = Value; });
		view.ForEachDiagnostic(
			*record, [&] (const SDiagnostic& Diagnostic) { reading.Problems.push_back(Diagnostic); });
		return reading;
	}

	// The project's files of the canned export: the ship, its library (a model of its own, one quad) and the texture it passes
	// through.
	void WriteShip ()
	{
		WriteBytes(ShipRelative, MakeBlend(503u));
		WriteMeta(ShipRelative, ShipGuid);
		WriteBytes(LibRelative, MakeBlend(503u, "the library's blocks"));
		WriteBytes(HullRelative, MakeColourPng(10u, 20u, 30u));
		SGltfDesc library;
		library.BufferUri = "export.bin";
		library.Meshes.push_back({ MakeQuad(0.0f, 1.0f, -1) });
		std::vector<uint8> buffer;
		const FString json = WriteGltfJson(library, buffer);
		test::SFakeToolExport exported;
		exported.Files.push_back(SToolFile { FString(BlenderExportFileName), BytesOf(json.View()) });
		exported.Files.push_back(SToolFile { FString("export.bin"), std::move(buffer) });
		Tool.SetExport(ContentPath(LibRelative), std::move(exported));
	}

	// The canned export of the ship (SetExport): "export.gltf" and "export.bin", "Hull.png" a pass-through copy of the
	// mount's texture, "Sail.png" (with bSail) an image the export wrote; inputs the library, the texture and a missing cache.
	// HullX moves the hull's quad (an export of an edited library).
	void SetShipExport (bool bSail = true, std::vector<std::filesystem::path> Extra = {}, float HullX = 0.0f)
	{
		std::vector<uint8> buffer;
		const FString json = MakeExportJson(bSail, buffer, HullX);
		test::SFakeToolExport exported;
		exported.Files.push_back(SToolFile { FString(BlenderExportFileName), BytesOf(json.View()) });
		exported.Files.push_back(SToolFile { FString("export.bin"), buffer });
		exported.Files.push_back(SToolFile {
			FString("Hull.png"), platform::ReadFileBytes(ContentPath(HullRelative)).value_or(std::vector<uint8>())
		});
		if (bSail)
		{
			exported.Files.push_back(SToolFile { FString("Sail.png"), MakeColourPng(200u, 100u, 50u) });
		}
		exported.PassThrough.push_back(
			SToolPassThrough { FString("Hull.png"), FString::FromPath(ContentPath(HullRelative)), FString() });
		exported.Inputs = { ContentPath(LibRelative), ContentPath(HullRelative), ContentPath(CacheRelative) };
		for (std::filesystem::path& path : Extra)
		{
			exported.Inputs.push_back(std::move(path));
		}
		Tool.SetExport(ContentPath(ShipRelative), std::move(exported));
	}

	// The label index's key of the .blend at MountPath (Relative in the project's content) as Model.Blender's Analyze computes it
	// now (decision 29): the settings' own AnalyzeHash (unavailable-1), the mount path (labels-1) and the file's stat.
	[[nodiscard]] hash::SContentHash LabelKeyOf (FStringView MountPath, FStringView Relative) const
	{
		SBuilderKeyVersion version;
		EXPECT_TRUE(FindTranslateKeyVersion(BlenderTranslateBuilderName, version));
		const std::optional<platform::SFileStat> stat = platform::Stat(ContentPath(Relative));
		EXPECT_TRUE(stat.has_value());
		std::vector<SDiagnostic> ignored;
		const std::shared_ptr<const SScanScope> scope =
			Registry->GetRules().OpenFolderScope(GetMountPathParent(MountPath), ignored);
		EXPECT_NE(scope, nullptr);
		const SEffectiveFileSettings settings =
			scope ? Registry->GetRules().ResolveFile(*scope, MountPath, {}, false) : SEffectiveFileSettings {};
		return MakeToolLabelKey(
			FindImporter("Model.Blender")->AnalyzeVersion, version,
			CExternalTools::Get().GetStatus("Blender").ScriptHash, settings.Settings.AnalyzeHash, MountPath,
			stat ? stat->Identity : platform::SFileIdentity {}, stat ? stat->Size : 0u, stat ? stat->LastWriteTime : 0);
	}

	// The latest BuildState entry of the Translate step of the model at ModelPath (services ended: their logs closed).
	[[nodiscard]] std::optional<SBuildStateEntry> BlenderTranslateEntryOf (FStringView ModelPath) const
	{
		const FString guid = FullIdOf(ModelPath).Guid.ToString();
		for (SBuildStateEntry& entry : ReadEntries())
		{
			if (entry.Step.Asset == guid && entry.Step.Builder == FStringView(BlenderTranslateBuilderName))
			{
				return std::move(entry);
			}
		}
		return std::nullopt;
	}

	// The value Name of a Translate entry, read back from the DDC.
	[[nodiscard]] std::optional<std::vector<uint8>> ValueOf (const SBuildStateEntry& Entry, FStringView Name) const
	{
		for (size_t i = 0u; i < Entry.ValueNames.size() && i < Entry.Locations.size(); ++i)
		{
			if (Entry.ValueNames[i] == Name)
			{
				return ReadDdcValue(Ddc.GetRoot(), Entry.Locations[i]);
			}
		}
		return std::nullopt;
	}

	test::CFakeExternalTool Tool { "Blender" };
	std::optional<CPendingLabels> Resolver;
};


constexpr EDepFlags OwnEdge = EDepFlags::Hard | EDepFlags::Declared;
constexpr EDepFlags PathEdge = EDepFlags::Build | EDepFlags::Path | EDepFlags::Declared;
constexpr EDepFlags UpstreamEdge = EDepFlags::Build | EDepFlags::Declared;
}


// Analyze reads the header before it asks the tool (R's R-5): a file that is no .blend is AnalyzeFailed for its own bytes, with
// or without Blender; and with Blender missing a .blend is registered ImporterUnavailable, explained by IMP010, tagged with its
// version, with no sub-entries and no pending flag (no export can come). Nothing starts the tool. (Seen failing with Analyze
// asking the tool first and answering ImporterUnavailable before the header: the broken file was ImporterUnavailable.)
TEST_F(BlenderImporterTest, WithoutBlenderAHeaderIsImporterUnavailableWithImp010AndNoBlendIsAnalyzeFailed)
{
	Tool.SetMissing();
	CExternalTools::Get().SetToolForTest(&Tool);
	WriteBytes(ShipRelative, MakeBlend(501u));
	WriteBytes("Кораблі/Broken.blend", BytesOf("not a blend at all, but long enough"));
	StartRegistryWithDdc();

	const SRecordReading ship = Read(ShipPath);
	ASSERT_TRUE(ship.bFound);
	EXPECT_EQ(ship.Status, EImportStatus::ImporterUnavailable) << ship.Describe().CStr();
	EXPECT_TRUE(ship.Subs.empty()) << ship.Describe().CStr();
	EXPECT_FALSE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending)) << "no export can come while Blender is missing";
	ASSERT_EQ(ship.Tags.count(FString("BlenderVersion")), 1u);
	EXPECT_EQ(ship.Tags.at(FString("BlenderVersion")), STagValue::FromName("5.1"));
	EXPECT_EQ(ship.Tags.count(FString("MeshCount")), 0u) << "a record without labels publishes BlenderVersion alone";
	const FString why = DescribeToolUnavailable(CExternalTools::Get().GetStatus("Blender"));
	ASSERT_FALSE(why.IsEmpty());
	const auto imp010 = std::find_if(
		ship.Problems.begin(), ship.Problems.end(), [] (const SDiagnostic& D) { return D.Code == Imp010; });
	ASSERT_NE(imp010, ship.Problems.end()) << ship.Describe().CStr();
	EXPECT_EQ(imp010->Severity, ESeverity::Warning);
	EXPECT_EQ(imp010->Message, why);

	const SRecordReading broken = Read("/Project/Кораблі/Broken.blend");
	ASSERT_TRUE(broken.bFound);
	EXPECT_EQ(broken.Status, EImportStatus::AnalyzeFailed) << broken.Describe().CStr();
	ASSERT_FALSE(broken.Problems.empty());
	EXPECT_TRUE(broken.Problems.front().Message.View().StartsWith("not a .blend file")) << broken.Describe().CStr();
	EXPECT_EQ(Tool.GetStarts(), 0u);
	EXPECT_EQ(Tool.GetRuns(), 0u);

	// Found again: the broken file still fails for its bytes, the ship analyzes Available (pending its labels).
	Tool.SetFound();
	CExternalTools::Get().SetToolForTest(&Tool);
	Reanalyze(ShipPath);
	Reanalyze("/Project/Кораблі/Broken.blend");
	EXPECT_EQ(Read("/Project/Кораблі/Broken.blend").Status, EImportStatus::AnalyzeFailed);
	EXPECT_EQ(Read(ShipPath).Status, EImportStatus::Analyzed);
	EXPECT_TRUE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending));
	EXPECT_EQ(Tool.GetStarts(), 0u) << "Analyze never starts the tool";
}

// A first import is LabelsPending; its export (the resolver's EnsureTranslate) commits the label index under the key Analyze
// computes from the same terms (S's request 3: the importer's AnalyzeVersion, the Translate row's version, the script hash,
// the settings' own AnalyzeHash the registry hands a tool importer's Analyze - without its folder's filter hash, which the case
// makes non-zero (unavailable-1) -, the file's mount path (labels-1) and its stat), and the re-analysis is a hit: the export's labels, edges, companions and facts. (Seen failing with the
// record's own edges left out of the label table: no Hard edge to mesh:#flat or a material; with a pass-through image
// embedded whatever answers its source: image:Hull flagged Embedded, with no edge to its texture; and with the library's
// edge Build|Path|Declared from the record alone, as decision 28 wrote it: no upstream edge.)
TEST_F(BlenderImporterTest, AHitGivesTheLastExportsSubEntriesEdgesCompanionsAndFacts)
{
	Tree->WriteProjectRules("FormatVersion: 1\nTypes:\n  Exclude: [ frt.DataTable ]\n");   // a folder filter hash that is not 0
	WriteShip();
	SetShipExport();
	StartRegistryWithDdc();
	{
		const SRecordReading first = Read(ShipPath);
		ASSERT_TRUE(first.bFound);
		EXPECT_EQ(first.Status, EImportStatus::Analyzed) << first.Describe().CStr();
		EXPECT_TRUE(HasAnyFlags(first.Flags, ERecordFlags::LabelsPending)) << "a first import waits for its export";
		EXPECT_TRUE(first.Subs.empty());
		EXPECT_EQ(first.Tags.size(), 1u) << "BlenderVersion alone";
	}
	EXPECT_EQ(Tool.GetRuns(), 0u);

	CBuildService& service = StartService();
	ASSERT_TRUE(Resolve());
	EXPECT_EQ(ShipExports(), 1u) << "one export of the ship";
	EXPECT_EQ(service.GetCounters().Translated, 2u) << "the ship's and its library's";

	const SRecordReading ship = Read(ShipPath);
	EXPECT_EQ(ship.Status, EImportStatus::Analyzed) << ship.Describe().CStr();
	EXPECT_FALSE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending)) << ship.Describe().CStr();
	const std::map<FString, ERecordFlags> subs {
		{ FString("mesh:#flat"), ERecordFlags::None }, { FString("material:#default"), ERecordFlags::None },
		{ FString("mesh:#0"), ERecordFlags::None }, { FString("mesh:#1"), ERecordFlags::None },
		{ FString("material:Hull"), ERecordFlags::None }, { FString("material:Sail"), ERecordFlags::None },
		{ FString("image:Hull"), ERecordFlags::None }, { FString("image:Sail"), ERecordFlags::Embedded },
	};
	EXPECT_EQ(ship.Subs, subs) << ship.Describe().CStr();
	// The model's import table (R-5): its own mesh and materials, Hard, from the record, as Model.Gltf's.
	EXPECT_TRUE(ship.HasEdge("", FString::Format("{}#mesh:#flat", ShipPath).View(), OwnEdge, "meshes"))
		<< ship.Describe().CStr();
	EXPECT_TRUE(ship.HasEdge("", FString::Format("{}#material:Hull", ShipPath).View(), OwnEdge, "materials.0"))
		<< ship.Describe().CStr();
	EXPECT_TRUE(ship.HasEdge("", FString::Format("{}#material:Sail", ShipPath).View(), OwnEdge, "materials.1"))
		<< ship.Describe().CStr();
	EXPECT_TRUE(ship.HasEdge("", FString::Format("{}#material:#default", ShipPath).View(), OwnEdge, "materials"))
		<< ship.Describe().CStr();
	// The pass-through image names its texture's record; the written one is the model's own.
	EXPECT_TRUE(ship.HasEdge("image:Hull", HullPath, PathEdge, "images.0.uri")) << ship.Describe().CStr();
	// The reported inputs: the library (claimed) an upstream edge from the record and from each sub-entry with a build (not the
	// external image:Hull), the missing cache (claimed by nobody) a companion, the pass-through texture neither (its image
	// entry's edge).
	for (const FStringView from : {
		"", "mesh:#flat", "material:#default", "mesh:#0", "mesh:#1", "material:Hull", "material:Sail", "image:Sail"
	})
	{
		EXPECT_TRUE(ship.HasEdge(from, LibPath, UpstreamEdge, "Blender.Inputs.0"))
			<< FString(from).CStr() << ": " << ship.Describe().CStr();
	}
	EXPECT_FALSE(ship.HasEdge("image:Hull", LibPath, UpstreamEdge, "Blender.Inputs.0"))
		<< "an external image has no build";
	EXPECT_EQ(
		std::count_if(
			ship.Edges.begin(), ship.Edges.end(),
			[] (const auto& Edge) { return std::get<1>(Edge) == FString(LibPath); }),
		8)
		<< ship.Describe().CStr();
	EXPECT_EQ(ship.Companions, std::vector<FString> { FString(CachePath) });
	const std::map<FString, STagValue> tags {
		{ FString("MeshCount"), STagValue::FromInt64(2) },
		{ FString("MaterialCount"), STagValue::FromInt64(2) },
		{ FString("ImageCount"), STagValue::FromInt64(2) },
		{ FString("VertexCount"), STagValue::FromInt64(8) },
		{ FString("TriangleCount"), STagValue::FromInt64(4) },
		{ FString("BlenderVersion"), STagValue::FromName("5.3") },
	};
	EXPECT_EQ(ship.Tags, tags);

	// The label index's record is where S's commit put it: the key from Analyze's terms (decision 29), the library's stamp
	// beside it, no pass-through stamp.
	const SImporterDesc& importer = *FindImporter("Model.Blender");
	SBuilderKeyVersion version;
	ASSERT_TRUE(FindTranslateKeyVersion(BlenderTranslateBuilderName, version));
	const std::optional<platform::SFileStat> stat = platform::Stat(ContentPath(ShipRelative));
	ASSERT_TRUE(stat.has_value());
	const std::shared_ptr<const SScanScope> scope = [&]
	{
		std::vector<SDiagnostic> ignored;
		return Registry->GetRules().OpenFolderScope("/Project/Кораблі", ignored);
	}();
	ASSERT_NE(scope, nullptr);
	const SEffectiveFileSettings settings = Registry->GetRules().ResolveFile(*scope, ShipPath, {}, false);
	const uint64 analyzeHash = settings.Settings.AnalyzeHash;   // the settings' own: no filter hash folded in (unavailable-1)
	ASSERT_NE(Registry->GetRules().GetAnalyzeFilterHash(*scope), 0u)
		<< "the case's premise: a filter hash the stamp folds in";
	const hash::SContentHash key = MakeToolLabelKey(
		importer.AnalyzeVersion, version, CExternalTools::Get().GetStatus("Blender").ScriptHash, analyzeHash, ShipPath,
		stat->Identity, stat->Size, stat->LastWriteTime);
	SToolLabelRecord record;
	ASSERT_TRUE(ReadToolLabels(Ddc, key, record));
	ASSERT_EQ(record.Inputs.size(), 1u);
	EXPECT_EQ(record.Inputs[0].Name, LibPath);
	EndAll();
}

// After a hit, a pass-through image's repaint leaves the labels as they are (still a hit), while the library's edit (a
// Build:File input's stamp) or a missing input created is a miss: LabelsPending, the labels the record had kept. None of these
// analyses starts the tool. (Seen failing with the stamps not checked: the library's edit was a hit; and with S's RunTool
// reading a pass-through image's source as a Build:File input too, so its stamp entered the index: the repaint was a miss.)
TEST_F(BlenderImporterTest, AnInputsEditOrCreationIsAMissAndAPassThroughRepaintIsStillAHit)
{
	WriteShip();
	SetShipExport();
	StartRegistryWithDdc();
	StartService();
	ASSERT_TRUE(Resolve());
	ASSERT_FALSE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	const uint32 runs = Tool.GetRuns();
	const uint32 starts = Tool.GetStarts();
	EndAll();   // no resolver from here on: Analyze alone

	// The texture repainted: the ship is analyzed again, a hit.
	WriteBytes(HullRelative, MakeColourPng(90u, 80u, 70u));
	Reanalyze(HullPath);
	Reanalyze(ShipPath);
	SRecordReading ship = Read(ShipPath);
	EXPECT_FALSE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending)) << ship.Describe().CStr();
	EXPECT_EQ(ship.Subs.size(), 8u);

	// The missing cache created: a miss.
	WriteBytes(CacheRelative, BytesOf("an Alembic cache"));
	Reanalyze(CachePath);
	Reanalyze(ShipPath);
	ship = Read(ShipPath);
	EXPECT_TRUE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending))
		<< "a missing input created: " << ship.Describe().CStr();
	EXPECT_EQ(ship.Subs.size(), 8u) << "the registry keeps the labels while they wait (decision 30)";
	ASSERT_TRUE(platform::RemoveFile(ContentPath(CacheRelative)));
	Reanalyze(CachePath);
	Reanalyze(ShipPath);
	EXPECT_FALSE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << "gone again: a hit";

	// The library rewritten: a miss.
	WriteBytes(LibRelative, MakeBlend(503u, "the library's blocks, one vertex moved"));
	Reanalyze(LibPath);
	Reanalyze(ShipPath);
	ship = Read(ShipPath);
	EXPECT_TRUE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending))
		<< "the library edited: " << ship.Describe().CStr();
	EXPECT_EQ(Tool.GetRuns(), runs) << "Analyze never runs the tool";
	EXPECT_EQ(Tool.GetStarts(), starts) << "Analyze never starts the tool";
}

// The cross-piece review's labels-1: a .blend moved to another folder of its mount keeps its identity, size and write time (a
// rename), but the tool resolved its relative references (Blender's "//tex/x.png") against its old folder, and the label
// index's record names the inputs as resolved there. The key holds the file's mount path, so the moved file's analysis misses
// (LabelsPending: the resolver exports it from where it is now) instead of a hit whose edges name the old folder's texture,
// which is still there, unchanged. Seen failing at 290572ee (no path in the key): the moved file's analysis was a hit, not
// pending, with the record's edge to /Project/Кораблі/tex/x.png.
TEST_F(BlenderImporterTest, AMovedBlendIsAMissNotAHitNamingItsOldFoldersInputs)
{
	constexpr FStringView TexRelative = "Кораблі/tex/x.png";
	constexpr FStringView TexPath = "/Project/Кораблі/tex/x.png";
	constexpr FStringView MovedRelative = "Інші кораблі/Ship.blend";
	constexpr FStringView MovedPath = "/Project/Інші кораблі/Ship.blend";
	WriteShip();
	WriteBytes(TexRelative, MakeColourPng(1u, 2u, 3u));
	SetShipExport(true, { ContentPath(TexRelative) });   // the export read //tex/x.png beside the ship
	StartRegistryWithDdc();
	StartService();
	ASSERT_TRUE(Resolve());
	const auto namesTexture = [] (const SRecordReading& Reading)
	{
		return std::any_of(
			Reading.Edges.begin(), Reading.Edges.end(),
			[] (const auto& Edge) { return std::get<1>(Edge) == FString(TexPath); });
	};
	SRecordReading ship = Read(ShipPath);
	ASSERT_FALSE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending)) << ship.Describe().CStr();
	ASSERT_TRUE(namesTexture(ship)) << "the premise: the export reported the texture beside it: "
		<< ship.Describe().CStr();
	EXPECT_EQ(ShipExports(), 1u);
	EndAll();   // no resolver from here on: Analyze alone

	// Moved, with its meta, into another folder of /Project: the same file (identity, size, write time).
	const std::optional<platform::SFileStat> before = platform::Stat(ContentPath(ShipRelative));
	ASSERT_TRUE(before.has_value());
	std::error_code ec;
	std::filesystem::create_directories(ContentPath(MovedRelative).parent_path(), ec);
	FString error;
	ASSERT_TRUE(test::RenameWithRetry(ContentPath(ShipRelative), ContentPath(MovedRelative), &error)) << error.CStr();
	ASSERT_TRUE(test::RenameWithRetry(
		ContentPath(FString::Format("{}.meta", ShipRelative).View()),
		ContentPath(FString::Format("{}.meta", MovedRelative).View()), &error))
		<< error.CStr();
	const std::optional<platform::SFileStat> after = platform::Stat(ContentPath(MovedRelative));
	ASSERT_TRUE(after.has_value());
	ASSERT_TRUE(
		after->Identity == before->Identity && after->Size == before->Size
		&& after->LastWriteTime == before->LastWriteTime)
		<< "the premise: a move keeps the file's identity and stat";
	Reanalyze(ShipPath);
	Reanalyze(MovedPath);
	ASSERT_FALSE(Read(ShipPath).bFound);
	ship = Read(MovedPath);
	ASSERT_TRUE(ship.bFound);
	EXPECT_EQ(ship.Status, EImportStatus::Analyzed) << ship.Describe().CStr();
	EXPECT_TRUE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending))
		<< "moved: its relative references resolve elsewhere now: " << ship.Describe().CStr();
	EXPECT_EQ(ShipExports(), 1u) << "Analyze never exports";
}


// The cross-piece review's unavailable-1: on a machine whose Blender went (a moved Steam library, a Reconfigure to a missing
// path) after it exported, a .blend is ImporterUnavailable with the label index's sub-entries. The remedy decision 41 and the
// docs prescribe for its IMP010 warning, `Validation: { IMP010: Info }` in the project's rules, changes the folder's analyze
// filter hash and so every .blend's stamp: the re-analysis must still find the labels (the key takes the settings' own
// AnalyzeHash, the filter never changes them), and IMP010 is the Info line. Seen failing with the filter hash folded into the
// label key on both sides, as at 290572ee: the re-analysis missed and the record had no sub-entry.
TEST_F(BlenderImporterTest, AValidationEditWithBlenderMissingKeepsALabelledRecordsSubEntries)
{
	WriteShip();
	SetShipExport();
	StartRegistryWithDdc();
	StartService();
	ASSERT_TRUE(Resolve());
	ASSERT_EQ(Read(ShipPath).Subs.size(), 8u) << Read(ShipPath).Describe().CStr();
	const uint32 runs = Tool.GetRuns();
	EndAll();
	Registry->ShutDown();
	Registry.reset();

	// Blender gone: the hit keeps the sub-entries, the record ImporterUnavailable with its IMP010 warning.
	Tool.SetMissing();
	CExternalTools::Get().SetToolForTest(&Tool);
	StartRegistryWithDdc();
	SRecordReading ship = Read(ShipPath);
	ASSERT_EQ(ship.Status, EImportStatus::ImporterUnavailable) << ship.Describe().CStr();
	ASSERT_EQ(ship.Subs.size(), 8u) << "the premise: an unavailable hit: " << ship.Describe().CStr();
	Registry->ShutDown();
	Registry.reset();

	// The documented remedy committed: IMP010 lowered to Info for the project. Every .blend is analyzed again.
	Tree->WriteProjectRules("FormatVersion: 1\nValidation:\n  IMP010: Info\n");
	StartRegistryWithDdc();
	ship = Read(ShipPath);
	ASSERT_EQ(ship.Status, EImportStatus::ImporterUnavailable) << ship.Describe().CStr();
	EXPECT_EQ(ship.Subs.size(), 8u) << "the Validation edit, Blender missing: " << ship.Describe().CStr();
	const auto imp010 = std::find_if(
		ship.Problems.begin(), ship.Problems.end(), [] (const SDiagnostic& D) { return D.Code == Imp010; });
	ASSERT_NE(imp010, ship.Problems.end()) << ship.Describe().CStr();
	EXPECT_EQ(imp010->Severity, ESeverity::Info) << "lowered by the project's Validation";
	EXPECT_EQ(Tool.GetRuns(), runs) << "Analyze never runs the tool";
}


// The cross-piece review's labels-2, AssetTool's path: a ship labelled from its export (its library linked) is adopted from the
// registry's snapshot after its library was edited, so the scan's fast path keeps its labels (its own stat did not change) and
// it is not pending. ResolveNow - what `assets build` and the cook run before they plan - analyzes every Blender record again
// first: the library's stamp is a miss, the ship is pending, its export runs (the canned export now has no Sail image) and the
// re-analysis gives the new label set. Seen failing at 290572ee (ResolveNow held only pending records): the snapshot's labels
// stayed, image:Sail among them, and the ship was exported once.
TEST_F(BlenderImporterTest, ResolveNowAnalyzesAgainARecordWhoseInputChangedSinceTheSnapshot)
{
	WriteShip();
	SetShipExport();
	StartRegistryWithDdc(true);
	StartService();
	ASSERT_TRUE(Resolve());
	ASSERT_EQ(Read(ShipPath).Subs.count(FString("image:Sail")), 1u) << Read(ShipPath).Describe().CStr();
	ASSERT_EQ(ShipExports(), 1u);
	EndAll();
	Registry->ShutDown();   // a writer: its snapshot
	Registry.reset();

	// The library edited while no host ran (its next export of the ship has no Sail image), then the registry adopts the snapshot.
	WriteBytes(LibRelative, MakeBlend(503u, "the library's blocks, its sail taken off"));
	SetShipExport(false);
	StartRegistryWithDdc(true);
	SRecordReading ship = Read(ShipPath);
	ASSERT_FALSE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending))
		<< "the premise: the snapshot's labels, kept by the fast path: " << ship.Describe().CStr();
	ASSERT_EQ(ship.Subs.count(FString("image:Sail")), 1u) << ship.Describe().CStr();

	StartService();
	ASSERT_TRUE(Resolve());
	EXPECT_GE(Resolver->GetCounters().Rechecked, 2u) << "the ship and its library analyzed again";
	EXPECT_EQ(ShipExports(), 2u) << "exported again for the edited library";
	ship = Read(ShipPath);
	EXPECT_FALSE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending)) << ship.Describe().CStr();
	EXPECT_EQ(ship.Subs.count(FString("image:Sail")), 0u) << "the new label set: " << ship.Describe().CStr();
	EXPECT_EQ(ship.Subs.count(FString("material:Sail")), 1u) << ship.Describe().CStr();
	EndAll();
}

// labels-2 in a live host: with the resolver alive, the library's commit (its edit seen by a scan) asks the re-analysis of the
// ship that reads it through its upstream edge, once per stat of the library's file, and that analysis is a miss: the ship is
// pending at once, before anything builds it, and the resolver's next resolution exports it with the new labels. A second
// commit of the library with the same stat asks nothing. Seen failing at 290572ee (nothing analyzed a record whose input
// changed): the ship stayed labelled and not pending after the library's commit.
TEST_F(BlenderImporterTest, ALibrarysCommitInALiveHostMakesTheShipThatReadsItPending)
{
	WriteShip();
	SetShipExport();
	StartRegistryWithDdc();
	StartService();
	ASSERT_TRUE(Resolve());
	ASSERT_FALSE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	const uint64 asked = Resolver->GetCounters().InputsChanged;

	WriteBytes(LibRelative, MakeBlend(503u, "the library's blocks, its sail taken off"));
	SetShipExport(false);
	Reanalyze(LibPath);
	SRecordReading ship = Read(ShipPath);
	EXPECT_TRUE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending))
		<< "the library's commit: " << ship.Describe().CStr();
	EXPECT_EQ(Resolver->GetCounters().InputsChanged, asked + 1u);
	Reanalyze(LibPath);   // committed again, the same stat
	EXPECT_EQ(Resolver->GetCounters().InputsChanged, asked + 1u) << "asked once per stat of the input";

	ASSERT_TRUE(Resolve());
	EXPECT_EQ(ShipExports(), 2u);
	ship = Read(ShipPath);
	EXPECT_FALSE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending)) << ship.Describe().CStr();
	EXPECT_EQ(ship.Subs.count(FString("image:Sail")), 0u) << ship.Describe().CStr();
	EndAll();
}


namespace
{
// The cross-piece review's N1 stand-in for a label miss that persists: inside every Analyze of the ship (the registry's
// SetAnalyzeHookForTest, on a worker), its label index record is deleted first, as a GC could between the export's commit
// and the re-analysis - so the re-analysis never finds what the export wrote.
struct SEvictShipLabels
{
	std::atomic<bool> bOn { false };
	CDerivedDataCache* Ddc = nullptr;
	hash::SContentHash Key;
	std::atomic<uint32> Evicted { 0u };   // records there to delete
};


SEvictShipLabels GEvictShipLabels;

void EvictShipLabels (FStringView MountPath)
{
	SToolLabelRecord record;
	if (GEvictShipLabels.bOn.load(std::memory_order_acquire) && MountPath == ShipPath
		&& ReadToolLabels(*GEvictShipLabels.Ddc, GEvictShipLabels.Key, record)
		&& GEvictShipLabels.Ddc->DeleteRecord(CTreeCache::Bucket, GEvictShipLabels.Key))
	{
		GEvictShipLabels.Evicted.fetch_add(1u, std::memory_order_acq_rel);
	}
}
}


// The cross-piece review's N1: a first import whose export succeeds but whose re-analysis never finds the labels (the record
// evicted before each Analyze of the ship) used to leave ResolveNow returning with no word, and every ensure of the record
// Building for good (a re-plan of its Translate at every registry commit, a LoadNow spinning). Now the resolver warns once and
// counts it (LabelsNotFound), and the build service's plan fails with the reason: EnsureNow ends Failed at once, with the
// resolver's hook installed, and with no hook (AssetTool's cook and build after their resolution: a service of its own exports
// again from its BuildState and asks no re-analysis). Seen failing with MakePlan's check removed (AreLabelsNotFound false, as
// at 290572ee): both EnsureNow calls answered Building - the Translate settled Ready, nothing open to wait for - with no
// failure to give.
TEST_F(BlenderImporterTest, ALabelMissThatPersistsAfterAReadyExportFailsThePlanAndIsWarnedOnce)
{
	WriteShip();
	SetShipExport();
	StartRegistryWithDdc();
	ASSERT_TRUE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending));
	GEvictShipLabels.Ddc = &Ddc;
	GEvictShipLabels.Key = LabelKeyOf(ShipPath, ShipRelative);
	GEvictShipLabels.Evicted.store(0u);
	GEvictShipLabels.bOn.store(true, std::memory_order_release);
	struct SEvictOff
	{
		CAssetRegistry* Registry;
		~SEvictOff ()
		{
			GEvictShipLabels.bOn.store(false, std::memory_order_release);
			if (Registry != nullptr)
			{
				Registry->SetAnalyzeHookForTest(nullptr);
			}
		}
	} evictOff { Registry.get() };
	Registry->SetAnalyzeHookForTest(&EvictShipLabels);

	CBuildService& service = StartService();
	EXPECT_TRUE(Resolver->ResolveNow(60.0)) << "nothing waits once the export's re-analysis committed";
	ASSERT_TRUE(Settle());
	SRecordReading ship = Read(ShipPath);
	EXPECT_TRUE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending)) << ship.Describe().CStr();
	EXPECT_TRUE(ship.Subs.empty()) << ship.Describe().CStr();
	EXPECT_EQ(ShipExports(), 1u);
	EXPECT_GE(GEvictShipLabels.Evicted.load(), 1u) << "the premise: the export's record evicted before its re-analysis";
	EXPECT_EQ(Resolver->GetCounters().LabelsNotFound, 1u) << "warned once";

	const SAssetId64 id = IdOf(ShipPath);
	EXPECT_EQ(service.EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::None, 10.0), EEnsureResult::Failed);
	FString why;
	EXPECT_TRUE(service.GetFailure(id, why));
	EXPECT_TRUE(why.Contains("its export succeeded but its labels were not found by its re-analysis")) << why.CStr();
	EXPECT_EQ(Resolver->GetCounters().LabelsNotFound, 1u) << "warned once";
	EXPECT_EQ(ShipExports(), 1u);
	EndAll();

	// No resolver, no hook: a service of its own exports again (a BuildState hit), and its next plan fails the same way.
	CBuildService& next = MakeService();
	EXPECT_EQ(next.EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::None, 10.0), EEnsureResult::Failed);
	why.Clear();
	EXPECT_TRUE(next.GetFailure(id, why));
	EXPECT_TRUE(why.Contains("its export succeeded but its labels were not found by its re-analysis")) << why.CStr();
	EndAll();
}


namespace
{
// The XF3 review's label lens 1: inside the first Analyze of the ship that finds its export's label record (the re-analysis the
// translate-ready hook asked), the library is saved first - a save landing between the export's read of it and the
// re-analysis's stat. Once.
struct SSaveLibraryOnce
{
	std::atomic<bool> bOn { false };
	CDerivedDataCache* Ddc = nullptr;
	hash::SContentHash Key;
	std::filesystem::path Library;
	std::atomic<uint32> Saved { 0u };
};


SSaveLibraryOnce GSaveLibrary;

void SaveTheLibraryBeforeTheShipsReanalysis (FStringView MountPath)
{
	SToolLabelRecord record;
	if (MountPath == ShipPath && GSaveLibrary.bOn.load(std::memory_order_acquire)
		&& ReadToolLabels(*GSaveLibrary.Ddc, GSaveLibrary.Key, record)
		&& GSaveLibrary.bOn.exchange(false, std::memory_order_acq_rel)
		&& platform::WriteFileBytes(
			GSaveLibrary.Library, MakeBlend(503u, "the library's blocks, saved while the ship's labels were read")))
	{
		GSaveLibrary.Saved.fetch_add(1u, std::memory_order_acq_rel);
	}
}

// Every Analyze of the ship held for a while: ResolveNow's re-check outlasts its deadline.
std::atomic<bool> GSlowShip { false };

void HoldTheShipsAnalyze (FStringView MountPath)
{
	if (MountPath == ShipPath && GSlowShip.load(std::memory_order_acquire))
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(800));
	}
}


// A case's analyze hook, off and removed however the case ends.
struct SAnalyzeHookScope
{
	CAssetRegistry* Registry = nullptr;

	~SAnalyzeHookScope ()
	{
		GSaveLibrary.bOn.store(false, std::memory_order_release);
		GEvictShipLabels.bOn.store(false, std::memory_order_release);
		GSlowShip.store(false, std::memory_order_release);
		if (Registry != nullptr)
		{
			Registry->SetAnalyzeHookForTest(nullptr);
		}
	}
};


constexpr FStringView LabelsNotFoundText = "its export succeeded but its labels were not found by its re-analysis";
}


// The XF3 review's label lens 1 (its scenario A): the library is saved after the ship's export read it and before the
// re-analysis the hook asked statted it, so that re-analysis misses - the label record's stamp of the library is the old one.
// That is no persistent miss: the export is not the one of its inputs as they are now (CBuildService::IsLabelExportStale), so
// the resolver asks for it again instead of warning, the second export reads the saved library, and the ship gets its labels;
// a blocking ensure of it is Ready. Seen failing at 9e40e7e6 (a persistent miss judged by the .blend's stat and stamp alone):
// the resolver warned once (LabelsNotFound 1) and exported once, the ship stayed pending, and the ensure failed with N1's words.
TEST_F(BlenderImporterTest, ALibrarySavedBeforeTheExportsReanalysisIsExportedAgainNotAPersistentMiss)
{
	WriteShip();
	SetShipExport();
	StartRegistryWithDdc();
	ASSERT_TRUE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending));
	GSaveLibrary.Ddc = &Ddc;
	GSaveLibrary.Key = LabelKeyOf(ShipPath, ShipRelative);
	GSaveLibrary.Library = ContentPath(LibRelative);
	GSaveLibrary.Saved.store(0u);
	GSaveLibrary.bOn.store(true, std::memory_order_release);
	const SAnalyzeHookScope hook { Registry.get() };
	Registry->SetAnalyzeHookForTest(&SaveTheLibraryBeforeTheShipsReanalysis);

	CBuildService& service = StartService();
	EXPECT_TRUE(Resolver->ResolveNow(60.0));
	ASSERT_TRUE(Settle());
	ASSERT_EQ(GSaveLibrary.Saved.load(), 1u) << "the premise: the library saved before the export's re-analysis";
	EXPECT_EQ(Resolver->GetCounters().LabelsNotFound, 0u) << "no persistent miss: an input the export read changed";
	EXPECT_EQ(ShipExports(), 2u) << "exported again, reading the saved library";
	const SRecordReading ship = Read(ShipPath);
	EXPECT_FALSE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending)) << ship.Describe().CStr();
	EXPECT_EQ(ship.Subs.count(FString("mesh:#0")), 1u) << ship.Describe().CStr();
	FString failure;
	EXPECT_EQ(Build(service, IdOf(ShipPath), &failure), EEnsureResult::Ready) << failure.CStr();
	EndAll();
}

// The XF3 review's label lens 1 (its scenario B): a ship whose labels are known but leave it no sub-entry (the folder's Types
// filter keeps frt.Model alone) is made pending by its library's commit in a live host, with "none" kept, so its plan waits.
// The export of before is not what that wait is judged by - the resolver forgot it once the labels were found
// (CBuildService::ForgetLabelExport), and the library it read changed since: an escalated ensure asks for the export again,
// and the resolution gives the ship its labels. Seen failing at 9e40e7e6: the ensure failed at once with N1's words (the first
// export's record, the .blend's stat and stamp unchanged), and nothing exported the ship again.
TEST_F(BlenderImporterTest, ALabelledShipWithNoSubEntryThatItsLibrarysCommitMadePendingIsExportedAgain)
{
	Tree->WriteProjectRules("FormatVersion: 1\nTypes:\n  Include: [ frt.Model ]\n");
	WriteShip();
	SetShipExport();
	StartRegistryWithDdc();
	CBuildService& service = StartService();
	ASSERT_TRUE(Resolve());
	ASSERT_FALSE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	ASSERT_TRUE(Read(ShipPath).Subs.empty())
		<< "the premise, every sub-entry filtered: " << Read(ShipPath).Describe().CStr();
	ASSERT_EQ(ShipExports(), 1u);

	WriteBytes(LibRelative, MakeBlend(503u, "the library's blocks, its sail taken off"));
	SetShipExport(false);
	Reanalyze(LibPath);
	ASSERT_TRUE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending))
		<< "the premise, its library's commit: " << Read(ShipPath).Describe().CStr();
	const SAssetId64 id = IdOf(ShipPath);
	EXPECT_NE(service.Ensure(id, EBuildPriority::Escalated), EEnsureResult::Failed) << Failure(service, id).CStr();
	ASSERT_TRUE(Resolve());
	EXPECT_EQ(ShipExports(), 2u) << "exported again for its library's edit";
	EXPECT_FALSE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	EXPECT_EQ(Resolver->GetCounters().LabelsNotFound, 0u);
	FString why;
	(void)service.GetFailure(id, why);
	EXPECT_FALSE(why.Contains(LabelsNotFoundText)) << why.CStr();
	EndAll();
}

// The XF3 review's Codex 5: N1's failure is no dead end - a Retry of the record drops the export it was judged by, so the next
// ensure asks for the export once more, and with the miss gone (no more eviction) the labels come and the model builds. Seen
// failing at 9e40e7e6 (a Retry kept the record of that export): the ensure after the Retry failed at once with N1's words.
TEST_F(BlenderImporterTest, ARetryOfAPersistentLabelMissExportsItOnceMore)
{
	WriteShip();
	SetShipExport();
	StartRegistryWithDdc();
	ASSERT_TRUE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending));
	GEvictShipLabels.Ddc = &Ddc;
	GEvictShipLabels.Key = LabelKeyOf(ShipPath, ShipRelative);
	GEvictShipLabels.Evicted.store(0u);
	GEvictShipLabels.bOn.store(true, std::memory_order_release);
	const SAnalyzeHookScope hook { Registry.get() };
	Registry->SetAnalyzeHookForTest(&EvictShipLabels);
	CBuildService& service = StartService();
	EXPECT_TRUE(Resolver->ResolveNow(60.0));
	ASSERT_TRUE(Settle());
	const SAssetId64 id = IdOf(ShipPath);
	ASSERT_EQ(service.EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::None, 10.0), EEnsureResult::Failed)
		<< "the premise: N1";

	GEvictShipLabels.bOn.store(false, std::memory_order_release);
	service.Retry(id);
	EXPECT_NE(service.EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed)
		<< Failure(service, id).CStr();
	ASSERT_TRUE(Settle());   // the re-analysis its export's commit asked
	EXPECT_FALSE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	FString failure;
	EXPECT_EQ(Build(service, id, &failure), EEnsureResult::Ready) << failure.CStr();
	EndAll();
}

// The XF3 review's Codex 4: a labelled ship made pending (its library edited) keeps its labels meanwhile and plans from them;
// once its new export's re-analysis misses for good (the record evicted before each Analyze), its plans fail with N1's words
// too - kept labels may name what the file no longer holds, and AssetTool would build them as if current. Seen failing at
// 9e40e7e6 (N1 only for a record without sub-entries): the ensure of the ship's mesh ended Ready from the kept labels.
TEST_F(BlenderImporterTest, APersistentLabelMissOfAShipThatKeptItsLabelsFailsItsPlansToo)
{
	WriteShip();
	SetShipExport();
	StartRegistryWithDdc();
	CBuildService& service = StartService();
	ASSERT_TRUE(Resolve());
	const SAssetId64 mesh = IdOf(FString::Format("{}#mesh:#flat", ShipPath).View());
	FString failure;
	ASSERT_EQ(Build(service, mesh, &failure), EEnsureResult::Ready) << failure.CStr();

	WriteBytes(LibRelative, MakeBlend(503u, "the library's blocks, its sail taken off"));
	SetShipExport(false);
	Reanalyze(LibPath);
	ASSERT_TRUE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	ASSERT_EQ(Read(ShipPath).Subs.count(FString("mesh:#flat")), 1u)
		<< "the premise, its labels kept: " << Read(ShipPath).Describe().CStr();
	GEvictShipLabels.Ddc = &Ddc;
	GEvictShipLabels.Key = LabelKeyOf(ShipPath, ShipRelative);
	GEvictShipLabels.Evicted.store(0u);
	GEvictShipLabels.bOn.store(true, std::memory_order_release);
	const SAnalyzeHookScope hook { Registry.get() };
	Registry->SetAnalyzeHookForTest(&EvictShipLabels);
	EXPECT_TRUE(Resolver->ResolveNow(60.0));
	ASSERT_TRUE(Settle());
	EXPECT_EQ(ShipExports(), 2u);
	EXPECT_EQ(Resolver->GetCounters().LabelsNotFound, 1u) << "warned once";
	ASSERT_TRUE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	EXPECT_EQ(Build(service, mesh, &failure), EEnsureResult::Failed);
	EXPECT_TRUE(failure.Contains(LabelsNotFoundText)) << failure.CStr();
	EndAll();
}

// The XF3 review's Codex 6, a removed input in a live host: the library's removal leaves no record whose referencers could be
// asked, so the resolver asks the records that read it at their last commit (ReadersOf): the ship's re-analysis misses (the
// library's stamp has no file now), it is pending at once, and the resolution exports it without the library. Seen failing at
// 9e40e7e6 (a removal only forgot the record): the ship stayed labelled, nothing asked.
TEST_F(BlenderImporterTest, ALibrarysRemovalInALiveHostMakesTheShipThatReadItPending)
{
	WriteShip();
	SetShipExport();
	StartRegistryWithDdc();
	StartService();
	ASSERT_TRUE(Resolve());
	ASSERT_FALSE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	const uint64 asked = Resolver->GetCounters().InputsChanged;

	std::error_code ec;
	ASSERT_TRUE(std::filesystem::remove(ContentPath(LibRelative), ec)) << ec.message();
	Reanalyze(LibPath);
	ASSERT_FALSE(Read(LibPath).bFound) << "the premise: the library's record removed";
	EXPECT_EQ(Resolver->GetCounters().InputsChanged, asked + 1u) << "the ship that read it asked";
	EXPECT_TRUE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	ASSERT_TRUE(Resolve());
	EXPECT_EQ(ShipExports(), 2u);
	EXPECT_FALSE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	EndAll();
}

// A library with a meta that is renamed: its record goes on under its id, but the ship's file names the old place, where nothing
// is now. The ship is asked as when the library is removed, and again when it is back.
TEST_F(BlenderImporterTest, ALibrarysMoveInALiveHostMakesTheShipThatReadItPendingAndSoDoesItsReturn)
{
	WriteShip();
	WriteMeta(LibRelative, "3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1b");
	SetShipExport();
	StartRegistryWithDdc();
	StartService();
	ASSERT_TRUE(Resolve());
	ASSERT_FALSE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	const uint32 exports = ShipExports();

	const std::filesystem::path folder = ContentPath(LibRelative).parent_path();
	const std::filesystem::path other = ContentPath("Бібліотеки інші");
	for (const bool bAway : { true, false })
	{
		std::error_code ec;
		std::filesystem::rename(bAway ? folder : other, bAway ? other : folder, ec);
		ASSERT_FALSE(ec) << ec.message();
		const uint64 asked = Resolver->GetCounters().InputsChanged;
		ASSERT_TRUE(Registry->ScanPathsSynchronous(std::vector<FString> { FString("/Project") }, 60.0));
		ASSERT_TRUE(Settle());
		ASSERT_EQ(Read(LibPath).bFound, !bAway) << "the premise: the library's record moved";
		EXPECT_GT(Resolver->GetCounters().InputsChanged, asked) << "the ship that read it asked";
		ASSERT_TRUE(Resolve());
		if (bAway)
		{
			EXPECT_GT(ShipExports(), exports)
				<< "without the library; the first export's labels serve again when it is back";
		}
		EXPECT_FALSE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending))
			<< Read(ShipPath).Describe().CStr();
	}
	EndAll();
}

// The XF3 review's Codex 6, a companion in a live host: a cache the ship's export read that no importer claims is a companion of
// its record, and its edit commits the cache's file row alone - no record changes, so no referencer is there to ask. The
// registry's companion ring names it, and the resolver asks the ship, whose last commit named it: its re-analysis misses (the
// cache's stamp), it is pending at once, and the resolution exports it again. Seen failing at the commit before this one
// (nothing read the companion ring): the ship stayed labelled, nothing asked.
TEST_F(BlenderImporterTest, ACompanionsEditInALiveHostMakesTheShipThatReadItPending)
{
	WriteShip();
	WriteContent(CacheRelative, "an Alembic cache");   // the canned export's cache input, there now: a companion of the ship
	SetShipExport();
	StartRegistryWithDdc();
	StartService();
	ASSERT_TRUE(Resolve());
	const SRecordReading ship = Read(ShipPath);
	ASSERT_FALSE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending)) << ship.Describe().CStr();
	ASSERT_NE(std::find(ship.Companions.begin(), ship.Companions.end(), FString(CachePath)), ship.Companions.end())
		<< "the premise: the cache a companion of the ship: " << ship.Describe().CStr();
	const uint64 asked = Resolver->GetCounters().InputsChanged;

	WriteContent(CacheRelative, "an Alembic cache, baked again");
	ASSERT_TRUE(Registry->ScanPathsSynchronous(std::vector<FString> { FString(CachePath) }, 60.0));
	ASSERT_TRUE(Settle());
	EXPECT_EQ(Resolver->GetCounters().InputsChanged, asked + 1u) << "the ship that read it asked";
	EXPECT_TRUE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	ASSERT_TRUE(Resolve());
	EXPECT_EQ(ShipExports(), 2u);
	EXPECT_FALSE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	EndAll();
}

// The XF3 review's label lens 3: a change set the registry's ring cannot list (an overflow, a compaction, an adopted image) says
// nothing of which inputs changed, so the resolver analyzes every record of each tool importer met again, as ResolveNow does: a
// ship adopted from a snapshot whose library was edited since is pending after it. The window is forced through OnCommit (the
// hosts' entry point when they drain the registry themselves): the resolver brought back to revision 0, then a refresh-all,
// which the adopted image's dropped history makes unlistable. Seen failing at 9e40e7e6 (that branch walked the records'
// flags alone): the ship stayed labelled with the old library's labels, nothing asked.
TEST_F(BlenderImporterTest, AChangeSetTheRingCannotListAnalyzesEveryBlenderRecordAgain)
{
	WriteShip();
	SetShipExport();
	StartRegistryWithDdc(true);
	StartService();
	ASSERT_TRUE(Resolve());
	EndAll();
	Registry->ShutDown();   // a writer: its snapshot
	Registry.reset();

	WriteBytes(LibRelative, MakeBlend(503u, "the library's blocks, its sail taken off"));
	SetShipExport(false);
	StartRegistryWithDdc(true);
	ASSERT_FALSE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending))
		<< "the premise: the snapshot's labels, kept by the fast path";
	StartService();
	const uint64 asked = Resolver->GetCounters().InputsChanged;
	SAssetChangeSet back;
	back.Revision = 0u;
	Resolver->OnCommit(back);
	SAssetChangeSet all;
	all.bRefreshAll = true;
	all.Revision = Registry->GetRevision();
	Resolver->OnCommit(all);
	EXPECT_GE(Resolver->GetCounters().InputsChanged, asked + 2u) << "the ship and its library analyzed again";
	ASSERT_TRUE(Settle());
	EXPECT_TRUE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	ASSERT_TRUE(Resolve());
	EXPECT_EQ(ShipExports(), 2u);
	EXPECT_EQ(Read(ShipPath).Subs.count(FString("image:Sail")), 0u)
		<< "the new label set: " << Read(ShipPath).Describe().CStr();
	EndAll();
}

// The XF3 review's Codex 7: ResolveNow's first step, the re-check of every Blender record, can outlast the caller's deadline;
// what it has not committed yet may still carry stale labels, so the resolution is not done and says so (false), whatever is
// pending at that moment. Seen failing at 9e40e7e6 (the re-check's result ignored): ResolveNow(0.2) answered true with the
// ship's re-analysis still running.
TEST_F(BlenderImporterTest, ResolveNowIsFalseWhenItsReCheckOutlastsTheDeadline)
{
	WriteShip();
	SetShipExport();
	StartRegistryWithDdc();
	StartService();
	ASSERT_TRUE(Resolve());
	const SAnalyzeHookScope hook { Registry.get() };
	GSlowShip.store(true, std::memory_order_release);
	Registry->SetAnalyzeHookForTest(&HoldTheShipsAnalyze);
	EXPECT_FALSE(Resolver->ResolveNow(0.2)) << "the ship's re-check had not committed";
	GSlowShip.store(false, std::memory_order_release);
	ASSERT_TRUE(Settle());
	EXPECT_TRUE(Resolver->ResolveNow(60.0));
	EndAll();
}

// The XF3 review's label lens 4 and Codex 3 (older than M9c for every importer with settings): a meta broken by hand, its GUID
// kept, gives the record its last good copy's values (§4.6), and the build service now resolves a step's settings so too
// (ReadLastGoodMetaOf), not from the rules alone. So the ship's export after the meta broke runs with the meta's
// ApplyModifiers: false, and keys the label index as the re-analysis reads it: the labels are found. Seen failing at 9e40e7e6:
// the export asked ApplyModifiers true (the rules' default), its label record went under a key no Analyze reads, and the
// re-analysis's miss was warned of as N1's (LabelsNotFound 1, the ship pending).
TEST_F(BlenderImporterTest, AShipWhoseMetaBrokeIsExportedWithItsLastGoodMetasSettings)
{
	WriteShip();
	WriteMeta(ShipRelative, ShipGuid, "Settings:\n  ApplyModifiers: false\n");
	SetShipExport();
	StartRegistryWithDdc();
	StartService();
	ASSERT_TRUE(Resolve());
	ASSERT_FALSE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();

	WriteContent(
		FString::Format("{}.meta", ShipRelative).View(),
		FString::Format("FormatVersion: 1\nGuid: {}\nSettings: [ ApplyModifiers\n", ShipGuid).View());
	Reanalyze(ShipPath);
	ASSERT_EQ(FindStoredFile(Registry->Live(), ShipPath)->MetaState, EMetaState::Broken)
		<< "the premise: the meta broken";
	WriteBytes(ShipRelative, MakeBlend(503u, "REND fake blocks, saved again"));
	Reanalyze(ShipPath);
	ASSERT_TRUE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending))
		<< "the premise, saved: " << Read(ShipPath).Describe().CStr();
	ASSERT_TRUE(Resolve());
	EXPECT_EQ(ShipExports(), 2u);
	EXPECT_EQ(Resolver->GetCounters().LabelsNotFound, 0u);
	EXPECT_FALSE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	const std::vector<SToolRequest> requests = Tool.GetRequests();
	const std::filesystem::path ship = platform::NormalizePath(ContentPath(ShipRelative));
	const auto last = std::find_if(
		requests.rbegin(), requests.rend(),
		[&ship] (const SToolRequest& Request) { return platform::NormalizePath(Request.Source.ToPath()) == ship; });
	ASSERT_NE(last, requests.rend());
	EXPECT_NE(
		std::find(
			last->Settings.begin(), last->Settings.end(),
			std::pair<FString, FString>(FString("ApplyModifiers"), FString("false"))),
		last->Settings.end())
		<< "the last good meta's settings";
	EndAll();
}


// An input in another mount than the model's - a cache the /Project ship reads from /Engine - is checked through the registry's
// own mount table (SAnalyzeContext::Mounts), with no process-wide table installed, as AssetTool and these registries run: its
// edit after the export is a miss, LabelsPending, and the resolver asks for the export again. (Seen failing with ToDiskPath
// mapping only the model's own mount and the process's table, as before M's request (b): the edit was a hit, not checked.)
TEST_F(BlenderImporterTest, AnEditOfAnInputInAnotherMountIsAMissWithNoProcessMountTable)
{
	ASSERT_EQ(paths::GetMountTable(), nullptr) << "the case's premise: no process-wide mount table, as in AssetTool";
	constexpr FStringView EngineCacheRelative = "Кеш/Спільний.abc";
	constexpr FStringView EngineCachePath = "/Engine/Кеш/Спільний.abc";
	Tree->WriteEngineContent(EngineCacheRelative, "an Alembic cache the engine ships");
	WriteShip();
	SetShipExport(true, { Tree->Tree.EngineContent() / EngineCacheRelative.ToPath() });
	StartRegistryWithDdc();
	StartService();
	ASSERT_TRUE(Resolve());
	SRecordReading ship = Read(ShipPath);
	ASSERT_FALSE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending)) << ship.Describe().CStr();
	ASSERT_NE(
		std::find(ship.Companions.begin(), ship.Companions.end(), FString(EngineCachePath)), ship.Companions.end())
		<< "the premise: the export reported the /Engine input";
	EXPECT_EQ(ShipExports(), 1u);
	EndAll();   // no resolver: Analyze alone

	Tree->WriteEngineContent(EngineCacheRelative, "an Alembic cache the engine ships, baked again");
	Reanalyze(ShipPath);
	ship = Read(ShipPath);
	EXPECT_TRUE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending))
		<< "the /Engine input edited: " << ship.Describe().CStr();

	StartService();
	ASSERT_TRUE(Resolve());
	EXPECT_EQ(ShipExports(), 2u) << "the export asked again";
	EXPECT_FALSE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	EndAll();
}

// An input in a mount the registry no longer has - a plugin removed since the export, the .blend and the DDC unchanged - is a
// miss: the registry's table is the one its exports mapped every input through (an input in no mount is IMP012 and records
// nothing), so an input it cannot map is no longer the file the export read, and only an export can say what the model reads
// now. The export without it gives the labels again. (Seen failing with such an input skipped as unverifiable, as before the
// review of M's request (b): the re-analysis was a hit with the removed plugin's companion, and nothing asked for an export.)
TEST_F(BlenderImporterTest, AnInputInAMountTheRegistryNoLongerHasIsAMiss)
{
	constexpr FStringView Plugin = "Кеші";
	constexpr FStringView PluginCacheRelative = "Спільний.abc";
	constexpr FStringView PluginCachePath = "/Plugin.Кеші/Спільний.abc";
	Tree->WritePluginRules(Plugin, "FormatVersion: 1\n");
	Tree->WritePluginContent(Plugin, PluginCacheRelative, "an Alembic cache the plugin ships");
	WriteShip();
	SetShipExport(true, { Tree->PluginDir(Plugin) / "Content" / PluginCacheRelative.ToPath() });
	StartRegistryWithDdc();
	StartService();
	ASSERT_TRUE(Resolve());
	SRecordReading ship = Read(ShipPath);
	ASSERT_FALSE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending)) << ship.Describe().CStr();
	ASSERT_NE(
		std::find(ship.Companions.begin(), ship.Companions.end(), FString(PluginCachePath)), ship.Companions.end())
		<< "the premise: the export reported the plugin's input: " << ship.Describe().CStr();
	EXPECT_EQ(ShipExports(), 1u);
	EndAll();
	Registry->ShutDown();
	Registry.reset();

	// The plugin removed: the project's registry has no /Plugin.Кеші, and the ship's entry in the label index names its file.
	std::error_code ec;
	std::filesystem::remove_all(Tree->PluginDir(Plugin), ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	StartRegistryWithDdc();
	ASSERT_EQ(Registry->GetMounts().Find(FStringView("Plugin.Кеші")), nullptr) << "the premise: the plugin is no mount";
	Reanalyze(ShipPath);
	ship = Read(ShipPath);
	EXPECT_TRUE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending))
		<< "an input of a removed mount: " << ship.Describe().CStr();

	// Exported again, now without the plugin's file: labels, and no input of a mount the registry lacks.
	SetShipExport();
	StartService();
	ASSERT_TRUE(Resolve());
	EXPECT_EQ(ShipExports(), 2u) << "the export asked again";
	ship = Read(ShipPath);
	EXPECT_FALSE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending)) << ship.Describe().CStr();
	EXPECT_TRUE(
		std::find(ship.Companions.begin(), ship.Companions.end(), FString(PluginCachePath)) == ship.Companions.end())
		<< ship.Describe().CStr();
	EndAll();
}

// The Translate over the canned export (decisions 25-27): with only a pass-through image, its intermediate is the one a .gltf
// of the same files beside the same texture writes (byte for byte: the slot names that texture's mount path); its Labels
// value is the label table of DescribeGltfLabels over the canned JSON; with a written image too, that image's slot names the
// model's own image:Sail and the step writes Image:Sail. (Seen failing with a pass-through image embedded whatever answers its
// source: the step wrote Image:Hull, the two intermediates differed, and the label table's image:Hull had no edge.)
TEST_F(BlenderImporterTest, TheTranslateWritesAGltfsIntermediateItsLabelTableAndTheWrittenImagesValue)
{
	// The .gltf of the canned files, beside the same texture the ship's export passes through.
	std::vector<uint8> buffer;
	const FString json = MakeExportJson(false, buffer);
	WriteContent("Текстури/Same.gltf", json.View());
	WriteBytes("Текстури/export.bin", buffer);
	WriteShip();
	SetShipExport(false);
	StartRegistryWithDdc();
	CBuildService& service = StartService();
	ASSERT_TRUE(Resolve());
	FString failure;
	ASSERT_EQ(Build(service, IdOf("/Project/Текстури/Same.gltf"), &failure), EEnsureResult::Ready) << failure.CStr();
	ASSERT_EQ(Build(service, IdOf(ShipPath), &failure), EEnsureResult::Ready) << failure.CStr();
	EndAll();

	const std::optional<SBuildStateEntry> translated = BlenderTranslateEntryOf(ShipPath);
	ASSERT_TRUE(translated.has_value());
	EXPECT_EQ(
		translated->ValueNames,
		(std::vector<FString> { FString(ModelIntermediateValue), FString(ToolLabelsValueName) }));
	const std::optional<std::vector<uint8>> intermediate = ValueOf(*translated, ModelIntermediateValue);
	ASSERT_TRUE(intermediate.has_value());
	EXPECT_EQ(*intermediate, IntermediateOf("/Project/Текстури/Same.gltf"))
		<< "the intermediate a .gltf of the same files writes";

	// The label table: DescribeGltfLabels over the canned JSON, the pass-through image an external one naming its texture.
	const std::optional<std::vector<uint8>> labels = ValueOf(*translated, ToolLabelsValueName);
	ASSERT_TRUE(labels.has_value());
	SAnalyzeResult read;
	std::vector<SBlenderLabelInput> inputs;
	FString error;
	ASSERT_TRUE(ReadBlenderLabels(*labels, ShipPath, read, inputs, &error)) << error.CStr();
	const TGltfDataPtr document = ParseGltfJson(json.View().AsBytes(), &error);
	ASSERT_TRUE(document) << error.CStr();
	SAnalyzeInput model;
	model.FileMountPath = ShipPath;
	const auto resolveUri = [] (FStringView Uri, FStringView, bool bImage, SAnalyzeResult&)
	{
		SGltfUriPaths paths;
		if (bImage && Uri == "Hull.png")
		{
			paths.Picked = FString(HullPath);
		}
		return paths;
	};
	SAnalyzeResult described;
	DescribeGltfLabels(
		*document, SGltfLabelResolver { model, resolveUri, [] (FStringView) { return true; } }, described);
	ASSERT_EQ(read.SubEntries.size(), described.SubEntries.size());
	for (size_t i = 0u; i < read.SubEntries.size(); ++i)
	{
		EXPECT_EQ(read.SubEntries[i].Label, described.SubEntries[i].Label);
		EXPECT_EQ(read.SubEntries[i].SubId, described.SubEntries[i].SubId);
		EXPECT_EQ(read.SubEntries[i].Type, described.SubEntries[i].Type);
		EXPECT_EQ(read.SubEntries[i].Flags, described.SubEntries[i].Flags);
		EXPECT_EQ(read.SubEntries[i].Tags.size(), described.SubEntries[i].Tags.size());
	}
	ASSERT_EQ(read.Edges.size(), described.Edges.size());
	for (size_t i = 0u; i < read.Edges.size(); ++i)
	{
		EXPECT_EQ(read.Edges[i].FromSub, described.Edges[i].FromSub);
		EXPECT_EQ(read.Edges[i].TargetPath, described.Edges[i].TargetPath);
		EXPECT_EQ(read.Edges[i].Flags, described.Edges[i].Flags);
		EXPECT_EQ(read.Edges[i].FieldPath, described.Edges[i].FieldPath);
	}
	ASSERT_EQ(read.Tags.size(), described.Tags.size());
	for (size_t i = 0u; i < read.Tags.size(); ++i)
	{
		EXPECT_EQ(read.Tags[i].Key, described.Tags[i].Key);
		EXPECT_EQ(read.Tags[i].Value, described.Tags[i].Value);
	}
	EXPECT_EQ(read.Companions, described.Companions);
	const std::vector<SBlenderLabelInput> expectedInputs {
		{ FString(LibPath), true, false }, { FString(CachePath), false, false }, { FString(HullPath), true, true },
	};
	EXPECT_EQ(inputs, expectedInputs) << "each reported input once, in mount path order";

	// With a written image: its slot names the model's own entry, and the step writes its value.
	{
		SetShipExport(true);
		WriteBytes(ShipRelative, MakeBlend(503u, "saved again with the sail painted"));
		Rescan({ ShipPath });
		CBuildService& again = StartService();
		ASSERT_TRUE(Resolve());
		ASSERT_EQ(Build(again, IdOf(FString::Format("{}#image:Sail", ShipPath).View()), &failure), EEnsureResult::Ready)
			<< failure.CStr();
		EndAll();
	}
	const std::optional<SBuildStateEntry> sail = BlenderTranslateEntryOf(ShipPath);
	ASSERT_TRUE(sail.has_value());
	EXPECT_EQ(
		sail->ValueNames,
		(std::vector<FString> {
			FString(ModelIntermediateValue), FString("Image:Sail"), FString(ToolLabelsValueName)
		}));
	SModelIntermediate decoded;
	const std::optional<std::vector<uint8>> sailIntermediate = ValueOf(*sail, ModelIntermediateValue);
	ASSERT_TRUE(sailIntermediate.has_value() && ReadModelIntermediate(*sailIntermediate, decoded, error))
		<< error.CStr();
	ASSERT_EQ(decoded.Materials.size(), 3u);
	const SModelMaterial& hull = decoded.Materials[0];
	const SModelMaterial& sailMaterial = decoded.Materials[1];
	EXPECT_EQ(hull.SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString(HullPath));
	EXPECT_TRUE(hull.SlotLabels[static_cast<uint32>(EModelMaterialSlot::BaseColor)].IsEmpty());
	EXPECT_EQ(sailMaterial.SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString(ShipPath));
	EXPECT_EQ(sailMaterial.SlotLabels[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString("image:Sail"));
}

// Inputs (decisions 22, 32): one outside every mount fails the export with IMP012, the model's load with it; the library's edit
// and a missing input's creation each translate the model again. (Seen failing with RunTool's IMP012 dropped: the step failed
// with "the source kept changing while the tool ran" instead, naming no IMP012 and no outside.png.)
TEST_F(BlenderImporterTest, AnOutsideInputIsImp012AndALibrarysEditOrACreatedInputTranslatesAgain)
{
	WriteShip();
	const std::filesystem::path outside = Tree->Tree.Root / FStringView("Поза монтуванням/outside.png").ToPath();
	std::error_code ec;
	std::filesystem::create_directories(outside.parent_path(), ec);
	ASSERT_TRUE(platform::WriteFileBytes(outside, MakeColourPng(1u, 2u, 3u)));
	SetShipExport(true, { outside });
	StartRegistryWithDdc();
	{
		CBuildService& service = StartService();
		FString failure;
		EXPECT_EQ(Build(service, IdOf(ShipPath), &failure), EEnsureResult::Failed);
		EXPECT_TRUE(failure.Contains("IMP012")) << failure.CStr();
		EXPECT_TRUE(failure.Contains("outside.png")) << failure.CStr();
		EndAll();
	}

	SetShipExport(true);
	WriteBytes(ShipRelative, MakeBlend(503u, "saved again without the outside image"));
	Rescan({ ShipPath });
	{
		CBuildService& service = StartService();
		ASSERT_TRUE(Resolve());
		FString failure;
		ASSERT_EQ(Build(service, IdOf(ShipPath), &failure), EEnsureResult::Ready) << failure.CStr();
		EXPECT_EQ(ShipExports(), 2u) << "the failed export, then this one";
		EndAll();
	}
	// The library edited: its record is a recorded Build:File input of the step.
	WriteBytes(LibRelative, MakeBlend(503u, "the library's blocks, one vertex moved"));
	Rescan({ LibPath });
	{
		CBuildService& service = StartService();
		FString failure;
		ASSERT_TRUE(Resolve());
		ASSERT_EQ(Build(service, IdOf(ShipPath), &failure), EEnsureResult::Ready) << failure.CStr();
		EXPECT_EQ(ShipExports(), 3u) << "the library's edit exported the ship again";
		EndAll();
	}
	// The missing cache created: a recorded absent input.
	WriteBytes(CacheRelative, BytesOf("an Alembic cache"));
	Rescan({ CachePath });
	{
		CBuildService& service = StartService();
		FString failure;
		ASSERT_TRUE(Resolve());
		ASSERT_EQ(Build(service, IdOf(ShipPath), &failure), EEnsureResult::Ready) << failure.CStr();
		EXPECT_EQ(ShipExports(), 4u) << "the created input exported the ship again";
		EndAll();
	}
}

// Settings (decision 31): frt.BlenderSettings' own four reach the request by name, resolved; a Model.Gltf/* preset and a
// `For: Model.Gltf` rule set the inherited fields of a .blend (the translation's echo in its intermediate), and a `For:
// Model.Blender` rule never reaches a .gltf. (Seen failing with MakeBlenderToolSettings sending only the values that differ
// from their defaults: Collection and IncludeHidden were not in the request. RulesTest's derived-matching cases are seen
// failing with IsSettingsSchemaOf reduced to pointer equality.)
TEST_F(BlenderImporterTest, TheSettingsReachTheRequestByNameAndModelGltfRulesApplyToABlend)
{
	Tree->WriteProjectRules(
		"FormatVersion: 1\nPresets:\n  Model.Gltf/Big: { ScaleFactor: 2 }\nRules:\n"
		"  - { Match: \"*.blend\", Preset: Model.Gltf/Big }\n"
		"  - { Match: \"*.blend\", For: Model.Gltf, Settings: { Tangents: Import } }\n"
		"  - { Match: \"*.blend\", For: Model.Blender, Settings: { Scene: Main, ApplyModifiers: false } }\n"
		"  - { Match: \"*.gltf\", For: Model.Blender, Settings: { ScaleFactor: 3 } }\n");
	WriteShip();
	SetShipExport(false);
	std::vector<uint8> buffer;
	WriteContent("Кораблі/Plain.gltf", MakeExportJson(false, buffer).View());
	WriteBytes("Кораблі/export.bin", buffer);
	StartRegistryWithDdc();
	CBuildService& service = StartService();
	ASSERT_TRUE(Resolve());
	FString failure;
	ASSERT_EQ(Build(service, IdOf(ShipPath), &failure), EEnsureResult::Ready) << failure.CStr();
	EndAll();

	const std::vector<SToolRequest> requests = Tool.GetRequests();
	const std::filesystem::path ship = platform::NormalizePath(ContentPath(ShipRelative));
	const auto request = std::find_if(
		requests.begin(), requests.end(),
		[&ship] (const SToolRequest& Request) { return platform::NormalizePath(Request.Source.ToPath()) == ship; });
	ASSERT_NE(request, requests.end());
	const std::vector<std::pair<FString, FString>> expected {
		{ FString("Scene"), FString("Main") }, { FString("Collection"), FString() },
		{ FString("ApplyModifiers"), FString("false") }, { FString("IncludeHidden"), FString("false") },
	};
	EXPECT_EQ(request->Settings, expected);
	EXPECT_EQ(FStringView(request->Tool), FStringView("Blender"));

	const std::optional<SBuildStateEntry> translated = BlenderTranslateEntryOf(ShipPath);
	ASSERT_TRUE(translated.has_value());
	const std::optional<std::vector<uint8>> bytes = ValueOf(*translated, ModelIntermediateValue);
	SModelIntermediate intermediate;
	FString error;
	ASSERT_TRUE(bytes.has_value() && ReadModelIntermediate(*bytes, intermediate, error)) << error.CStr();
	EXPECT_EQ(intermediate.Settings.ScaleFactor, 2.0) << "the Model.Gltf/Big preset";
	EXPECT_EQ(intermediate.Settings.Tangents, EModelTangents::Import) << "the For: Model.Gltf rule";

	// The .gltf beside it: Model.Blender's rule never reaches it.
	std::vector<SDiagnostic> ignored;
	const std::shared_ptr<const SScanScope> scope = Registry->GetRules().OpenFolderScope("/Project/Кораблі", ignored);
	ASSERT_NE(scope, nullptr);
	const SEffectiveFileSettings plain =
		Registry->GetRules().ResolveFile(*scope, "/Project/Кораблі/Plain.gltf", {}, false);
	ASSERT_NE(plain.Importer, nullptr);
	EXPECT_EQ(FStringView(plain.Importer->Name), FStringView("Model.Gltf"));
	EXPECT_EQ(FindSettingValue(plain.Settings, "ScaleFactor"), "1")
		<< "a For: Model.Blender rule never reaches a .gltf";
	EXPECT_TRUE(FindSettingValue(plain.Settings, "Scene").IsEmpty()) << "no such field in a .gltf's table";
}

// Decision 33: a file saved by a newer Blender than the located one is a warning of Analyze, never an error. (Seen failing with
// the warning dropped.)
TEST_F(BlenderImporterTest, AFileANewerBlenderSavedIsAWarning)
{
	WriteBytes(ShipRelative, MakeBlend(504u));
	WriteBytes("Кораблі/Older.blend", MakeBlend(279u));
	StartRegistryWithDdc();
	const SRecordReading ship = Read(ShipPath);
	EXPECT_EQ(ship.Status, EImportStatus::Analyzed);
	const auto newer = std::find_if(ship.Problems.begin(), ship.Problems.end(), [] (const SDiagnostic& D)
	{
		return D.Message == "saved by Blender 5.4, newer than the located 5.3: the export may lose data";
	});
	ASSERT_NE(newer, ship.Problems.end()) << ship.Describe().CStr();
	EXPECT_EQ(newer->Severity, ESeverity::Warning);
	EXPECT_TRUE(Read("/Project/Кораблі/Older.blend").Problems.empty())
		<< Read("/Project/Кораблі/Older.blend").Describe().CStr();
}

// A pass-through image whose source no record answers (a scan rule excludes the texture) names no image in its material's
// slot - as Model.Gltf's slot with an external image no record answers (decision 26) - and is never embedded from the
// export's copy, whose source neither the step's key (a Build:Path input: the resolution alone) nor the label table follows:
// its entry is an edge to the file, unresolved, with no build and no value, so the texture's repaint leaves nothing stale in
// the model. (Seen failing with the copy embedded, as M's first Translate did: the step wrote Image:Hull, image:Hull was
// Embedded with no edge, and the slot named the model's own image:Hull.)
TEST_F(BlenderImporterTest, APassThroughImageNoRecordAnswersIsNoImageOfTheModel)
{
	Tree->WriteProjectRules(FString::Format("FormatVersion: 1\nScan:\n  Exclude: [ \"{}\" ]\n", HullPath).View());
	WriteShip();
	SetShipExport(false);
	StartRegistryWithDdc();
	ASSERT_FALSE(Read(HullPath).bFound) << "the case's premise: no record answers the texture";
	CBuildService& service = StartService();
	ASSERT_TRUE(Resolve());
	FString failure;
	ASSERT_EQ(Build(service, IdOf(ShipPath), &failure), EEnsureResult::Ready) << failure.CStr();
	EndAll();

	const SRecordReading ship = Read(ShipPath);
	ASSERT_EQ(ship.Subs.count(FString("image:Hull")), 1u) << ship.Describe().CStr();
	EXPECT_EQ(ship.Subs.at(FString("image:Hull")), ERecordFlags::None) << "not Embedded: nothing builds it";
	EXPECT_TRUE(ship.HasEdge("image:Hull", HullPath, PathEdge, "images.0.uri"))
		<< "it names the file, unresolved: " << ship.Describe().CStr();
	const std::optional<SBuildStateEntry> translated = BlenderTranslateEntryOf(ShipPath);
	ASSERT_TRUE(translated.has_value());
	EXPECT_EQ(
		translated->ValueNames,
		(std::vector<FString> { FString(ModelIntermediateValue), FString(ToolLabelsValueName) }))
		<< "no Image:Hull";
	SModelIntermediate decoded;
	FString error;
	const std::optional<std::vector<uint8>> intermediate = ValueOf(*translated, ModelIntermediateValue);
	ASSERT_TRUE(intermediate.has_value() && ReadModelIntermediate(*intermediate, decoded, error)) << error.CStr();
	ASSERT_EQ(decoded.Materials.size(), 3u);
	EXPECT_TRUE(decoded.Materials[0].SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)].IsEmpty())
		<< "no texture in the slot";
	EXPECT_TRUE(decoded.Materials[0].SlotLabels[static_cast<uint32>(EModelMaterialSlot::BaseColor)].IsEmpty())
		<< "no image of the model's own";
}

// A reported input missing because its path names a folder (frt_export.py's Inputs, and the fake's, count a regular file
// only) is missing still while the folder stands: the re-analysis after the export is a hit, not a miss whose export would
// meet the same folder again. (Seen failing with Analyze taking any stat for a created input: the ship stayed LabelsPending.)
TEST_F(BlenderImporterTest, AMissingInputWhosePathIsAFolderIsNoCreatedInput)
{
	WriteShip();
	const std::filesystem::path folder = ContentPath("Текстури/Папка");
	std::error_code ec;
	std::filesystem::create_directories(folder, ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	SetShipExport(false, { folder });
	StartRegistryWithDdc();
	StartService();
	ASSERT_TRUE(Resolve());
	const SRecordReading ship = Read(ShipPath);
	EXPECT_FALSE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending)) << ship.Describe().CStr();
	EXPECT_EQ(ship.Subs.size(), 7u) << ship.Describe().CStr();
	EXPECT_EQ(ShipExports(), 1u);
	EndAll();
}


// R's observation (decision 30): the meta's SubAssets name labels the record has once exported; while its labels wait - a first
// import LabelsPending, or the tool missing (ImporterUnavailable) - there is no sub-entry for them, which says nothing of the
// file, so no "the file has no sub-asset" is reported; once the export gave the labels, an entry naming none of them still is,
// also while the tool is missing as long as the label index has the file (decision 37: an unavailable hit has the labels).
// (Seen failing without bLabelsUnknown in ApplySubAssetOverrides: the pending and the unavailable record each reported four
// "the file has no sub-asset" warnings, one per entry; and with bLabelsUnknown not asking for an empty SubEntries: the
// unavailable hit reported none.)
TEST_F(BlenderImporterTest, AMetasSubAssetsAreNoProblemWhileTheLabelsWaitAndAreOnceTheExportGaveThem)
{
	WriteShip();
	SetShipExport(true);
	WriteMeta(
		ShipRelative, ShipGuid,
		"SubAssets:\n  Remap:\n    \"material:Hull\": { $asset: 5d1e7a3b9c0f42d68e1a2b3c4d5e6f70 }\n"
		"  Renamed:\n    \"material:Sail\": \"material:OldSail\"\n  Overrides:\n    \"image:Hull\": { MaxSize: 64 }\n    \"image:Gone\": { MaxSize: 64 }\n");
	const auto noSubAsset = [this] ()
	{
		uint32 count = 0u;
		for (const SDiagnostic& problem : Read(ShipPath).Problems)
		{
			count += problem.Message.Contains("the file has no sub-asset") ? 1u : 0u;
		}
		return count;
	};
	StartRegistryWithDdc();
	ASSERT_TRUE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << "a first import";
	EXPECT_EQ(noSubAsset(), 0u) << "pending: " << Read(ShipPath).Describe().CStr();

	StartService();
	ASSERT_TRUE(Resolve());
	ASSERT_FALSE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	EXPECT_EQ(noSubAsset(), 1u) << "the labels known, image:Gone names none of them: "
		<< Read(ShipPath).Describe().CStr();
	EndAll();

	Tool.SetMissing();
	CExternalTools::Get().SetToolForTest(&Tool);
	Reanalyze(ShipPath);
	ASSERT_EQ(Read(ShipPath).Status, EImportStatus::ImporterUnavailable);
	ASSERT_FALSE(Read(ShipPath).Subs.empty())
		<< "the premise, the label index's hit: " << Read(ShipPath).Describe().CStr();
	EXPECT_EQ(noSubAsset(), 1u) << "unavailable, the labels known: " << Read(ShipPath).Describe().CStr();

	WriteBytes(ShipRelative, MakeBlend(503u, "saved again while Blender is missing"));
	Reanalyze(ShipPath);
	ASSERT_EQ(Read(ShipPath).Status, EImportStatus::ImporterUnavailable);
	EXPECT_EQ(noSubAsset(), 0u) << "unavailable: " << Read(ShipPath).Describe().CStr();
}


// A folder's Types filter that removes every sub-entry of the ship (only frt.Model included) leaves an unavailable label index
// hit with no sub-entry, as an unavailable miss is; its labels are known all the same (the registry takes AreLabelsUnknown
// before the filter), so the meta's entries are judged as with Blender found: the same "the file has no sub-asset" warnings
// either way. (Seen failing with the labels judged after the filter, as request (h) first did: none with Blender missing.)
TEST_F(BlenderImporterTest, AnUnavailableHitWhoseSubEntriesTheTypesFilterRemovedKeepsItsLabelsKnown)
{
	Tree->WriteProjectRules("FormatVersion: 1\nTypes:\n  Include: [ frt.Model ]\n");
	WriteShip();
	SetShipExport(true);
	WriteMeta(
		ShipRelative, ShipGuid,
		"SubAssets:\n  Overrides:\n    \"image:Sail\": { MaxSize: 64 }\n    \"image:Gone\": { MaxSize: 64 }\n");
	const auto noSubAsset = [this] ()
	{
		uint32 count = 0u;
		for (const SDiagnostic& problem : Read(ShipPath).Problems)
		{
			count += problem.Message.Contains("the file has no sub-asset") ? 1u : 0u;
		}
		return count;
	};
	StartRegistryWithDdc();
	StartService();
	ASSERT_TRUE(Resolve());
	ASSERT_FALSE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << Read(ShipPath).Describe().CStr();
	ASSERT_TRUE(Read(ShipPath).Subs.empty())
		<< "the premise, every sub-entry filtered: " << Read(ShipPath).Describe().CStr();
	const uint32 found = noSubAsset();
	EXPECT_EQ(found, 2u) << "Blender found: " << Read(ShipPath).Describe().CStr();
	EndAll();

	Tool.SetMissing();
	CExternalTools::Get().SetToolForTest(&Tool);
	Reanalyze(ShipPath);
	ASSERT_EQ(Read(ShipPath).Status, EImportStatus::ImporterUnavailable) << Read(ShipPath).Describe().CStr();
	EXPECT_EQ(noSubAsset(), found) << "Blender missing, the label index's hit: " << Read(ShipPath).Describe().CStr();
}


// ---------------- A blocking load of a first import (R's R-6) ----------------


namespace
{
// The types a .blend's records load as: frt.Model's and frt.Mesh's real loaders, test blobs for Texture and Material (their
// loaders want a renderer); 0 and 1 load nothing.
struct SBlendLoadTypes
{
	test::CTestAssetType Texture { test::CTestAssetType::EKind::Blob, "Test.TextureBlob" };
	test::CTestAssetType Material { test::CTestAssetType::EKind::Blob, "Test.MaterialBlob" };
	CAssetTypeRegistry Registry;

	SBlendLoadTypes ()
	{
		for (const FStringView name : { FStringView("Test.Unknown"), FStringView("Test.Raw") })
		{
			SAssetTypeInfo none;
			none.Name = name;
			(void)Registry.Register(none);
		}
		(void)Registry.Register(Texture.GetInfoRef());
		(void)Registry.Register(GetModelAssetType().GetInfo());
		(void)Registry.Register(GetMeshAssetType().GetInfo());
		(void)Registry.Register(Material.GetInfoRef());
	}

	[[nodiscard]] bool IsRegistered () const noexcept
	{
		return Registry.GetCount() == 6u && Registry.Get(EAssetTypeIndex::Texture).Runtime == &Texture
			&& Registry.Get(EAssetTypeIndex::Model).Runtime == &GetModelAssetType()
			&& Registry.Get(EAssetTypeIndex::Mesh).Runtime == &GetMeshAssetType()
			&& Registry.Get(EAssetTypeIndex::Material).Runtime == &Material;
	}
};


class BlenderImporterLoadTest : public BlenderImporterTest
{
protected:
	virtual void TearDown () override
	{
		// The stage's order (M6 decision 50): manager, resolver, service, registry quiesced, catalog, I/O, slots; then the
		// project's.
		if (Manager)
		{
			test::CStreamableTestAccess::Engine(*Manager).UnloadAll();
			test::CStreamableTestAccess::Engine(*Manager).UnregisterPool(GeometryPool);
			Manager.reset();
		}
		Installed.reset();
		Resolver.reset();
		if (Service)
		{
			Service->Quiesce();
			Service.reset();
		}
		// Before the pool's drain, as the stage does (AssetStage's shutdown; CAssetRegistry::Quiesce's contract): the drain
		// destroys every completion unrun, and a scan the registry still had in flight would stay counted for good, so the
		// registry's ShutDown in CModelProjectTest::TearDown would wait for it forever (seen once in M's merge checks).
		if (Registry)
		{
			Registry->Quiesce();
		}
		Catalog.reset();
		if (Dispatcher)
		{
			Dispatcher->DrainForBarrier();
			(void)Dispatcher->DrainCompletions([] (SIoGroupResult&) {});
		}
		if (Pool)
		{
			Pool->CancelAllAndDrain();
		}
		Dispatcher.reset();
		Source.reset();
		if (bTableStarted)
		{
			(void)Table.ShutDown();
		}
		MemoryPool.reset();   // after every payload it backs
		BlenderImporterTest::TearDown();
	}

	// The dev runtime over the project, as the asset stage builds it: the build service with its pending-label resolver (the
	// translate-ready hook), the registry's catalog and a manager whose frt.Model and frt.Mesh are the real loaders.
	::testing::AssertionResult StartRuntime ()
	{
		if (!Types.IsRegistered())
		{
			return ::testing::AssertionFailure() << "the types are not at the .blend records' indices";
		}
		Backend = platform::CreateBlockingIoBackend();
		Source = std::make_unique<CDdcChunkSource>(Ddc.GetRoot());
		Dispatcher = std::make_unique<CIoDispatcher>(*Backend, *Source, *Pool, &Heap);
		SBuildServiceDesc service;
		service.Ddc = &Ddc;
		service.Registry = Registry.get();
		service.Pool = Pool.get();
		service.ChunkSource = Source.get();
		service.Dispatcher = Dispatcher.get();
		service.Heap = &Heap;
		service.StateRoot = ProjectDir();
		service.bWriter = true;
		FString error;
		Service = CreateBuildService(service, &error);
		if (Service == nullptr)
		{
			return ::testing::AssertionFailure() << "no build service: " << error.CStr();
		}
		Resolver.emplace(*Registry, *Service);
		Catalog = std::make_unique<CRegistryCatalog>(*Registry);
		// The TLSF arena the payloads live in (FRT_TEST_MEMORY_POOL's, held by the fixture: the manager outlives the case's body).
		MemoryPool.emplace(64ull * 1024ull * 1024ull);
		MemoryPool->MakeThisPrimaryInstance();
		Table.StartUp();
		bTableStarted = true;
		Installed.emplace(GeometryPool);
		SStreamableDesc desc;
		desc.Catalog = Catalog.get();
		desc.Dispatcher = Dispatcher.get();
		desc.BuildProvider = Service.get();
		desc.AssetTypes = &Types.Registry;
		desc.WorkerPool = Pool.get();
		desc.Heap = &Heap;
		Manager = std::make_unique<CStreamableManager>(desc);
		test::CStreamableTestAccess::Engine(*Manager).RegisterPool(GeometryPool);
		return ::testing::AssertionSuccess();
	}

	SBlendLoadTypes Types;
	std::optional<memory::CMemoryPool> MemoryPool;
	CSlotTable Table { 4096u };
	bool bTableStarted = false;
	test::CRecordingGeometryPool GeometryPool;
	std::optional<CScopedGeometryPool> Installed;
	std::unique_ptr<platform::IIoBackend> Backend;
	std::unique_ptr<CDdcChunkSource> Source;
	std::unique_ptr<CIoDispatcher> Dispatcher;
	std::unique_ptr<CBuildService> Service;
	std::unique_ptr<CRegistryCatalog> Catalog;
	std::unique_ptr<CStreamableManager> Manager;
	uint64 FrameNumber = 0u;

	// Frames of the manager's full Pump (the catalog's and the build service's ticks inside) until Done, at most Seconds.
	bool FramesUntil (const std::function<bool()>& Done, double Seconds)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(Seconds);
		while (!Done())
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			test::CStreamableTestAccess::Engine(*Manager).Pump(SPumpParams { ++FrameNumber, 1000.0 });
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return true;
	}
};
}


// R's R-6 (decision 30's escalation): a blocking LoadNow of a .blend model imported for the first time - LabelsPending, with no
// sub-entry and so no closure yet - escalates its export (MakePlan's EnsureTranslate), the export's commit re-analyzes the
// record inside the same wait (the resolver's translate-ready hook, the wait's registry pump), and the model ends Ready, its
// Finalize finding its mesh's and materials' slots. Through the manager's own wait, with the real frt.Model and frt.Mesh
// loaders. (Seen failing at the merged stage-1 code: "LOAD001 ... finalize failed: its mesh (import 0: this asset, ...) is no
// asset this load holds", the wait having deferred the record's change; and with the restart alone, the wait's finalize set
// still the request's pins: the new mesh and materials never finalized in the wait, and the load did not complete in 60 s.)
TEST_F(BlenderImporterLoadTest, ABlockingLoadOfAFirstImportBlendModelEndsReady)
{
	WriteShip();
	SetShipExport(false);
	StartRegistryWithDdc();
	ASSERT_TRUE(StartRuntime());
	{
		const SRecordReading first = Read(ShipPath);
		ASSERT_TRUE(HasAnyFlags(first.Flags, ERecordFlags::LabelsPending) && first.Subs.empty())
			<< "a first import: " << first.Describe().CStr();
	}
	const SAssetId64 model = IdOf(ShipPath);
	const HAsset slot = test::LoadNowWithin(*Manager, model, 60.0);
	ASSERT_TRUE(slot.IsValid());
	EXPECT_EQ(assets::detail::GetState(slot), EAssetState::Ready) << "the model's load";
	const SRecordReading ship = Read(ShipPath);
	EXPECT_FALSE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending)) << ship.Describe().CStr();
	EXPECT_EQ(ship.Subs.size(), 7u) << ship.Describe().CStr();
	if (assets::detail::GetState(slot) == EAssetState::Ready)
	{
		const auto& payload = *static_cast<const graphics::SRenderModel*>(assets::detail::GetPayload(slot));
		const HAsset mesh = Table.Find(IdOf(FString::Format("{}#mesh:#flat", ShipPath).View()));
		EXPECT_TRUE(mesh.IsValid());
		EXPECT_EQ(payload.Mesh.Handle, mesh) << "its Finalize found its own mesh:#flat";
		EXPECT_EQ(payload.Materials.size(), 3u) << "Hull, Sail and the default";
	}
	EXPECT_EQ(ShipExports(), 1u);
}


namespace
{
constexpr FStringView kPastedPath = "/Project/Кораблі/Дошка.png";

// Longer than the ship takes from its labels to its end.
void HoldThePastedFilesAnalyze (FStringView MountPath)
{
	if (MountPath == kPastedPath)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(800));
	}
}
}


// The scan that brings the ship's labels finds a file pasted beside it with its meta too: as long as that one is analyzed, what
// changed is held back, and the ship must not go on with the parts it had before, none.
TEST_F(BlenderImporterLoadTest, ABlockingLoadOfAFirstImportEndsReadyInTheMiddleOfAScanThatMovesAssets)
{
	constexpr FStringView guid = "7d1b5c2e9f034a68b1c2d3e4f5061728";
	WriteShip();
	SetShipExport(false);
	WriteBytes("Дошка.png", MakeColourPng(90u, 60u, 30u));
	WriteMeta("Дошка.png", guid);
	AnalyzeBatchFiles = 1u;
	StartRegistryWithDdc();
	ASSERT_TRUE(StartRuntime());
	ASSERT_TRUE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << "a first import";
	WriteBytes("Кораблі/Дошка.png", MakeColourPng(90u, 60u, 30u));
	WriteMeta("Кораблі/Дошка.png", guid);
	const SAnalyzeHookScope hook { Registry.get() };
	Registry->SetAnalyzeHookForTest(&HoldThePastedFilesAnalyze);
	const HAsset slot = test::LoadNowWithin(*Manager, IdOf(ShipPath), 60.0);
	ASSERT_TRUE(slot.IsValid());
	EXPECT_EQ(assets::detail::GetState(slot), EAssetState::Ready);
	EXPECT_TRUE(Registry->Live().FindByPath(kPastedPath).has_value());
	EXPECT_EQ(ShipExports(), 1u);
}

// R-6 in deterministic streaming (§8.10; every scripted run streams so, Automation.cpp): the wait finalizes only the loads
// keyed up to the request it waits for, in issue order, so the restart inside the wait keeps the load's own issue order, and
// the mesh and materials it walks to order before it. (Seen failing with the restart under a new request's sequence, as
// RestartInPlace walks: the model and its new dependencies were past the wait's bound, and the load did not complete in 30 s.)
TEST_F(BlenderImporterLoadTest, ADeterministicBlockingLoadOfAFirstImportBlendModelEndsReady)
{
	WriteShip();
	SetShipExport(false);
	StartRegistryWithDdc();
	ASSERT_TRUE(StartRuntime());
	test::CStreamableTestAccess::Engine(*Manager).SetDeterministic(true, 0u);
	ASSERT_TRUE(HasAnyFlags(Read(ShipPath).Flags, ERecordFlags::LabelsPending)) << "a first import";
	const HAsset slot = test::LoadNowWithin(*Manager, IdOf(ShipPath), 30.0);
	ASSERT_TRUE(slot.IsValid());
	EXPECT_EQ(assets::detail::GetState(slot), EAssetState::Ready) << "the model's load";
	if (assets::detail::GetState(slot) == EAssetState::Ready)
	{
		const auto& payload = *static_cast<const graphics::SRenderModel*>(assets::detail::GetPayload(slot));
		EXPECT_EQ(payload.Mesh.Handle, Table.Find(IdOf(FString::Format("{}#mesh:#flat", ShipPath).View())))
			<< "its own mesh:#flat";
		EXPECT_EQ(payload.Materials.size(), 3u);
	}
	EXPECT_EQ(ShipExports(), 1u);
}

// A linked library's edit reloads what is held of the model (decision 28's inputs, through the catalog): the library's record
// changes, its upstream edges note the model and the sub-entries that declare them, whose InputsOf hold the library's stat,
// and the manager reloads them - the Translate exports again, and the mesh, whose bytes moved, swaps in its slot. (Seen
// failing with the library's edge Build|Path|Declared from the record alone, as decision 28 wrote it: nothing was noted, the
// mesh kept its payload past the 30 s bound, and the ship was exported once.)
TEST_F(BlenderImporterLoadTest, ALinkedLibrarysEditReloadsTheHeldModelsMesh)
{
	WriteShip();
	SetShipExport(false);
	StartRegistryWithDdc();
	ASSERT_TRUE(StartRuntime());
	ASSERT_TRUE(Resolve());
	const SAssetId64 model = IdOf(ShipPath);
	CStreamableHandle held = Manager->Request(std::span<const SAssetId64>(&model, 1u), ELoadPriority::High);   // holds its closure
	ASSERT_TRUE(held.WaitUntilComplete(60.0));
	const HAsset slot = held.GetSlot(0u);
	ASSERT_EQ(assets::detail::GetState(slot), EAssetState::Ready);
	const HAsset mesh = Table.Find(IdOf(FString::Format("{}#mesh:#flat", ShipPath).View()));
	ASSERT_TRUE(mesh.IsValid());
	ASSERT_EQ(assets::detail::GetState(mesh), EAssetState::Ready);
	const uint32 meshVersion = assets::detail::GetContentVersion(mesh);
	ASSERT_EQ(ShipExports(), 1u);

	// The library saved with the hull moved: the ship's next export carries it.
	SetShipExport(false, {}, 0.5f);
	WriteBytes(LibRelative, MakeBlend(503u, "the library's blocks, the hull moved"));
	Rescan({ LibPath });
	EXPECT_TRUE(FramesUntil([&] { return assets::detail::GetContentVersion(mesh) > meshVersion; }, 30.0))
		<< "the mesh reloaded";
	EXPECT_EQ(ShipExports(), 2u) << "the library's edit exported the ship again";
	EXPECT_EQ(assets::detail::GetState(slot), EAssetState::Ready);
	EXPECT_EQ(assets::detail::GetState(mesh), EAssetState::Ready);
}
#endif
