// `migrate model-materials` (Assets/Meta/MigrateModels.h; AssetManager-Design §14.3, §14.8; M9a decision 39; piece T9), in
// process through a real registry opened as `migrate` opens it (a writer with a recording provider, Git's or none, or for a
// dry run a reader) and the step's own build service over a DDC of the test's (FRT_DDC_DIR). Invariants:
// - Demo, in place and read-only, with its frozen recordings (MaterialUses-Demo.txt) as a dry run: 30 documents owned by
//   model call sites (Sponza 26, Duck 2, Skull 2), 4 standalone, 0 mixed; every call site compares equal; each label is
//   decision 39's (Sponza_mat1 -> #3, Sponza_mat12 -> #2, Sponza_mat25 -> #default, Duck's blinn3-fx, Skull's defaultMat);
//   Duck_mat1 and scene_mat1 (the models' #default) take their recorded override as albedo.texture; nothing is written and
//   nothing appended to BuildState. Once C9 has migrated Demo the same run finds every document migrated already: 0 files.
// Every case skips in Release: the migration, the recordings' reader and the build service are dev tools.
#include <gtest/gtest.h>

#include "TestCommon.h"

#if FRT_WITH_DEV_TOOLS
#include <algorithm>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include "../Importers/ImporterTestUtils.h"
#include "../Rules/RulesTestUtils.h"
#include "../Vcs/GitTestUtils.h"
#include "Assets/Vcs/RecordingVcsProvider.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/MigrateModels.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/Registry/RegistryView.h"
#include "EnginePaths.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Text/JsonWriter.h"

using namespace frt;
using namespace frt::assets;
using frt::test::CRecordingVcsProvider;


namespace
{
constexpr FStringLiteral Salt = "Моделі";

jobs::SWorkerPoolDesc MakePoolDesc ()
{
	jobs::SWorkerPoolDesc desc;
	desc.ThreadCount = 2u;
	desc.Name = "Migrate Models Test";
	return desc;
}

FString ReadText (const std::filesystem::path& Path)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(Path);
	return bytes.has_value() ? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size()))) : FString();
}

class CCollectedOutput final : public IMigrateOutput
{
public:
	void Print (FStringView Line) override { Lines.emplace_back(Line); }
	void PrintJson (const json::CJsonObject& Object) override { Json.push_back(Object.ToString()); }
	void PrintError (FStringView Line) override { Errors.emplace_back(Line); }

	[[nodiscard]] bool Has (FStringView Text) const
	{
		return std::any_of(Lines.begin(), Lines.end(), [&] (const FString& Line) { return Line.Contains(Text); });
	}

	[[nodiscard]] uint32 Count (FStringView Text) const
	{
		return static_cast<uint32>(std::count_if(Lines.begin(), Lines.end(), [&] (const FString& Line) { return Line.Contains(Text); }));
	}

	[[nodiscard]] FString Joined () const
	{
		FString text;
		for (const FString& line : Lines)
		{
			text += line;
			text += '\n';
		}
		return text;
	}

	std::vector<FString> Lines;
	std::vector<FString> Json;
	std::vector<FString> Errors;
};

/**
 * The registry `migrate` opens in AssetTool over Mounts: a lifecycle of its own with a provider on /Project (the recording
 * one unless a test gives another; bNone: none), a writer that repairs, or for a dry run a reader that writes nothing.
 */
class CMigrateRig
{
public:
	CMigrateRig (CMountTable Mounts, const std::filesystem::path& ProjectRoot, bool bWriter, IVcsProvider* Provider = nullptr, bool bNone = false)
		: Pool(MakePoolDesc())
		, Root(ProjectRoot)
	{
		ProviderInUse = bNone ? nullptr : Provider != nullptr ? Provider : &Vcs;
		if (ProviderInUse != nullptr)
		{
			Lifecycle.Providers = { { ProjectMountId, ProviderInUse } };
		}
		Lifecycle.ProjectSalt = FString(Salt);
		Lifecycle.bRepairs = bWriter;
		Desc.Mounts = std::make_shared<const CMountTable>(std::move(Mounts));
		Desc.Pool = &Pool;
		Desc.bWriter = bWriter;
		Desc.bLoadSnapshots = false;
		Desc.bSnapshotAtShutDown = false;
		Desc.Lifecycle = &Lifecycle;
		Registry = std::make_unique<CAssetRegistry>(Desc);
		Registry->Start();
		bOpened = Registry->WaitForInitialScan(120.0);
		bDryRun = !bWriter;
	}

	~CMigrateRig ()
	{
		Registry->ShutDown();
	}

	CMigrateRig (const CMigrateRig&) = delete;
	CMigrateRig& operator= (const CMigrateRig&) = delete;

	[[nodiscard]] SMigrateContext Context (std::span<const std::filesystem::path> Uses = {})
	{
		SMigrateContext context;
		context.Root = Root;
		context.RootMountPath = "/Project";
		context.Mounts = Desc.Mounts.get();
		context.OwnMounts = OwnMounts;
		context.Registry = Registry.get();
		context.Provider = ProviderInUse;
		context.Writer = Registry->GetRepairs() != nullptr ? Registry->GetRepairs()->GetWriterOf(ProjectMountId) : nullptr;
		context.bDryRun = bDryRun;
		context.MaterialUseFiles = Uses;
		context.Output = &Output;
		return context;
	}

	[[nodiscard]] SMigrateResult Run (std::span<const std::filesystem::path> Uses = {}) { return MigrateModelMaterials(Context(Uses)); }

	static constexpr MountId OwnMounts[] = { ProjectMountId };
	jobs::CWorkerPool Pool;
	CRecordingVcsProvider Vcs;
	IVcsProvider* ProviderInUse = nullptr;
	SLifecycleDesc Lifecycle;
	SAssetRegistryDesc Desc;
	std::unique_ptr<CAssetRegistry> Registry;
	std::filesystem::path Root;
	CCollectedOutput Output;
	bool bOpened = false;
	bool bDryRun = false;
};

// What a result says, for failure messages.
FString Describe (const SMigrateResult& Result)
{
	FString text = FString::Format("changed {}, complete {}, error '{}'", Result.Changed, Result.bComplete, Result.Error);
	for (const FString& refused : Result.Refused)
	{
		text += FString::Format("\n  refused {}", refused);
	}
	for (const SDiagnostic& problem : Result.Problems)
	{
		text += FString::Format("\n  [{}] {} {}: {}", FormatDiagnosticCode(problem.Code), problem.Subject, problem.FieldPath, problem.Message);
	}
	return text;
}

// A directory of its own for the step's DDC (FRT_DDC_DIR, which CDerivedDataCache::OpenDefault reads), removed after.
class CScopedDdc
{
public:
	explicit CScopedDdc (FStringView Name)
		: Dir(std::filesystem::temp_directory_path() / FString::Format("FRT Міграція DDC {} {}", Name, platform::GetCurrentProcessId()).ToPath())
		, Environment("FRT_DDC_DIR", FString::FromPath(Dir).View())
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
	}

	~CScopedDdc ()
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
	}

	CScopedDdc (const CScopedDdc&) = delete;
	CScopedDdc& operator= (const CScopedDdc&) = delete;

	std::filesystem::path Dir;
	test::CScopedEnvironment Environment;
};
}


// Demo in place and read-only, as C9 runs it first: a dry run over the frozen recordings. Reading Demo in place scans its
// 56 MB of images and the step translates Sponza, Duck and Skull through its build service, so this case runs for several
// seconds (longer in Debug); it writes nothing in the template (a reader registry and a dry run) and builds into a DDC
// of its own.
TEST(MigrateModels, DemosDryRunInPlaceOwnsThirtyDocumentsComparesEveryCallSiteEqualAndWritesNothing)
{
	const CScopedDdc ddc("Demo");
	const std::filesystem::path root = paths::GetEngineDir() / "Templates" / "Demo";
	const std::filesystem::path uses[] = { paths::GetEngineDir() / "Core-Test" / "Assets" / "Golden" / "MaterialUses-Demo.txt" };
	const FString ledger = ReadText(GetMigrationsPath(root));
	const FString duckMeta = ReadText(root / "Content" / "Models" / "Duck" / "Duck.gltf.meta");
	ASSERT_FALSE(ledger.IsEmpty());
	CMigrateRig rig(test::importers::ResolveDemoMounts(), root, false, nullptr, true);
	ASSERT_TRUE(rig.bOpened);
	ASSERT_EQ(rig.Context().Writer, nullptr);
	const SMigrateResult result = rig.Run(uses);
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr() << rig.Output.Joined().CStr();
	EXPECT_TRUE(result.Refused.empty()) << Describe(result).CStr();
	EXPECT_TRUE(result.Error.IsEmpty()) << Describe(result).CStr();
	EXPECT_TRUE(rig.Output.Has("ownership from the 34 use(s) recorded in 1 file(s) (--material-uses): 30 document(s) owned by a model call site, "
		"4 standalone, 0 mixed")) << rig.Output.Joined().CStr();
	EXPECT_EQ(rig.Output.Count("migrate model-materials: "), 0u) << "no call site differs: " << rig.Output.Joined().CStr();
	for (const FStringView standalone : { FStringView("/Project/Models/Floor/floor_mat0.frt"), FStringView("/Project/Models/Pillar/pillar_mat0.frt"),
		FStringView("/Project/Models/Cube/cube_mat0.frt"), FStringView("/Project/Light/light_mat0.frt") })
	{
		EXPECT_TRUE(rig.Output.Has(FString::Format("left  {} (standalone uses only)", standalone))) << standalone.ToStdString();
	}
	if (result.Changed == 0u)
	{
		// C9 has committed the migrated content: every document and Remap entry is in place, so nothing is compared.
		EXPECT_TRUE(rig.Output.Has("30 owned document(s): 0 document(s) and 0 model meta(s) to write, 30 migrated already")) << rig.Output.Joined().CStr();
	}
	else
	{
		EXPECT_EQ(result.Changed, 33u) << "30 documents and three model metas: " << rig.Output.Joined().CStr();
		EXPECT_TRUE(rig.Output.Has("30 owned document(s): 30 document(s) and 3 model meta(s) to write, 0 migrated already; 4 standalone, 0 mixed"))
			<< rig.Output.Joined().CStr();
		EXPECT_EQ(rig.Output.Count("compared equal over 1 call site(s))"), 30u) << rig.Output.Joined().CStr();
		const auto planned = [&] (FStringView Document, FStringView Base)
		{
			EXPECT_TRUE(rig.Output.Has(FString::Format("would write  {} (base: {}", Document, Base))) << Document.ToStdString() << "\n"
				<< rig.Output.Joined().CStr();
		};
		planned("/Project/Models/Sponza/Sponza_mat0.frt", "/Project/Models/Sponza/Sponza.gltf#material:#0;");
		planned("/Project/Models/Sponza/Sponza_mat1.frt", "/Project/Models/Sponza/Sponza.gltf#material:#3;");
		planned("/Project/Models/Sponza/Sponza_mat2.frt", "/Project/Models/Sponza/Sponza.gltf#material:#1;");
		planned("/Project/Models/Sponza/Sponza_mat3.frt", "/Project/Models/Sponza/Sponza.gltf#material:#4;");
		planned("/Project/Models/Sponza/Sponza_mat11.frt", "/Project/Models/Sponza/Sponza.gltf#material:#12;");
		planned("/Project/Models/Sponza/Sponza_mat12.frt", "/Project/Models/Sponza/Sponza.gltf#material:#2;");
		planned("/Project/Models/Sponza/Sponza_mat13.frt", "/Project/Models/Sponza/Sponza.gltf#material:#13;");
		planned("/Project/Models/Sponza/Sponza_mat24.frt", "/Project/Models/Sponza/Sponza.gltf#material:#24;");
		planned("/Project/Models/Sponza/Sponza_mat25.frt", "/Project/Models/Sponza/Sponza.gltf#material:#default;");
		planned("/Project/Models/Duck/Duck_mat0.frt", "/Project/Models/Duck/Duck.gltf#material:blinn3-fx;");
		planned("/Project/Models/Duck/Duck_mat1.frt", "/Project/Models/Duck/Duck.gltf#material:#default; albedo.texture: /Project/Models/Duck/DuckCM.png, "
			"the recorded override;");
		planned("/Project/Models/Skull/scene_mat0.frt", "/Project/Models/Skull/scene.gltf#material:defaultMat;");
		planned("/Project/Models/Skull/scene_mat1.frt", "/Project/Models/Skull/scene.gltf#material:#default; albedo.texture: "
			"/Project/Models/Skull/textures/defaultMat_baseColor.jpeg, the recorded override;");
		EXPECT_EQ(rig.Output.Count("the recorded override"), 2u) << "only the two #default materials lack a base colour texture: "
			<< rig.Output.Joined().CStr();
		EXPECT_TRUE(rig.Output.Has("would write  /Project/Models/Duck/Duck.gltf.meta (SubAssets.Remap: material:blinn3-fx -> Duck_mat0.frt, "
			"material:#default -> Duck_mat1.frt)")) << rig.Output.Joined().CStr();
		EXPECT_TRUE(rig.Output.Has(", 0 BuildState append(s)")) << "a dry run appends nothing: " << rig.Output.Joined().CStr();
	}
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	EXPECT_EQ(ReadText(GetMigrationsPath(root)), ledger);
	EXPECT_EQ(ReadText(root / "Content" / "Models" / "Duck" / "Duck.gltf.meta"), duckMeta);
}

#else

TEST(MigrateModels, IsADevTool)
{
	GTEST_SKIP() << "the model-materials migration, the recording reader and the build service are dev tools (FRT_WITH_DEV_TOOLS)";
}

#endif
