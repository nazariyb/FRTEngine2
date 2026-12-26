// The builder registry and the importer table's game importers (Assets/Pipeline/BuilderRegistry.h, ImporterTable.h; M6
// decisions 2, 15, 55; piece C6). Invariants: every Core builder registered at run time has a BuilderVersions.inl row
// whose globs match at least one file of the engine (the sources the source guard and the pipeline lint see); a Core
// builder without a row, a malformed builder and a taken name are refused; Core-TestGame's builder and importer (ABI 9's
// registrar members) register with no refusal - the builder keyed by the module's CodeStamp, the importer claiming its
// extension and found by name - and both are gone after the module's release barrier (RunModuleRelease with the DLL's
// image, through the core release listener), while a barrier with an empty image releases nothing; the targets table
// answers by name and gives each facet only its part of the target. Every Core importer names its own builds (M7 decision
// 21), and one that names none has none.
#include <gtest/gtest.h>

#include <filesystem>
#include <system_error>
#include <vector>

#include "TestCommon.h"
#include "Assets/Builders/TestBuilders.h"
#include "TestGame/TestGame.h"

#include "Assets/AssetTypes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Targets.h"
#include "BuildConfig.h"
#include "EnginePaths.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "Jobs/WorkerPool.h"
#include "Platform/ModuleRelease.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


namespace
{
// Whether Path matches Glob: '*' within a path segment, '**' across segments, as Premake/tools.lua reads a row's globs.
bool MatchesGlob (FStringView Glob, FStringView Path)
{
	if (Glob.IsEmpty())
	{
		return Path.IsEmpty();
	}
	if (Glob.StartsWith("**"))
	{
		for (uint32 i = 0u; i <= Path.Len(); ++i)
		{
			if (MatchesGlob(Glob.RightChop(2u), Path.RightChop(i)))
			{
				return true;
			}
		}
		return false;
	}
	if (Glob[0] == '*')
	{
		for (uint32 i = 0u; i <= Path.Len(); ++i)
		{
			if (MatchesGlob(Glob.RightChop(1u), Path.RightChop(i)))
			{
				return true;
			}
			if (i < Path.Len() && Path[i] == '/')
			{
				break;
			}
		}
		return false;
	}
	return !Path.IsEmpty() && Path[0] == Glob[0] && MatchesGlob(Glob.RightChop(1u), Path.RightChop(1u));
}

// The files of the engine checkout one glob names, as engine-relative paths with '/'.
std::vector<FString> MatchGlob (const std::filesystem::path& EngineDir, FStringView Glob)
{
	// Only the fixed directory before the first wildcard is walked.
	const uint32 wildcard = Glob.Find('*');
	const FStringView fixed = wildcard == FStringView::NotFound ? Glob : Glob.Left(wildcard);
	const uint32 slash = fixed.FindLast('/');
	const std::filesystem::path root =
		slash == FStringView::NotFound ? EngineDir : EngineDir / Glob.Left(slash).ToPath();
	std::vector<FString> matches;
	std::error_code ec;
	for (std::filesystem::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
	{
		if (!it->is_regular_file(ec))
		{
			continue;
		}
		FString relative = FString::FromPath(std::filesystem::relative(it->path(), EngineDir, ec));
		relative.ReplaceCharInline('\\', '/');
		if (MatchesGlob(Glob, relative))
		{
			matches.push_back(std::move(relative));
		}
	}
	return matches;
}

// A register context of a test's own: no module image, the stamp a test chooses.
reflect::SRegisterContext MakeTestContext (uint8 Stamp)
{
	reflect::SRegisterContext context;
	context.ModuleName = "Core-Test";
	for (uint8& byte : context.CodeStamp.Bytes)
	{
		byte = Stamp;
	}
	return context;
}
}


TEST(BuilderRegistryTest, EveryCoreBuilderRegisteredAtRunTimeHasARowWhoseGlobsMatchAFile)
{
	const std::filesystem::path engineDir = paths::GetEngineDir();
	uint32 coreBuilders = 0u;
	CBuilderRegistry::Get().ForEach([&] (const SRegisteredBuilder& Entry)
	{
		if (Entry.Origin != EBuilderOrigin::Core)
		{
			return;
		}
		++coreBuilders;
		const FStringView name = Entry.Builder->GetInfo().Name;
		const SBuilderInfo* const row = FindBuilder(name);
		ASSERT_NE(row, nullptr) << name.ToStdString() << " has no row in Assets/BuilderVersions.inl";
		EXPECT_EQ(row->Version, Entry.Builder->GetInfo().Version) << name.ToStdString();
		FStringView globs = row->Globs;
		uint32 globCount = 0u;
		while (!globs.IsEmpty())
		{
			const FStringView glob = globs.ConsumeToken(';').TrimStartAndEnd();
			if (glob.IsEmpty())
			{
				continue;
			}
			++globCount;
			EXPECT_FALSE(MatchGlob(engineDir, glob).empty())
				<< name.ToStdString() << "'s glob " << glob.ToStdString() << " matches no file of "
				<< FString::FromPath(engineDir).CStr();
		}
		EXPECT_GT(globCount, 0u) << name.ToStdString();
	});
#if FRT_WITH_DEV_TOOLS
	EXPECT_GE(coreBuilders, 1u) << "Raw at least";
#else
	EXPECT_EQ(coreBuilders, 0u) << "Release registers no builder";
#endif
}

TEST(BuilderRegistryTest, ACoreBuilderWithoutARowAMalformedBuilderAndATakenNameAreRefused)
{
	CBuilderRegistry registry;   // a registry of its own: Get()'s holds Core's builders
	EXPECT_FALSE(registry.RegisterCore(test::GCountingTestBuilder)) << "Test.Counting has no BuilderVersions.inl row";
	EXPECT_EQ(registry.GetCount(), 0u);

	const reflect::SRegisterContext context = MakeTestContext(1u);
	const uint64 revision = registry.GetRevision();
	ASSERT_TRUE(registry.RegisterModule(test::GCountingTestBuilder, context));
	EXPECT_NE(registry.GetRevision(), revision);
	EXPECT_TRUE(registry.RegisterModule(test::GRhiTestBuilder, context));
	EXPECT_EQ(registry.GetCount(), 2u);
	const std::optional<SRegisteredBuilder> found = registry.Find("Test.Counting");
	ASSERT_TRUE(found.has_value());
	EXPECT_EQ(found->Builder, &test::GCountingTestBuilder);
	EXPECT_EQ(found->Origin, EBuilderOrigin::Module);
	EXPECT_EQ(found->CodeStamp, context.CodeStamp);
	EXPECT_EQ(found->ModuleName, FString("Core-Test"));

	// Another module may not take a name: the first registration keeps it.
	reflect::SRegisterContext other = MakeTestContext(2u);
	other.ModuleName = "Another";
	EXPECT_FALSE(registry.RegisterModule(test::GCountingTestBuilder, other));
	EXPECT_EQ(registry.Find("Test.Counting")->CodeStamp, context.CodeStamp);

	// A builder whose info cannot key a step.
	class CNamelessBuilder final : public test::CTestBuilderBase
	{
	public:
		CNamelessBuilder ()
			: CTestBuilderBase(SAssetBuilderInfo {})
		{}
		virtual EBuildResult Build (IBuildContext&, const SResolvedSettings&, SBuildOutputs&) const override
		{
			return EBuildResult::Failed;
		}
	};
	const CNamelessBuilder nameless;
	EXPECT_FALSE(registry.RegisterModule(nameless, context));
	EXPECT_EQ(registry.GetCount(), 2u);

	EXPECT_TRUE(registry.Unregister(test::GCountingTestBuilder));
	EXPECT_FALSE(registry.Unregister(test::GCountingTestBuilder));
	EXPECT_FALSE(registry.Find("Test.Counting").has_value());
	EXPECT_TRUE(registry.Find("Test.Rhi").has_value());
}


// M7 decision 21: every Core importer names its own builds - its implementation's GetBuilds, what GetImporterBuilds hands
// on, with no routing of Core rows left there - and an importer that names none has none: Core's Texture, Model.Gltf and
// Input.Legacy until their milestones, Material.Legacy since M7's piece C7d (decision 15: Analyze only), a document no
// asset type took, and a game importer, as before.
namespace
{
class CNoBuildsImporter final : public IAssetImporter
{
public:
	CNoBuildsImporter ()
	{
		Desc.Name = "Test.NoBuildsImporter";
		Desc.Extensions = Extensions;
		Desc.AnalyzeVersion = SGuid::Parse("5b1c9d4e7f604a2b8c3d4e5f60718294").value_or(SGuid {});
		Desc.MainType = EAssetTypeIndex::Raw;
		Desc.bAvailable = true;
	}

	virtual const SImporterDesc& GetInfo () const noexcept override { return Desc; }

	virtual bool Analyze (const SAnalyzeInput&, const SResolvedSettings&, SAnalyzeResult&) const override
	{
		return true;
	}

private:
	static constexpr FStringLiteral Extensions[] = { ".nobuilds" };
	SImporterDesc Desc {};
};
}


TEST(BuilderRegistryTest, EachCoreImporterNamesItsOwnBuildsAndOneThatNamesNoneHasNone)
{
	struct SCase
	{
		FStringLiteral Importer;
		EAssetTypeIndex AssetType;
		FStringLiteral Builder;   // empty: no build
	};
	constexpr SCase Cases[] = {
		{ "Raw", EAssetTypeIndex::Raw, "Raw" },
		{ "Document", EAssetTypeIndex::DataAsset, "DataAsset" },
		{ "Document", EAssetTypeIndex::DataTable, "DataTable" },
		{ "Document", EAssetTypeIndex::Material, "Material" },
		{ "Document", EAssetTypeIndex::Unknown, "" },
		{ "DataTable.Csv", EAssetTypeIndex::DataTable, "DataTable" },
		{ "Material.Legacy", EAssetTypeIndex::Material, "" },
		{ "Texture", EAssetTypeIndex::Texture, "Texture" },
		{ "Model.Gltf", EAssetTypeIndex::Model, "Model" },   // M9a piece K9b: the record's own build (its sub-assets' need sub-entries)
		{ "Input.Legacy", EAssetTypeIndex::InputActionMap, "" },
	};
	for (const SCase& c : Cases)
	{
		SCOPED_TRACE(
			FString::Format("{} for {}", FStringView(c.Importer), CAssetTypeRegistry::Get().Get(c.AssetType).Name)
				.CStr());
		const SImporterDesc* const desc = FindImporter(c.Importer);
		ASSERT_NE(desc, nullptr);
		const IAssetImporter* const implementation = FindAssetImporter(*desc);
		ASSERT_NE(implementation, nullptr);
		SAnalyzeResult analysis;
		analysis.AssetType = c.AssetType;
		std::vector<SBuildRequest> own;
		implementation->GetBuilds(analysis, own);
		std::vector<SBuildRequest> builds;
		GetImporterBuilds(*desc, analysis, builds);
		if (FStringView(c.Builder).IsEmpty())
		{
			EXPECT_TRUE(own.empty());
			EXPECT_TRUE(builds.empty());
			continue;
		}
		ASSERT_EQ(own.size(), 1u) << "the importer names it itself";
		EXPECT_EQ(own[0].Builder, FStringView(c.Builder));
		EXPECT_EQ(own[0].SubId, 0u);
		ASSERT_EQ(builds.size(), 1u);
		EXPECT_EQ(builds[0].Builder, own[0].Builder);
	}

	const CNoBuildsImporter importer;
	reflect::SRegisterContext context;
	context.ModuleName = "Core-Test";
	for (uint8& byte : context.CodeStamp.Bytes)
	{
		byte = 0x6Bu;
	}
	ASSERT_TRUE(RegisterGameImporter(importer, context));
	std::vector<SBuildRequest> builds;
	GetImporterBuilds(importer.GetInfo(), SAnalyzeResult {}, builds);
	EXPECT_TRUE(builds.empty()) << "a game importer that names none has none";
	EXPECT_TRUE(UnregisterGameImporter(importer));
}

TEST(BuilderRegistryTest, TheTargetsAnswerByNameAndGiveEachFacetOnlyItsPart)
{
	ASSERT_EQ(GetTargets().size(), 2u);
	EXPECT_EQ(FindTarget("Win64-D3D12"), std::optional<ETarget>(ETarget::Win64_D3D12));
	EXPECT_EQ(FindTarget("Win64-Headless"), std::optional<ETarget>(ETarget::Win64_Headless));
	EXPECT_FALSE(FindTarget("win64-d3d12").has_value()) << "names are matched byte for byte";
	EXPECT_FALSE(FindTarget("").has_value());
	EXPECT_EQ(FStringView(GetTargetDesc(ETarget::Win64_Headless).Rhi), FStringView("None"));
#if defined(FRT_HEADLESS)
	EXPECT_EQ(GetCurrentTarget(), ETarget::Win64_Headless);
#else
	EXPECT_EQ(GetCurrentTarget(), ETarget::Win64_D3D12);
#endif

	const STargetView none = MakeTargetView(ETarget::Win64_D3D12, ETargetFacet::None);
	EXPECT_TRUE(none.Rhi.IsEmpty());
	EXPECT_TRUE(none.Name.IsEmpty());
	const STargetView rhi = MakeTargetView(ETarget::Win64_D3D12, ETargetFacet::Rhi);
	EXPECT_EQ(rhi.Rhi, FStringView("D3D12"));
	EXPECT_TRUE(rhi.Name.IsEmpty());
	const STargetView platform = MakeTargetView(ETarget::Win64_Headless, ETargetFacet::Platform);
	EXPECT_EQ(platform.Rhi, FStringView("None"));
	EXPECT_EQ(platform.Name, FStringView("Win64-Headless"));
}

#if FRT_MONOLITHIC

TEST(BuilderRegistryTest, AGameBuilderAndImporterRegisterAndGoWithTheirModule)
{
	GTEST_SKIP()
		<< "Release is monolithic: Core-TestGame, Core-TestGameStale and the frozen templates' DLLs exist in Debug and "
			"Development only, so the tests that load them run there";
}

#else

TEST(BuilderRegistryTest, AGameBuilderAndImporterRegisterAndGoWithTheirModule)
{
	const std::filesystem::path module =
		test_game::GetModuleFile(test_game::GetTestBinariesDir(), test_game::ModuleName);
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::is_regular_file(module, ec))
		<< FString::FromPath(module).CStr()
		<< " is missing: it is built with Core-Test (Premake/Projects/core-test.lua)";
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	const CCoreModuleReleaseListener core;
	CGameModule game(&pool);
	game.SetQuiet(true);
	const uint32 importersBefore = GetGameImporterCount();
	ASSERT_FALSE(CBuilderRegistry::Get().Find(test_game::BlobBuilderName).has_value());

	ASSERT_TRUE(game.Load(test_game::ModuleName, test_game::GetTestBinariesDir())) << game.GetLoadError().CStr();
	const CGameModule::SAssetRegistrations& registrations = game.GetAssetRegistrations();
	EXPECT_EQ(registrations.Builders.Offered, 2u)
		<< "Test.Blob and, from module ABI 10, Test.Tally (its game asset type's builder)";
	EXPECT_EQ(registrations.Builders.Refused, 0u);
	EXPECT_EQ(registrations.Importers.Offered, 1u);
	EXPECT_EQ(registrations.Importers.Refused, 0u);

	const std::optional<SRegisteredBuilder> builder = CBuilderRegistry::Get().Find(test_game::BlobBuilderName);
	ASSERT_TRUE(builder.has_value());
	EXPECT_EQ(builder->Origin, EBuilderOrigin::Module);
	EXPECT_TRUE(game.GetImage().Contains(builder->Builder));
	EXPECT_EQ(builder->CodeStamp, game.GetCodeStamp()) << "keyed by the module's CodeStamp (decision 55)";
	EXPECT_EQ(builder->Builder->GetInfo().Facet, ETargetFacet::None);

	EXPECT_EQ(GetGameImporterCount(), importersBefore + 1u);
	const SImporterDesc* const byName = FindImporter(test_game::BlobImporterName);
	ASSERT_NE(byName, nullptr);
	EXPECT_TRUE(game.GetImage().Contains(byName));
	EXPECT_EQ(FindImporterForFile("/Project/Data/Sample.testblob"), byName);
	EXPECT_EQ(FindImporterForFile("Sample.TESTBLOB"), byName) << "claimed like a row: under the portable fold";
	EXPECT_EQ(byName->MainType, EAssetTypeIndex::Raw);
	const IAssetImporter* const importer = FindGameImporter(*byName);
	ASSERT_NE(importer, nullptr);
	EXPECT_EQ(FindImporterImplementation(*byName), importer);
	std::vector<SBuildRequest> builds;
	GetImporterBuilds(*byName, SAnalyzeResult {}, builds);
	ASSERT_EQ(builds.size(), 1u);
	EXPECT_EQ(builds[0].Builder, FStringView(test_game::BlobBuilderName));
	EXPECT_EQ(FindImporter("Raw")->Name, FStringView("Raw")) << "Core's rows are found first";

	// A barrier that unloads no code releases nothing.
	platform::RunModuleRelease(platform::SModuleImage {}, platform::SModuleReleaseSteps {});
	EXPECT_TRUE(CBuilderRegistry::Get().Find(test_game::BlobBuilderName).has_value());
	EXPECT_NE(FindImporter(test_game::BlobImporterName), nullptr);

	game.Unload();   // RunModuleRelease with the DLL's image
	EXPECT_FALSE(CBuilderRegistry::Get().Find(test_game::BlobBuilderName).has_value());
	EXPECT_EQ(FindImporter(test_game::BlobImporterName), nullptr);
	EXPECT_EQ(FindImporterForFile("Sample.testblob"), nullptr);
	EXPECT_EQ(GetGameImporterCount(), importersBefore);
	EXPECT_TRUE(CBuilderRegistry::Get().Find("Raw").has_value()) << "Core's builders stay";
}

#endif
