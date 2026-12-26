// Every plan of a record (Assets/Pipeline/RecordBuildPlan.h; M9c decision 37), over registry views made from deltas (the
// importers' records, as the store holds them). The build service's MakePlan and the cooker's GetRecordBuilds read it, and
// their own suites (BuildService*, Cook*, TemplateCookTest.Blank*) prove they plan as before. Invariants:
// - a record of an importer with an implementation plans the builds GetImporterBuilds names over the record as Analyze
//   described it (type, asset type, flags and sub-entries from the registry; status Analyzed), whatever its stored status;
// - an importer this build does not implement, or a name no importer has, has no build (bNoBuild), with the text the build
//   service always gave;
// - an ImporterUnavailable record of an importer that runs an external tool has no build for its main asset or any
//   sub-asset (bNoBuild), with IMP010's text (DescribeToolUnavailable over the tool's status) - and, once the tool is
//   available again and until the record is re-analyzed, a text saying so, or that its broken meta blocks that re-analysis
//   (the cross-piece review's unavailable-4; a METAS copy that does not read or parse Ok with its GUID is no last good meta);
//   the same record of an importer without a tool
//   plans as before (the two meanings of ImporterUnavailable stay apart, decision 36);
// - a LabelsPending record of a tool importer without sub-entries is not planned yet (bNotYet) - unless its broken meta blocks
//   its re-analysis, which fails it naming the meta - and with the labels it kept it plans; LabelsPending means nothing to an
//   importer without a tool.
// The status rules are unreachable from Core's importers until M9c's pieces R and M: a test importer of a tool (the fake tool
// importer, its tool named through the translate seam) and the fake tool through CExternalTools' seam make them reachable.
// Seen failing with the IMP010 rule not checking for a tool (the no-tool case answered bNoBuild), with the LabelsPending rule
// checking no sub-entries (the kept-labels case answered bNotYet), and with the IMP010 text taken from the tool's live status
// alone (an available tool's record read "IMP010: "). Dev builds for the seams.
#include <gtest/gtest.h>

#include <vector>

#include "TestCommon.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Tools/FakeExternalTool.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Pipeline/RecordBuildPlan.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Tools/ExternalTools.h"
#include "BuildConfig.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;
using frt::test::FakeToolImporterName;
using frt::test::FakeToolTranslateBuilderName;


namespace
{
constexpr FStringLiteral ShipPath = "/Project/Моделі/Корабель.faketool";

reflect::SRegisterContext MakeRegisterContext ()
{
	reflect::SRegisterContext context;
	context.ModuleName = "Core-Test.RecordBuildPlan";
	for (uint8& byte : context.CodeStamp.Bytes)
	{
		byte = 0x5Cu;
	}
	return context;
}

SRecordUpsert MakeShip (EImportStatus Status, ERecordFlags Flags, bool bWithParts)
{
	SRecordUpsert record = MakeRecord(ShipPath, reflect::core_types::Get().Raw, FakeToolImporterName);
	record.ImportStatus = Status;
	record.Flags = Flags;
	if (bWithParts)
	{
		record.SubEntries.push_back(SSubEntryDecl {
			"part:hull", MakeSubId("part:hull"), reflect::core_types::Get().Raw, ERecordFlags::None, {}
		});
	}
	return record;
}
}


class RecordBuildPlanTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		Store.Commit(MakeMountsDelta());
#if FRT_WITH_DEV_TOOLS
		static const reflect::SRegisterContext context = MakeRegisterContext();
		ASSERT_TRUE(RegisterGameImporter(Importer, context));
		bRegistered = true;
#endif
	}

	virtual void TearDown () override
	{
#if FRT_WITH_DEV_TOOLS
		if (bRegistered)
		{
			(void)UnregisterGameImporter(Importer);
		}
		SetTranslateRowForTest(FStringView(), FStringView(), SBuilderKeyVersion {});
		CExternalTools::Get().ResetForTest();
#endif
	}

	// The ship's record committed as Record says; its record id and data.
	void CommitShip (SRecordUpsert Record)
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(MakeFile(ShipPath));
		delta.RecordUpserts.push_back(std::move(Record));
		Store.Commit(std::move(delta));
		Ship = FindRecord(Store.Live(), ShipPath);
		ASSERT_TRUE(Ship.IsValid());
		ASSERT_TRUE(Store.Live().GetRecord(Ship, ShipData));
	}

	// The fake tool importer's records run "FakeTool" (its translate seam), which the fake stands for.
	void GiveTheImporterATool ()
	{
#if FRT_WITH_DEV_TOOLS
		SetTranslateRowForTest(FakeToolImporterName, FakeToolTranslateBuilderName, SBuilderKeyVersion {}, "FakeTool");
		CExternalTools::Get().SetToolForTest(&Tool);
#endif
	}

	CRegistryStore Store;
	test::CFakeToolImporter Importer;
	test::CFakeExternalTool Tool;
	bool bRegistered = false;
	SRecordId Ship;
	SAssetData ShipData;
};


TEST_F(RecordBuildPlanTest, ARecordPlansTheBuildsItsImporterNamesOverItselfAsAnalyzeDescribedIt)
{
	SRegistryDelta delta;
	delta.FileUpserts.push_back(MakeFile("/Project/Models/Rock.gltf"));
	SRecordUpsert model = MakeRecord("/Project/Models/Rock.gltf", reflect::core_types::Get().Model, "Model.Gltf");
	model.SubEntries.push_back(SSubEntryDecl {
		"mesh:#flat", MakeSubId("mesh:#flat"), reflect::core_types::Get().Mesh, ERecordFlags::None, {}
	});
	model.SubEntries.push_back(SSubEntryDecl {
		"material:Stone", MakeSubId("material:Stone"), reflect::core_types::Get().Material, ERecordFlags::None, {}
	});
	model.SubEntries.push_back(SSubEntryDecl {
		"material:Unused", MakeSubId("material:Unused"), reflect::core_types::Get().Material, ERecordFlags::NoBuild, {}
	});
	delta.RecordUpserts.push_back(std::move(model));
	Store.Commit(std::move(delta));
	const CRegistryView& view = Store.Live();
	const SRecordId rock = FindRecord(view, "/Project/Models/Rock.gltf");
	SAssetData data;
	ASSERT_TRUE(view.GetRecord(rock, data));

	SRecordBuildPlan plan;
	ASSERT_TRUE(GetRecordBuildPlan(view, rock, data, plan)) << plan.Failure.CStr();
	EXPECT_EQ(plan.Importer, FindImporter("Model.Gltf"));
	EXPECT_EQ(plan.Analysis.Status, EImportStatus::Analyzed);
	EXPECT_EQ(plan.Analysis.Type, reflect::core_types::Get().Model);
	ASSERT_EQ(plan.Analysis.SubEntries.size(), 3u);
	EXPECT_EQ(plan.Analysis.SubEntries[0].Label, "mesh:#flat");
	EXPECT_EQ(plan.Analysis.SubEntries[2].Flags, ERecordFlags::NoBuild);
	std::vector<SBuildRequest> expected;
	GetImporterBuilds(*FindImporter("Model.Gltf"), plan.Analysis, expected);
	ASSERT_EQ(plan.Builds.size(), expected.size());
	ASSERT_EQ(plan.Builds.size(), 3u) << "the model, its mesh and the material that has a build";
	for (size_t i = 0u; i < expected.size(); ++i)
	{
		EXPECT_EQ(plan.Builds[i].Builder, expected[i].Builder) << i;
		EXPECT_EQ(plan.Builds[i].SubId, expected[i].SubId) << i;
	}
	EXPECT_TRUE(plan.Failure.IsEmpty());
	EXPECT_FALSE(plan.bNoBuild || plan.bNotYet);

	// The plan rebuilds Analyze's description with the status Analyzed, whatever the record's stored one.
	SRegistryDelta again;
	SRecordUpsert failed = MakeRecord("/Project/Models/Rock.gltf", reflect::core_types::Get().Model, "Model.Gltf");
	failed.ImportStatus = EImportStatus::AnalyzeFailed;
	again.RecordUpserts.push_back(std::move(failed));
	Store.Commit(std::move(again));
	ASSERT_TRUE(Store.Live().GetRecord(FindRecord(Store.Live(), "/Project/Models/Rock.gltf"), data));
	ASSERT_TRUE(GetRecordBuildPlan(Store.Live(), FindRecord(Store.Live(), "/Project/Models/Rock.gltf"), data, plan));
	EXPECT_EQ(plan.Analysis.Status, EImportStatus::Analyzed);
	EXPECT_EQ(plan.Builds.size(), 1u) << "the model alone: its record has no sub-entries now";
}

TEST_F(RecordBuildPlanTest, AnImporterThisBuildDoesNotImplementHasNoBuild)
{
	// A name no importer has, and every Core row without an implementation in this build (Texture.Psd, Texture.Krita and
	// Model.Blender until M9c's pieces X and M implement them; none after, which the unknown name still covers).
	std::vector<FStringView> importers { FStringView("Test.NoSuchImporter") };
	for (const SImporterDesc& row : GetImporters())
	{
		if (FindImporterImplementation(row) == nullptr)
		{
			importers.emplace_back(row.Name);
		}
	}
	for (const FStringView importer : importers)
	{
		SCOPED_TRACE(FString(importer).CStr());
		SRegistryDelta delta;
		delta.FileUpserts.push_back(MakeFile("/Project/Textures/Rock.psd"));
		SRecordUpsert record = MakeRecord("/Project/Textures/Rock.psd", reflect::core_types::Get().Texture, importer);
		record.ImportStatus = EImportStatus::ImporterUnavailable;
		delta.RecordUpserts.push_back(std::move(record));
		Store.Commit(std::move(delta));
		const SRecordId rock = FindRecord(Store.Live(), "/Project/Textures/Rock.psd");
		SAssetData data;
		ASSERT_TRUE(Store.Live().GetRecord(rock, data));
		SRecordBuildPlan plan;
		EXPECT_FALSE(GetRecordBuildPlan(Store.Live(), rock, data, plan));
		EXPECT_TRUE(plan.bNoBuild);
		EXPECT_FALSE(plan.bNotYet);
		EXPECT_EQ(plan.Importer, nullptr);
		EXPECT_TRUE(plan.Builds.empty());
		EXPECT_EQ(
			plan.Failure,
			FString::Format("its importer '{}' is not available in this build, so it is never built", importer));
	}
}

TEST_F(RecordBuildPlanTest, AnUnavailableToolsRecordHasNoBuildWithImp010)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the translate and tool seams are dev tools";
#else
	GiveTheImporterATool();
	Tool.SetMissing("FakeTool not found at C:/Nowhere/FakeTool.exe ([Tools] FakeToolExe)");
	CommitShip(MakeShip(EImportStatus::ImporterUnavailable, ERecordFlags::None, true));
	const FString expected = FString::Format(
		"{}: {}", FormatDiagnosticCode(Imp010), DescribeToolUnavailable(CExternalTools::Get().GetStatus("FakeTool")));
	EXPECT_EQ(expected, "IMP010: FakeTool not found at C:/Nowhere/FakeTool.exe ([Tools] FakeToolExe)");

	// The main asset, and a sub-asset through its owner, as MakePlan plans each.
	const CRegistryView& view = Store.Live();
	const std::optional<SRecordId> part = view.FindByPath(FString::Format("{}#part:hull", ShipPath).View());
	ASSERT_TRUE(part.has_value());
	for (const SRecordId asked : { Ship, *part })
	{
		const SRecordId owner = view.GetOwner(asked);
		EXPECT_EQ(owner, Ship);
		SAssetData data;
		ASSERT_TRUE(view.GetRecord(owner, data));
		SRecordBuildPlan plan;
		EXPECT_FALSE(GetRecordBuildPlan(view, owner, data, plan));
		EXPECT_TRUE(plan.bNoBuild);
		EXPECT_FALSE(plan.bNotYet);
		EXPECT_EQ(plan.Failure, expected);
		EXPECT_EQ(plan.Importer, &Importer.GetInfo()) << "the importer is known: its tool is what is missing";
		EXPECT_TRUE(plan.Builds.empty());
	}

	// The tool available again (a Reconfigure, a later start) while the record still says unavailable: its re-analysis is on
	// its way (decision 38), and until it commits the plan has no build - with a reason, never an empty one.
	Tool.SetFound();
	CExternalTools::Get().Reconfigure(SToolSettings {});
	ASSERT_TRUE(CExternalTools::Get().GetStatus("FakeTool").bAvailable);
	SRecordBuildPlan waiting;
	EXPECT_FALSE(GetRecordBuildPlan(view, Ship, ShipData, waiting));
	EXPECT_TRUE(waiting.bNoBuild);
	EXPECT_EQ(
		waiting.Failure,
		"IMP010: analyzed while FakeTool was unavailable; FakeTool is available now, and the record waits for its "
		"re-analysis");

	// The same record of the importer without a tool: the build meaning is not this one, and it plans as before.
	SetTranslateRowForTest(FStringView(), FStringView(), SBuilderKeyVersion {});
	SRecordBuildPlan plan;
	EXPECT_TRUE(GetRecordBuildPlan(Store.Live(), Ship, ShipData, plan)) << plan.Failure.CStr();
	EXPECT_FALSE(plan.bNoBuild);
	EXPECT_EQ(plan.Analysis.SubEntries.size(), 1u);
#endif
}

// The cross-piece review's unavailable-4: an ImporterUnavailable record whose tool is available again waits for a
// re-analysis that a broken meta with no last good copy never lets happen (the registry's conversion blocks the file's
// import until the meta is fixed, §4.6) - so the plan's text names the meta, not the re-analysis; with a last good copy (the
// view's METAS copy from this file's meta) the re-analysis takes its values, and the text says it waits for it. Seen failing
// at 290572ee: the blocked record's text promised its re-analysis.
TEST_F(RecordBuildPlanTest, AnUnavailableRecordWhoseBrokenMetaBlocksItsReAnalysisNamesTheMeta)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the translate and tool seams are dev tools";
#else
	GiveTheImporterATool();
	const SGuid guid = SGuid::Parse("6c2e4a8b1d3f4e5a9b7c0d1e2f3a4b5c").value_or(SGuid {});
	SRegistryDelta delta;
	SFileUpsert file = MakeFile(ShipPath);
	file.Meta = SFileMetaState { EMetaState::Broken, 0x5EEDull };
	delta.FileUpserts.push_back(std::move(file));
	SRecordUpsert record = MakeShip(EImportStatus::ImporterUnavailable, ERecordFlags::None, true);
	record.Guid = guid;
	delta.RecordUpserts.push_back(std::move(record));
	Store.Commit(std::move(delta));
	Ship = FindRecord(Store.Live(), ShipPath);
	ASSERT_TRUE(Ship.IsValid());
	ASSERT_TRUE(Store.Live().GetRecord(Ship, ShipData));
	ASSERT_EQ(FindStoredFile(Store.Live(), ShipPath)->MetaState, EMetaState::Broken);
	ASSERT_TRUE(HasMetaGivenGuid(*FindStoredFile(Store.Live(), ShipPath), ShipPath))
		<< "the premise: a GUID its meta gave it";

	// The tool missing: its own reason, whatever the meta.
	Tool.SetMissing("FakeTool not found at C:/Nowhere/FakeTool.exe ([Tools] FakeToolExe)");
	CExternalTools::Get().Reconfigure(SToolSettings {});
	SRecordBuildPlan plan;
	EXPECT_FALSE(GetRecordBuildPlan(Store.Live(), Ship, ShipData, plan));
	EXPECT_EQ(plan.Failure, "IMP010: FakeTool not found at C:/Nowhere/FakeTool.exe ([Tools] FakeToolExe)");

	// Available again, no last good copy: the meta blocks it.
	Tool.SetFound();
	CExternalTools::Get().Reconfigure(SToolSettings {});
	ASSERT_TRUE(CExternalTools::Get().GetStatus("FakeTool").bAvailable);
	EXPECT_FALSE(GetRecordBuildPlan(Store.Live(), Ship, ShipData, plan));
	EXPECT_TRUE(plan.bNoBuild);
	EXPECT_EQ(
		plan.Failure,
		FString::Format(
			"IMP010: analyzed while FakeTool was unavailable; FakeTool is available now, but its meta {}.meta is "
			"broken and has no last good copy, which blocks its re-analysis until the meta is fixed",
			ShipPath));

	// A last good copy of this file's meta: the re-analysis takes its values, so the record waits for it.
	SRegistryDelta copy;
	const FStringView text = "FormatVersion: 1\nGuid: 6c2e4a8b1d3f4e5a9b7c0d1e2f3a4b5c\n";
	copy.MetaCopies.push_back(SMetaCopy {
		guid, HashMetaBytes(text), std::vector<uint8>(text.AsBytes().begin(), text.AsBytes().end()), FString(ShipPath)
	});
	Store.Commit(std::move(copy));
	ASSERT_TRUE(Store.Live().FindMetaCopy(guid).has_value());
	Ship = FindRecord(Store.Live(), ShipPath);   // the commit made a new view
	ASSERT_TRUE(Store.Live().GetRecord(Ship, ShipData));
	EXPECT_FALSE(GetRecordBuildPlan(Store.Live(), Ship, ShipData, plan));
	EXPECT_EQ(
		plan.Failure,
		"IMP010: analyzed while FakeTool was unavailable; FakeTool is available now, and the record waits for its re-analysis");
#endif
}

// The XF3 review's plan lens 2: a METAS copy is a last good meta only when it reads and parses Ok with the record's GUID, as the
// conversion's ReadLastGoodMeta takes it - a copy of another GUID's meta (an Ok parse), or one whose bytes do not parse, leaves
// the import blocked, so the IMP010 text still names the broken meta instead of promising a re-analysis the conversion never
// runs. Seen failing at 9e40e7e6 (any copy of the GUID from this file counted): "the record waits for its re-analysis" twice.
TEST_F(RecordBuildPlanTest, AMetaCopyThatIsNoLastGoodMetaStillNamesTheBrokenMeta)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the translate and tool seams are dev tools";
#else
	GiveTheImporterATool();
	const SGuid guid = SGuid::Parse("6c2e4a8b1d3f4e5a9b7c0d1e2f3a4b5c").value_or(SGuid {});
	SRegistryDelta delta;
	SFileUpsert file = MakeFile(ShipPath);
	file.Meta = SFileMetaState { EMetaState::Broken, 0x5EEDull };
	delta.FileUpserts.push_back(std::move(file));
	SRecordUpsert record = MakeShip(EImportStatus::ImporterUnavailable, ERecordFlags::None, true);
	record.Guid = guid;
	delta.RecordUpserts.push_back(std::move(record));
	Store.Commit(std::move(delta));
	ASSERT_TRUE(CExternalTools::Get().GetStatus("FakeTool").bAvailable);
	const FString blocked = FString::Format(
		"IMP010: analyzed while FakeTool was unavailable; FakeTool is available now, but its meta {}.meta is "
		"broken and has no last good copy, which blocks its re-analysis until the meta is fixed",
		ShipPath);

	for (const FStringView text : {
		FStringView("FormatVersion: 1\nGuid: 0f1e2d3c4b5a69788796a5b4c3d2e1f0\n"),
		FStringView("FormatVersion: 1\nGuid: 6c2e4a8b1d3f4e5a9b7c0d1e2f3a4b5c\nSettings: [ unclosed\n")
	})
	{
		SRegistryDelta copy;
		copy.MetaCopies.push_back(SMetaCopy {
			guid, HashMetaBytes(text), std::vector<uint8>(text.AsBytes().begin(), text.AsBytes().end()),
			FString(ShipPath)
		});
		Store.Commit(std::move(copy));
		ASSERT_TRUE(Store.Live().FindMetaCopy(guid).has_value());
		Ship = FindRecord(Store.Live(), ShipPath);
		ASSERT_TRUE(Store.Live().GetRecord(Ship, ShipData));
		SRecordBuildPlan plan;
		EXPECT_FALSE(GetRecordBuildPlan(Store.Live(), Ship, ShipData, plan));
		EXPECT_EQ(plan.Failure, blocked) << "a copy that is no last good meta: " << FString(text).CStr();
	}
#endif
}

// The XF3 review's Codex 2: a LabelsPending record without sub-entries whose broken meta (a GUID it gave, no last good copy)
// blocks its import waits for a re-analysis after its export that the conversion never runs (§4.6), so its plan fails at once
// naming the meta - neither bNotYet (a wait for good) nor bNoBuild. Seen failing at 9e40e7e6: bNotYet, "its labels are pending:
// ... waits for its FakeTool export".
TEST_F(RecordBuildPlanTest, ALabelsPendingRecordWhoseBrokenMetaBlocksItsReAnalysisFailsNamingTheMeta)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the translate and tool seams are dev tools";
#else
	GiveTheImporterATool();
	SRegistryDelta delta;
	SFileUpsert file = MakeFile(ShipPath);
	file.Meta = SFileMetaState { EMetaState::Broken, 0x5EEDull };
	delta.FileUpserts.push_back(std::move(file));
	SRecordUpsert record = MakeShip(EImportStatus::Analyzed, ERecordFlags::LabelsPending, false);
	record.Guid = SGuid::Parse("6c2e4a8b1d3f4e5a9b7c0d1e2f3a4b5c").value_or(SGuid {});
	delta.RecordUpserts.push_back(std::move(record));
	Store.Commit(std::move(delta));
	Ship = FindRecord(Store.Live(), ShipPath);
	ASSERT_TRUE(Store.Live().GetRecord(Ship, ShipData));
	ASSERT_TRUE(HasMetaGivenGuid(*FindStoredFile(Store.Live(), ShipPath), ShipPath))
		<< "the premise: a GUID its meta gave it";
	SRecordBuildPlan plan;
	EXPECT_FALSE(GetRecordBuildPlan(Store.Live(), Ship, ShipData, plan));
	EXPECT_FALSE(plan.bNotYet) << "no wait for good";
	EXPECT_FALSE(plan.bNoBuild);
	EXPECT_EQ(
		plan.Failure,
		FString::Format(
			"its labels are pending, but its meta {}.meta is broken and has no last good copy, which blocks its "
			"re-analysis until the meta is fixed",
			ShipPath));

	// A last good copy of this file's meta: the re-analysis takes its values, so the record waits for its export as any.
	SRegistryDelta copy;
	const FStringView text = "FormatVersion: 1\nGuid: 6c2e4a8b1d3f4e5a9b7c0d1e2f3a4b5c\n";
	copy.MetaCopies.push_back(SMetaCopy {
		ShipData.Id.Guid, HashMetaBytes(text), std::vector<uint8>(text.AsBytes().begin(), text.AsBytes().end()),
		FString(ShipPath)
	});
	Store.Commit(std::move(copy));
	Ship = FindRecord(Store.Live(), ShipPath);
	ASSERT_TRUE(Store.Live().GetRecord(Ship, ShipData));
	EXPECT_FALSE(GetRecordBuildPlan(Store.Live(), Ship, ShipData, plan));
	EXPECT_TRUE(plan.bNotYet) << plan.Failure.CStr();
#endif
}

TEST_F(RecordBuildPlanTest, ALabelsPendingRecordWithoutSubEntriesIsNotPlannedYet)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the translate and tool seams are dev tools";
#else
	GiveTheImporterATool();
	CommitShip(MakeShip(EImportStatus::Analyzed, ERecordFlags::LabelsPending, false));
	ASSERT_TRUE(HasAnyFlags(ShipData.Flags, ERecordFlags::LabelsPending)) << "the store keeps the flag";
	SRecordBuildPlan plan;
	EXPECT_FALSE(GetRecordBuildPlan(Store.Live(), Ship, ShipData, plan));
	EXPECT_TRUE(plan.bNotYet);
	EXPECT_FALSE(plan.bNoBuild);
	EXPECT_TRUE(plan.Failure.Contains("its labels are pending")) << plan.Failure.CStr();
	EXPECT_TRUE(plan.Failure.Contains(ShipPath)) << plan.Failure.CStr();

	// With the labels it kept, the record plans: the wait is a first import's alone.
	CommitShip(MakeShip(EImportStatus::Analyzed, ERecordFlags::LabelsPending, true));
	EXPECT_TRUE(GetRecordBuildPlan(Store.Live(), Ship, ShipData, plan)) << plan.Failure.CStr();
	EXPECT_EQ(plan.Analysis.SubEntries.size(), 1u);

	// Without a tool, the flag decides nothing.
	CommitShip(MakeShip(EImportStatus::Analyzed, ERecordFlags::LabelsPending, false));
	SetTranslateRowForTest(FStringView(), FStringView(), SBuilderKeyVersion {});
	EXPECT_TRUE(GetRecordBuildPlan(Store.Live(), Ship, ShipData, plan)) << plan.Failure.CStr();
	EXPECT_FALSE(plan.bNotYet);
#endif
}
