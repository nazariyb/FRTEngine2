// Blank's data (Templates/Blank/Source/BlankData.h; M6 decision 42, piece L6), checked in Core-Test before any host runs
// the template. Blank's types are registered from the template's own header and descriptors, compiled into Core-Test
// exactly as Blank's module compiles them (the include of BlankData.cpp below), under a fake image named "Blank"
// (CScopedTestTypes), so what is checked here is the module's code. Invariants:
// - the committed schema lock, Templates/Blank/Schemas/Blank.types.lock.yml, holds against Blank's types (TYPE002
//   otherwise) and, in a build with editor data, is byte for byte what `assets schema-lock --update` writes for them now:
//   a type or field changed without the lock fails here;
// - registering them refuses nothing: every type and field of BlankData.h is one the registry accepts (C++ defaults
//   with a text form and no reference, decision 7);
// - a shape's material is a soft reference to a material asset since Blank.ShapeRow's version 2 (M9a decision 43; soft,
//   so the row type holds no hard reference, which the registry reports as REF009 and validate --ci refuses): its
//   upgrader turns each name of version 1's enum (Floor, Shape, Light) into the reference of that material, by the GUID of
//   its committed meta with its mount path as the hint, and a row that left the field out into Shape's (the enum's
//   default) unless the table's Defaults name one; what the one document writer writes from it is the version-2 table;
//   a version-1 document loads through it as the same world; and a name that is none of the three is a value the field
//   cannot hold (DATA009 at the row's Material), as an unknown enum name was DATA004;
// - a row's divisions are ones the engine's mesh generators take: meta::Range refuses others (DATA002, editor data) and
//   accepts the C++ defaults, and CanGenerateShape, BuildWorld's check, refuses a row whose generator would get others;
// - the data BuildWorld spawns from is today's world bit for bit (decision 42): Blank's committed Content/ (copied into a
//   scratch project with non-ASCII paths), built by the real DataAsset and DataTable builders into a DDC of the test's own
//   and loaded through a dev asset stage the way BuildWorld loads it (the scene preloaded into a world set by its
//   FRT_ASSET GUID, one wait, the shapes through TRowRef::Get), holds the camera translation and every shape's generator
//   parameters, material, translation and bRayTraced bit-equal to the literals BlankGame.cpp had at BASE, in BASE's spawn
//   order (Floor, Cube, Sphere, Light, each named by its row key), each row's material the asset of the file BASE named,
//   not loaded with the table (a soft reference), loaded by the second Preload BuildWorld makes and found by the handle it
//   takes; then the same documents, cooked loose (RunCook) and
//   loaded through a cooked stage (Release's path), hold the same bits again, so a cook-only value bug fails here before a
//   packaged capture does; and the GUID BlankGame.cpp names the scene by is the one in the scene's committed meta.
// The dev pipeline and the cook exist in dev builds: in Release the data test skips, saying so (the packaged Release
// captures of FRT.bat verify cover Release's loads).
// Other Core-Test files that need Blank's types (the registry's golden dump, the template cook) include BlankData.h and
// register its descriptors, which this file defines once for the executable.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/Discovery/DiscoveryTestUtils.h"
#include "Assets/Importers/ImporterTestUtils.h"
#include "Assets/Meta/MigrationsTestUtils.h"

#include <algorithm>
#include <bit>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetRefConst.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaTypes.h"
#include "Assets/Pipeline/DataValidation.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Targets.h"
#include "Assets/Types/DataTable.h"
#include "BuildConfig.h"
#include "Config/Config.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Engine/AssetStage.h"
#include "EnginePaths.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Graphics/Render/Material.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/DocumentIO.h"
#include "Reflect/SchemaLock.h"
#include "Reflect/TypeRegistry.h"
#include "Reflect/Upgrade.h"

// Blank's types and their descriptors, as the template's module compiles them.
#include "../../Templates/Blank/Source/BlankData.cpp"

using namespace frt;
using namespace frt::assets;


namespace
{
// The module name Blank's types register under (its game module's, FRT_GAME_MODULE_NAME): what the lock names.
constexpr FStringLiteral BlankModule = "Blank";

std::filesystem::path GetBlankPath (FStringView Relative)
{
	return (paths::GetEngineDir() / "Templates" / "Blank" / Relative.ToPath()).make_preferred();
}

// The committed file's text with every CR dropped; nullopt when it cannot be read.
std::optional<FString> ReadCommitted (const std::filesystem::path& File)
{
	std::optional<FString> text = platform::ReadFileText(File, ETextFileEncoding::Raw);
	if (text.has_value() && text->Contains('\r'))
	{
		*text = text->Replace("\r", "");
	}
	return text;
}

FString Describe (const std::vector<SDiagnostic>& Problems)
{
	FString out;
	for (const SDiagnostic& problem : Problems)
	{
		out += FString::Format("\n  {} {}: {}", FormatDiagnosticCode(problem.Code), problem.FieldPath, problem.Message);
	}
	return out;
}

// The scene as BlankGame.cpp names it (checked against that file and the scene's meta below).
constexpr SAssetRefConst SceneAsset = FRT_ASSET("7c425d2180ca46f7a016c462d46a7e47", "/Project/Data/BlankScene.frt");


// The template's three materials (Content/Materials), by the GUIDs of their committed metas (checked below), and the name
// version 1 of Blank.ShapeRow gave each (its enum EBlankShapeMaterial; Shape was its default).
struct SBlankMaterial
{
	FStringLiteral Name;
	SAssetRefConst Asset;
};


constexpr SBlankMaterial FloorMaterial {
	"Floor", FRT_ASSET("55f7bd0fe90549b99f3a850eed11b1b9", "/Project/Materials/Floor.frt")
};
constexpr SBlankMaterial ShapeMaterial {
	"Shape", FRT_ASSET("38b60dc10f7b44c4a521f8867f856994", "/Project/Materials/Shape.frt")
};
constexpr SBlankMaterial LightMaterial {
	"Light", FRT_ASSET("0830f233234c412ea36211829c6e3fb1", "/Project/Materials/Light.frt")
};
constexpr const SBlankMaterial* BlankMaterials[] = { &FloorMaterial, &ShapeMaterial, &LightMaterial };

TSoftAssetRef<graphics::SMaterial> MaterialRef (const SBlankMaterial& Material)
{
	return TSoftAssetRef<graphics::SMaterial> { GetIdOf(Material.Asset) };
}

// Templates/Blank/Content/Data/BlankShapes.frt as committed before M9a's R9c (a7baad11): version 1 of Blank.ShapeRow, each
// row's Material one of the enum's names.
constexpr FStringLiteral VersionOneShapes =
	"$type: frt.DataTable\n"
	"$rowType: Blank.ShapeRow\n"
	"Rows:\n"
	"  Cube:\n"
	"    Mesh: Cube\n"
	"    Extent: [ 1, 1, 1 ]\n"
	"    Subdivisions: 1\n"
	"    Material: Shape\n"
	"    Translation: [ -1.5, 0.5, 0 ]\n"
	"  Floor:\n"
	"    Mesh: Grid\n"
	"    Width: 12\n"
	"    Depth: 12\n"
	"    CellsWide: 16\n"
	"    CellsDeep: 16\n"
	"    Material: Floor\n"
	"  Light:\n"
	"    Mesh: Sphere\n"
	"    Radius: 0.2\n"
	"    Slices: 24\n"
	"    Stacks: 24\n"
	"    Material: Light\n"
	"    Translation: [ 0, 2.5, -1 ]\n"
	"  Sphere:\n"
	"    Mesh: Sphere\n"
	"    Radius: 0.6\n"
	"    Slices: 32\n"
	"    Stacks: 32\n"
	"    Material: Shape\n"
	"    Translation: [ 1.5, 0.6, 0 ]\n";

// What the one document writer (EmitDocument, as `assets resave --type=Blank.ShapeRow` runs it) writes from that document
// after the upgrader: version 2, each Material the reference of the material its name named, nothing else moved.
constexpr FStringLiteral VersionTwoShapes =
	"$type: frt.DataTable\n"
	"$rowType: Blank.ShapeRow\n"
	"$rowVersion: 2\n"
	"Rows:\n"
	"  Cube:\n"
	"    Mesh: Cube\n"
	"    Extent: [ 1, 1, 1 ]\n"
	"    Subdivisions: 1\n"
	"    Material: { $asset: 38b60dc10f7b44c4a521f8867f856994, path: /Project/Materials/Shape.frt }\n"
	"    Translation: [ -1.5, 0.5, 0 ]\n"
	"  Floor:\n"
	"    Mesh: Grid\n"
	"    Width: 12\n"
	"    Depth: 12\n"
	"    CellsWide: 16\n"
	"    CellsDeep: 16\n"
	"    Material: { $asset: 55f7bd0fe90549b99f3a850eed11b1b9, path: /Project/Materials/Floor.frt }\n"
	"  Light:\n"
	"    Mesh: Sphere\n"
	"    Radius: 0.2\n"
	"    Slices: 24\n"
	"    Stacks: 24\n"
	"    Material: { $asset: 0830f233234c412ea36211829c6e3fb1, path: /Project/Materials/Light.frt }\n"
	"    Translation: [ 0, 2.5, -1 ]\n"
	"  Sphere:\n"
	"    Mesh: Sphere\n"
	"    Radius: 0.6\n"
	"    Slices: 32\n"
	"    Stacks: 32\n"
	"    Material: { $asset: 38b60dc10f7b44c4a521f8867f856994, path: /Project/Materials/Shape.frt }\n"
	"    Translation: [ 1.5, 0.6, 0 ]\n";

// The parsed working copy of Text; empty when it does not parse.
reflect::CDataTreeEdit EditOf (FStringView Text)
{
	reflect::CDataTree tree;
	SDiagnostic error;
	EXPECT_TRUE(reflect::ParseYaml(Text, tree, &error)) << error.Message.CStr();
	return reflect::CDataTreeEdit(tree);
}

/**
 * BASE's literals: Templates/Blank/Source/BlankGame.cpp at 83b8e77 (before BuildWorld read data), which built the world in
 * code - the camera's SetTranslation(0.f, 1.5f, -6.f), then in this order:
 *   Floor   GenerateGrid(12.f, 12.f, 16u, 16u), Floor.frtmat.yml, bRayTraced = true, no SetTranslation (STransform's zero);
 *   Cube    GenerateCube(Vector3f(1.f), 1u), Shape.frtmat.yml, bRayTraced = true, SetTranslation(-1.5f, 0.5f, 0.f);
 *   Sphere  GenerateSphere(.6f, 32u, 32u), Shape.frtmat.yml, bRayTraced = true, SetTranslation(1.5f, .6f, 0.f);
 *   Light   GenerateSphere(.2f, 24u, 24u), Light.frtmat.yml, bRayTraced left at CEntity's default (true),
 *           SetTranslation(0.f, 2.5f, -1.f).
 * Each row below is SBlankShapeRow's C++ defaults with those values: a generator's parameters the other generators never
 * read stay at their defaults, which the documents leave out. A material file is the material asset it became (M7 renamed
 * the files to .frt, keeping each meta's GUID; M9a's R9c made the field a reference to it).
 */
const Vector3f BaseCamera(0.f, 1.5f, -6.f);


struct SBaseShape
{
	const char* Key;   // a literal: the rows' material references make this table dynamically initialized (MakeAssetId64)
	SBlankShapeRow Row;
};


const SBaseShape BaseShapes[] = {
	{
		"Floor",
		SBlankShapeRow {
			.Mesh = EBlankShapeMesh::Grid,
			.Width = 12.f,
			.Depth = 12.f,
			.CellsWide = 16u,
			.CellsDeep = 16u,
			.Material = MaterialRef(FloorMaterial),
			.Translation = Vector3f(0.f),
			.bRayTraced = true
		}
	},
	{
		"Cube",
		SBlankShapeRow {
			.Mesh = EBlankShapeMesh::Cube,
			.Extent = Vector3f(1.f),
			.Subdivisions = 1u,
			.Material = MaterialRef(ShapeMaterial),
			.Translation = Vector3f(-1.5f, 0.5f, 0.f),
			.bRayTraced = true
		}
	},
	{
		"Sphere",
		SBlankShapeRow {
			.Mesh = EBlankShapeMesh::Sphere,
			.Radius = .6f,
			.Slices = 32u,
			.Stacks = 32u,
			.Material = MaterialRef(ShapeMaterial),
			.Translation = Vector3f(1.5f, .6f, 0.f),
			.bRayTraced = true
		}
	},
	{
		"Light",
		SBlankShapeRow {
			.Mesh = EBlankShapeMesh::Sphere,
			.Radius = .2f,
			.Slices = 24u,
			.Stacks = 24u,
			.Material = MaterialRef(LightMaterial),
			.Translation = Vector3f(0.f, 2.5f, -1.f),
			.bRayTraced = true
		}
	},
};

// " Name 0x... != 0x... (a != b);" for a float whose bits differ from the expected one's; nothing when every bit is equal.
void CompareBits (FString& Out, FStringView Name, float Actual, float Expected)
{
	if (std::bit_cast<uint32>(Actual) != std::bit_cast<uint32>(Expected))
	{
		Out.AppendFormat(
			" {} {:#010x} != {:#010x} ({} != {});", Name, std::bit_cast<uint32>(Actual),
			std::bit_cast<uint32>(Expected), Actual, Expected);
	}
}

void CompareBits (FString& Out, FStringView Name, const Vector3f& Actual, const Vector3f& Expected)
{
	CompareBits(Out, FString::Format("{}.x", Name).View(), Actual.x, Expected.x);
	CompareBits(Out, FString::Format("{}.y", Name).View(), Actual.y, Expected.y);
	CompareBits(Out, FString::Format("{}.z", Name).View(), Actual.z, Expected.z);
}

template <typename T>
void CompareValue (FString& Out, FStringView Name, const T& Actual, const T& Expected)
{
	if (!(Actual == Expected))
	{
		Out.AppendFormat(" {} {} != {};", Name, static_cast<uint64>(Actual), static_cast<uint64>(Expected));
	}
}

void CompareValue (
	FString& Out,
	FStringView Name,
	const TSoftAssetRef<graphics::SMaterial>& Actual,
	const TSoftAssetRef<graphics::SMaterial>& Expected)
{
	if (!(Actual == Expected))
	{
		Out.AppendFormat(" {} {:#018x} != {:#018x};", Name, Actual.Id.Value, Expected.Id.Value);
	}
}

// Every field of a loaded row against BASE's, floats by their bits; empty when they are all equal.
FString DescribeDifferences (const SBlankShapeRow& Actual, const SBlankShapeRow& Expected)
{
	FString out;
	CompareValue(out, "Mesh", Actual.Mesh, Expected.Mesh);
	CompareBits(out, "Width", Actual.Width, Expected.Width);
	CompareBits(out, "Depth", Actual.Depth, Expected.Depth);
	CompareValue(out, "CellsWide", Actual.CellsWide, Expected.CellsWide);
	CompareValue(out, "CellsDeep", Actual.CellsDeep, Expected.CellsDeep);
	CompareBits(out, "Extent", Actual.Extent, Expected.Extent);
	CompareValue(out, "Subdivisions", Actual.Subdivisions, Expected.Subdivisions);
	CompareBits(out, "Radius", Actual.Radius, Expected.Radius);
	CompareValue(out, "Slices", Actual.Slices, Expected.Slices);
	CompareValue(out, "Stacks", Actual.Stacks, Expected.Stacks);
	CompareValue(out, "Material", Actual.Material, Expected.Material);
	CompareBits(out, "Translation", Actual.Translation, Expected.Translation);
	CompareValue(out, "bRayTraced", Actual.bRayTraced, Expected.bRayTraced);
	return out;
}

#if FRT_WITH_DEV_TOOLS
/**
 * A scratch project made of Blank's committed Content/ and Config/Assets.yml (non-ASCII paths), an engine root with no
 * content, current migrations at both (no MIG001), and a DDC of its own below the tree: never the template in the
 * checkout, which hosts may be writing, and never the machine's DDC.
 */
struct SBlankProject
{
	explicit SBlankProject (FStringView Name)
		: Tree(Name)
	{
		const std::filesystem::path blank = paths::GetEngineDir() / "Templates" / "Blank";
		std::error_code ec;
		std::filesystem::create_directories(Tree.EngineContent(), ec);
		std::filesystem::create_directories(Tree.EngineConfig(), ec);
		std::filesystem::create_directories(Tree.ProjectDir() / "Config", ec);
		bWritten =
			platform::WriteFileBytes(Tree.EngineConfig() / "Assets.yml", FStringView("FormatVersion: 1\n").AsBytes());
		std::filesystem::copy(blank / "Content", Tree.ProjectContent(), std::filesystem::copy_options::recursive, ec);
		bWritten = bWritten && !ec;
		std::filesystem::copy_file(blank / "Config" / "Assets.yml", Tree.ProjectDir() / "Config" / "Assets.yml", ec);
		bWritten = bWritten && !ec;
		test::meta::WriteCurrentMigrations(Tree.EngineDir());
		test::meta::WriteCurrentMigrations(Tree.ProjectDir());
		SMountRoots roots;
		roots.EngineDir = Tree.EngineDir();
		roots.EngineContentDir = Tree.EngineContent();
		roots.EngineConfigDir = Tree.EngineConfig();
		roots.ProjectDir = Tree.ProjectDir();
		Mounts = std::make_shared<const CMountTable>(CMountTable::Resolve(roots, nullptr));
	}

	[[nodiscard]] std::filesystem::path DdcDir () const { return Tree.Root / FStringView("Кеш DDC 缓存").ToPath(); }

	[[nodiscard]] std::filesystem::path CookedContentDir () const
	{
		return GetCookedDir(Tree.ProjectDir(), GetCurrentTarget()) / "Content";
	}

	test::discovery::CDiscoveryTree Tree;
	std::shared_ptr<const CMountTable> Mounts;
	bool bWritten = false;
};


/**
 * An asset stage over the project, as a host starts one (no game module: CScopedTestTypes stands in for Blank's): a pool,
 * a config with no VCS (no git in a temp tree), the project's DDC in dev mode, a reader of the project registry (it writes
 * nothing to the copy), a blocking backend.
 */
struct SBlankStage
{
	SBlankStage ()
		: Pool(jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "FRT BlankDataTest" })
	{
		Config.SetOverride("AssetsEditor", "VcsProvider", "None");
	}

	~SBlankStage ()
	{
		if (Stage != nullptr)
		{
			Stage->ShutDown();
		}
		Ddc.Close();
	}

	// Empty when the stage started and, in dev mode, its initial scan completed (decision 52's wait, as the hosts make it).
	FString Start (const SBlankProject& Project, EAssetStageMode Mode)
	{
		if (Mode == EAssetStageMode::Dev && !Ddc.Open(Project.DdcDir()))
		{
			return "the DDC did not open";
		}
		Stage = std::make_unique<CAssetStage>();
		SAssetStageDesc desc;
		desc.Mode = Mode;
		desc.Config = &Config;
		desc.Pool = &Pool;
		desc.bHostBackend = false;
		desc.Mounts = Project.Mounts;
		desc.Ddc = Mode == EAssetStageMode::Dev ? &Ddc : nullptr;
		desc.ProjectDir = Project.Tree.ProjectDir();
		desc.bAssetWriter = false;
		desc.bLoadSnapshots = false;
		desc.CookedContentDir = Project.CookedContentDir();
		if (!Stage->StartUp(desc))
		{
			return FString::Format("StartUp failed: {}", Stage->GetStartUpError());
		}
		CStreamableManager& manager = *Stage->GetStreamableManager();
		if (Mode == EAssetStageMode::Dev && !manager.PumpUntil([&] { return manager.IsInitialScanComplete(); }, 60.0))
		{
			return "the initial scan did not complete within 60 s";
		}
		return {};
	}

	jobs::CWorkerPool Pool;
	config::CConfig Config;
	CDerivedDataCache Ddc;
	std::unique_ptr<CAssetStage> Stage;
};


/**
 * Loads the scene as BlankGame::BuildWorld does (a world set's Preload of the FRT_ASSET constant, one wait, the payload by
 * TryGet, each shape by TRowRef::Get and named by its row's key; then the set's Preload of the rows' materials in spawn
 * order, one more wait, and each material's handle by its soft reference's TryGet) and checks every value against BASE's
 * literals, that no row's material came with the table (a soft reference loads nothing) and that each is Ready after the
 * second wait; Mode names the pass in the messages. Holds nothing afterwards.
 */
void ExpectTheBaseWorld (CAssetStage& Stage, FStringView Mode)
{
	SCOPED_TRACE(FString(Mode).CStr());
	CLoadSet world("World");
	world.Preload({ SceneAsset });
	ASSERT_TRUE(world.WaitUntilComplete(60.0)) << "the scene and its table loaded within 60 s";
	const TAssetPtr<SBlankSceneData> scene = Stage.GetAssets().TryGet<SBlankSceneData>(SceneAsset);
	ASSERT_TRUE(scene.IsValid() && scene.IsReady()) << "the scene is Ready";
	FString camera;
	CompareBits(camera, "CameraTranslation", scene->CameraTranslation, BaseCamera);
	EXPECT_TRUE(camera.IsEmpty()) << "the camera's translation is BASE's bit for bit:" << camera.CStr();

	ASSERT_EQ(scene->Shapes.Count(), std::size(BaseShapes)) << "four shapes, as BASE spawned";
	std::vector<SAssetId64> materials;
	for (const TRowRef<SBlankShapeRow>& reference : scene->Shapes)
	{
		const SBlankShapeRow* shape = reference.Get();
		ASSERT_NE(shape, nullptr);
		EXPECT_FALSE(shape->Material.TryGet().IsValid())
			<< "a row's material does not load with the table (a soft reference)";
		if (std::find(materials.begin(), materials.end(), shape->Material.Id) == materials.end())
		{
			materials.push_back(shape->Material.Id);
		}
	}
	world.Preload(materials);
	ASSERT_TRUE(world.WaitUntilComplete(60.0)) << "the rows' materials loaded within 60 s";
	for (uint32 i = 0u; i < std::size(BaseShapes); ++i)
	{
		const SBaseShape& expected = BaseShapes[i];
		const TRowRef<SBlankShapeRow>& reference = scene->Shapes[i];
		const SBlankShapeRow* shape = reference.Get();
		const TAssetPtr<TDataTable<SBlankShapeRow>> table = reference.GetTable();
		ASSERT_NE(shape, nullptr) << "Shapes[" << i << "] (" << expected.Key
			<< ") resolves to a row of the loaded table";
		ASSERT_TRUE(table.IsValid() && table.IsReady()) << "Shapes[" << i << "]'s table is Ready";
		ASSERT_EQ(table->GetCount(), std::size(BaseShapes));
		const std::span<const SBlankShapeRow> rows = table->GetRows();
		const FStringView key = table->GetKey(static_cast<uint32>(shape - rows.data()));
		EXPECT_EQ(key, FStringView(expected.Key)) << "spawned " << i << "th, as BASE spawned its entities";
		const FString differences = DescribeDifferences(*shape, expected.Row);
		EXPECT_TRUE(differences.IsEmpty())
			<< FString(key).CStr() << " differs from BASE's literals:" << differences.CStr();
		const TAssetPtr<graphics::SMaterial> material = shape->Material.TryGet();
		EXPECT_TRUE(material.IsValid() && material.IsReady())
			<< FString(key).CStr() << "'s material is Ready through BuildWorld's handle";
	}
	world.Clear();
}

/**
 * The world from Project's documents as BASE's literals: built into the project's DDC and loaded through a dev stage,
 * cooked loose (RunCook) from there, then loaded through a cooked stage over the cook's chunks (see the file comment).
 */
void ExpectTheBaseWorldFromTheDdcAndALooseCook (const SBlankProject& Project)
{
	{
		SBlankStage dev;
		const FString started = dev.Start(Project, EAssetStageMode::Dev);
		ASSERT_TRUE(started.IsEmpty()) << started.CStr();
		ExpectTheBaseWorld(*dev.Stage, "dev: built into the DDC, loaded from it");
		ASSERT_FALSE(::testing::Test::HasFailure());

		SCookDesc cook;
		cook.Registry = dev.Stage->GetCatalogRegistry();
		cook.Service = dev.Stage->GetBuildService();
		cook.OutputDir = GetCookedDir(Project.Tree.ProjectDir(), GetCurrentTarget());
		const SCookResult cooked = RunCook(cook);
		ASSERT_TRUE(cooked.bSucceeded) << "the loose cook of Blank's data:" << Describe(cooked.Problems).CStr();
	}

	SBlankStage cookedStage;
	const FString started = cookedStage.Start(Project, EAssetStageMode::Cooked);
	ASSERT_TRUE(started.IsEmpty()) << started.CStr();
	ExpectTheBaseWorld(*cookedStage.Stage, "cooked: loaded from the loose cook's chunks");
}
#endif

// The committed meta of Templates/Blank/Content/<Relative>'s GUID, as its text (32 lowercase hex digits); empty when the meta
// cannot be read or parsed.
FString ReadCommittedGuid (FStringView Relative)
{
	const std::optional<FString> meta =
		ReadCommitted(GetBlankPath(FString::Format("Content/{}.meta", Relative).View()));
	if (!meta.has_value())
	{
		return {};
	}
	SMetaParseResult parse;
	ParseMeta(meta->View(), parse);
	return parse.State == EMetaParseState::Ok ? parse.Meta.Guid.ToString() : FString();
}
}


TEST(BlankDataTest, BlanksTypesRegisterWithNothingRefusedAndTheCommittedLockHoldsAgainstThem)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types(
		{ test::TypeDescOf<SBlankSceneData>(), test::TypeDescOf<SBlankShapeRow>() }, BlankModule);
	ASSERT_TRUE(types.IsRegistered()) << FString(reflect::CTypeRegistry::Get().GetLastErrorText()).CStr();
	for (const FStringView name :
		{ FStringView("Blank.SceneData"), FStringView("Blank.ShapeRow"), FStringView("Blank.ShapeMesh") })
	{
		EXPECT_NE(reflect::CTypeRegistry::Get().Find(name).Type, reflect::InvalidTypeId)
			<< FString(name).CStr() << " is registered";
	}

	const std::filesystem::path file = GetBlankPath(reflect::GetSchemaLockPath(BlankModule));
	const std::optional<FString> committed = ReadCommitted(file);
	ASSERT_TRUE(committed.has_value())
		<< FString::FromPath(file).CStr()
		<< " is missing: FRT.bat assets -Project=Templates/Blank schema-lock --update writes it (Blank built in Development)";
	reflect::SSchemaLock locked;
	SDiagnostic error;
	ASSERT_TRUE(reflect::ParseSchemaLock(committed->View(), locked, &error))
		<< "line " << error.Line << ": " << error.Message.CStr();
	EXPECT_EQ(locked.Module, BlankModule);
	const reflect::SSchemaLock live = reflect::BuildSchemaLock(reflect::CTypeRegistry::Get(), BlankModule);
	ASSERT_EQ(live.Types.size(), 3u)
		<< "the scene, the row and its mesh enum (its material is a reference since version 2)";
	const reflect::STypeInfo* row = reflect::CTypeRegistry::Get().Get(test::CScopedTestTypes::Find<SBlankShapeRow>());
	ASSERT_NE(row, nullptr);
	EXPECT_FALSE(row->bHardRefInRow)
		<< "Blank.ShapeRow holds no hard reference: the registry would report REF009 on the table";
	std::vector<SDiagnostic> problems;
	reflect::CheckSchemaLock(locked, live, "/Project", problems);
	EXPECT_TRUE(problems.empty()) << "Blank's types no longer match " << FString::FromPath(file).CStr()
		<< " (TYPE002):" << Describe(problems).CStr();
	EXPECT_EQ(locked.Types.size(), live.Types.size()) << "the committed lock names exactly Blank's types";

	if constexpr (FRT_WITH_EDITOR_DATA)
	{
		FString written;
		ASSERT_TRUE(reflect::EmitSchemaLock(live, written));
		EXPECT_TRUE(*committed == written)
			<< FString::FromPath(file).CStr()
			<< " is not what schema-lock --update writes for Blank's "
				"types now: FRT.bat assets -Project=Templates/Blank schema-lock --update records them";
	}
}


// The divisions a row gives the engine's mesh generators are ones they take (BlankData.h's MinShapeDivisions and
// MaxShapeDivisions; GenerateGrid divides by CellsWide - 1 and CellsDeep - 1, GenerateSphere asserts more than one slice
// and stack): in a build with editor data, meta::Range refuses one outside them in each of CellsWide, CellsDeep, Slices and
// Stacks (what gathering reports as DATA002 and the inspector clamps to) and accepts every C++ default; and
// CanGenerateShape, which BuildWorld checks before it generates, refuses a row whose own generator would get one outside
// them, accepts BASE's rows and a row of each kind that leaves every parameter out, and ignores the other generators'
// fields.
TEST(BlankDataTest, BlanksGridAndSphereDivisionsOutsideWhatTheGeneratorsTakeAreRefusedByRangeAndByBuildWorldsCheck)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types(
		{ test::TypeDescOf<SBlankSceneData>(), test::TypeDescOf<SBlankShapeRow>() }, BlankModule);
	ASSERT_TRUE(types.IsRegistered()) << FString(reflect::CTypeRegistry::Get().GetLastErrorText()).CStr();
	const reflect::TypeId rowType = test::CScopedTestTypes::Find<SBlankShapeRow>();
	const std::span<const reflect::SFieldDesc> fields = test::TypeDescOf<SBlankShapeRow>()->Fields;
	const SBlankShapeRow defaults;
	const struct
	{
		const char* Name;
		uint32 Default;
	} divisions[] = {
		{ "CellsWide", defaults.CellsWide },
		{ "CellsDeep", defaults.CellsDeep },
		{ "Slices", defaults.Slices },
		{ "Stacks", defaults.Stacks }
	};
	for (const auto& field : divisions)
	{
		SCOPED_TRACE(field.Name);
		const auto found = std::find_if(
			fields.begin(), fields.end(),
			[&] (const reflect::SFieldDesc& Desc) { return FStringView(Desc.Name) == FStringView(field.Name); });
		ASSERT_NE(found, fields.end());
		const uint32 index = static_cast<uint32>(found - fields.begin());
		const auto inRange = [&] (double Value)
		{
			FString message;
			return validation::CheckRange(rowType, index, Value, message);
		};
		if constexpr (FRT_WITH_EDITOR_DATA)
		{
			EXPECT_FALSE(inRange(0.0));
			EXPECT_FALSE(inRange(MinShapeDivisions - 1.0)) << "one fewer than the generator takes";
			EXPECT_TRUE(inRange(MinShapeDivisions));
			EXPECT_TRUE(inRange(MaxShapeDivisions));
			EXPECT_FALSE(inRange(MaxShapeDivisions + 1.0));
		}
		EXPECT_TRUE(inRange(field.Default)) << "the C++ default, which every row that leaves the field out has";
	}

	for (const SBaseShape& shape : BaseShapes)
	{
		EXPECT_TRUE(CanGenerateShape(shape.Row)) << shape.Key << ", as BASE generated it";
	}
	for (const EBlankShapeMesh mesh : { EBlankShapeMesh::Grid, EBlankShapeMesh::Cube, EBlankShapeMesh::Sphere })
	{
		EXPECT_TRUE(CanGenerateShape(SBlankShapeRow { .Mesh = mesh }))
			<< "a row of kind " << static_cast<uint32>(mesh) << " with every default";
	}
	const auto grid = [] (uint32 Wide, uint32 Deep)
	{
		return SBlankShapeRow { .Mesh = EBlankShapeMesh::Grid, .CellsWide = Wide, .CellsDeep = Deep };
	};
	const auto sphere = [] (uint32 Slices, uint32 Stacks)
	{
		return SBlankShapeRow { .Mesh = EBlankShapeMesh::Sphere, .Slices = Slices, .Stacks = Stacks };
	};
	EXPECT_FALSE(CanGenerateShape(grid(0u, 16u))) << "a grid of no vertices across (its face count would wrap)";
	EXPECT_FALSE(CanGenerateShape(grid(1u, 16u))) << "a grid of one vertex across (a division by zero)";
	EXPECT_FALSE(CanGenerateShape(grid(16u, 1u))) << "a grid of one vertex deep";
	EXPECT_FALSE(CanGenerateShape(grid(MaxShapeDivisions + 1u, 16u)));
	EXPECT_TRUE(CanGenerateShape(grid(MinShapeDivisions, MaxShapeDivisions)));
	EXPECT_FALSE(CanGenerateShape(sphere(1u, 16u))) << "one slice (GenerateSphere asserts)";
	EXPECT_FALSE(CanGenerateShape(sphere(16u, 1u))) << "one stack";
	EXPECT_FALSE(CanGenerateShape(sphere(16u, MaxShapeDivisions + 1u)));
	EXPECT_TRUE(CanGenerateShape(sphere(MinShapeDivisions, MinShapeDivisions)));
	EXPECT_TRUE(CanGenerateShape(SBlankShapeRow { .Mesh = EBlankShapeMesh::Cube, .CellsWide = 0u, .Slices = 0u }))
		<< "a cube's generator reads neither the grid's nor the sphere's divisions";
	EXPECT_FALSE(CanGenerateShape(SBlankShapeRow { .Mesh = static_cast<EBlankShapeMesh>(7u) }))
		<< "a mesh kind this build does not know";
}


// The world's data is BASE's literals bit for bit, built by the real builders and loaded through a dev stage, then again
// through a cooked stage over a loose cook of the same documents (see the file comment).
TEST(BlankDataTest, BlanksSceneAndShapesLoadBitEqualToBasesLiteralsInSpawnOrderFromTheDdcAndAgainFromALooseCook)
{
#if FRT_WITH_DEV_TOOLS
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types(
		{ test::TypeDescOf<SBlankSceneData>(), test::TypeDescOf<SBlankShapeRow>() }, BlankModule);
	ASSERT_TRUE(types.IsRegistered()) << FString(reflect::CTypeRegistry::Get().GetLastErrorText()).CStr();
	const SBlankProject project("Blank дані 数据");
	ASSERT_TRUE(project.bWritten) << "Blank's content copied into " << FString::FromPath(project.Tree.Root).CStr();

	ExpectTheBaseWorldFromTheDdcAndALooseCook(project);
#else
	GTEST_SKIP()
		<< "this build has no dev pipeline to build or cook Blank's documents (FRT.bat verify's packaged Release captures load them)";
#endif
}

// BuildWorld names the scene by the GUID of the scene's committed meta (a GUID constant needs no lookup, so a mismatch would
// load nothing), and so does this test.
TEST(BlankDataTest, TheSceneGuidBlankGameNamesIsTheOneInTheScenesCommittedMeta)
{
	const std::optional<FString> meta = ReadCommitted(GetBlankPath("Content/Data/BlankScene.frt.meta"));
	ASSERT_TRUE(meta.has_value()) << "Templates/Blank/Content/Data/BlankScene.frt.meta";
	SMetaParseResult parse;
	ParseMeta(meta->View(), parse);
	ASSERT_EQ(parse.State, EMetaParseState::Ok);
	EXPECT_EQ(parse.Meta.Guid, SceneAsset.Guid) << parse.Meta.Guid.ToString().CStr() << " in the meta";

	const std::optional<FString> game = ReadCommitted(GetBlankPath("Source/BlankGame.cpp"));
	ASSERT_TRUE(game.has_value()) << "Templates/Blank/Source/BlankGame.cpp";
	const FString constant =
		FString::Format("FRT_ASSET(\"{}\", \"{}\")", parse.Meta.Guid.ToString(), FStringView(SceneAsset.Path));
	EXPECT_TRUE(game->Contains(constant.View())) << "BlankGame.cpp names the scene as " << constant.CStr();
}

// Blank.ShapeRow's upgrader from version 1 (BlankData.cpp; M9a decision 43): each of the enum's names becomes the
// reference of the material it named - `{ $asset: <GUID of the material's committed meta>, path: <its mount path> }`, the
// GUIDs being those of the template's committed metas - and a row that leaves the field out becomes Shape's (version 1's
// C++ default) unless the table's Defaults name one, whose own name is upgraded and which the row keeps taking; a reference
// map or a null is left alone. The one document writer then writes version 2 from the version-1 table that was committed,
// with nothing but the Material lines changed.
TEST(BlankDataTest, BlanksShapeRowUpgraderTurnsEachOfVersionOnesMaterialNamesIntoTheReferenceOfThatCommittedMaterial)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types(
		{ test::TypeDescOf<SBlankSceneData>(), test::TypeDescOf<SBlankShapeRow>() }, BlankModule);
	ASSERT_TRUE(types.IsRegistered()) << FString(reflect::CTypeRegistry::Get().GetLastErrorText()).CStr();
	for (const SBlankMaterial* material : BlankMaterials)
	{
		const FString relative = FString::Format("Materials/{}.frt", FStringView(material->Name));
		EXPECT_EQ(ReadCommittedGuid(relative.View()), material->Asset.Guid.ToString())
			<< FStringView(material->Name).ToStdString() << ": the GUID of Templates/Blank/Content/" << relative.CStr()
			<< ".meta";
		EXPECT_EQ(FStringView(material->Asset.Path), FString::Format("/Project/{}", relative).View());
	}
	const reflect::TypeId table = reflect::core_types::Get().DataTable;
	// Whether Node is the reference of Material, written as the upgrader writes it.
	const auto isReferenceOf = [] (reflect::HDataNode Node, const SBlankMaterial& Material)
	{
		return Node.IsMap() && Node.GetCount() == 2u
			&& Node.FindChild("$asset").GetText() == Material.Asset.Guid.ToString().View()
			&& Node.FindChild("path").GetText() == FStringView(Material.Asset.Path);
	};

	{
		SCOPED_TRACE("each name, a row that leaves the field out, a reference and a null");
		reflect::CDataTreeEdit edit = EditOf(FString::Format(
			"$type: frt.DataTable\n"
			"$rowType: Blank.ShapeRow\n"
			"Rows:\n"
			"  A: {{ Material: Floor }}\n"
			"  B: {{ Material: Shape }}\n"
			"  C: {{ Material: Light }}\n"
			"  D: {{ Mesh: Grid }}\n"
			"  E: {{ Material: {{ $asset: {}, path: {} }} }}\n"
			"  F: {{ Material: ~ }}\n",
			FloorMaterial.Asset.Guid.ToString(), FStringView(FloorMaterial.Asset.Path)).View());
		const reflect::SUpgradeResult result =
			reflect::RunUpgraders(table, edit, reflect::SUpgradeOptions { nullptr, "/Project/Data/BlankShapes.frt" });
		EXPECT_TRUE(result.bOk);
		EXPECT_TRUE(result.bUpgraded);
		EXPECT_EQ(result.FromVersion, 1u);
		EXPECT_EQ(result.ToVersion, 2u);
		EXPECT_TRUE(result.Diagnostics.empty()) << Describe(result.Diagnostics).CStr();
		const reflect::CDataTree upgraded = edit.Finish();
		EXPECT_EQ(upgraded.Find("$rowVersion").GetText(), "2");
		EXPECT_TRUE(isReferenceOf(upgraded.Find("Rows.A.Material"), FloorMaterial)) << "Floor";
		EXPECT_TRUE(isReferenceOf(upgraded.Find("Rows.B.Material"), ShapeMaterial)) << "Shape";
		EXPECT_TRUE(isReferenceOf(upgraded.Find("Rows.C.Material"), LightMaterial)) << "Light";
		EXPECT_TRUE(isReferenceOf(upgraded.Find("Rows.D.Material"), ShapeMaterial))
			<< "a row that left Material out had version 1's default, Shape";
		EXPECT_EQ(upgraded.Find("Rows.D.Mesh").GetText(), "Grid");
		EXPECT_TRUE(isReferenceOf(upgraded.Find("Rows.E.Material"), FloorMaterial))
			<< "a reference map is left as written";
		EXPECT_TRUE(upgraded.Find("Rows.F.Material").IsNull()) << "a null is left as written";
	}
	{
		SCOPED_TRACE("Defaults that name a material, and rows that take it");
		reflect::CDataTreeEdit edit = EditOf(
			"$type: frt.DataTable\n"
			"$rowType: Blank.ShapeRow\n"
			"Defaults: { Material: Light }\n"
			"Rows:\n"
			"  A: { Mesh: Sphere }\n"
			"  B: { Material: Floor }\n");
		const reflect::SUpgradeResult result = reflect::RunUpgraders(table, edit);
		EXPECT_TRUE(result.bOk && result.Diagnostics.empty()) << Describe(result.Diagnostics).CStr();
		const reflect::CDataTree upgraded = edit.Finish();
		EXPECT_TRUE(isReferenceOf(upgraded.Find("Defaults.Material"), LightMaterial));
		EXPECT_FALSE(upgraded.Find("Rows.A").FindChild("Material").IsValid())
			<< "the row still takes the Defaults' material";
		EXPECT_TRUE(isReferenceOf(upgraded.Find("Rows.B.Material"), FloorMaterial));
	}
	{
		SCOPED_TRACE("Defaults that leave the material out");
		reflect::CDataTreeEdit edit = EditOf(
			"$type: frt.DataTable\n"
			"$rowType: Blank.ShapeRow\n"
			"Defaults: { Mesh: Grid }\n"
			"Rows:\n"
			"  A: { Width: 2 }\n");
		const reflect::SUpgradeResult result = reflect::RunUpgraders(table, edit);
		EXPECT_TRUE(result.bOk && result.Diagnostics.empty()) << Describe(result.Diagnostics).CStr();
		const reflect::CDataTree upgraded = edit.Finish();
		EXPECT_FALSE(upgraded.Find("Defaults").FindChild("Material").IsValid()) << "the Defaults stay as written";
		EXPECT_TRUE(isReferenceOf(upgraded.Find("Rows.A.Material"), ShapeMaterial))
			<< "the row had version 1's default, Shape";
	}
	{
		SCOPED_TRACE("the committed version-1 table through the one document writer");
		reflect::CDataTreeEdit edit = EditOf(FStringView(VersionOneShapes));
		const reflect::SUpgradeResult result = reflect::RunUpgraders(table, edit);
		ASSERT_TRUE(result.bOk && result.Diagnostics.empty()) << Describe(result.Diagnostics).CStr();
		FString written;
		SDiagnostic error;
		ASSERT_TRUE(reflect::EmitDocument(edit.Finish(), table, written, &error)) << error.Message.CStr();
		EXPECT_EQ(written.View(), FStringView(VersionTwoShapes)) << written.CStr();
		reflect::CDataTree current;
		ASSERT_TRUE(reflect::ParseYaml(FStringView(VersionTwoShapes), current, &error)) << error.Message.CStr();
		EXPECT_FALSE(reflect::NeedsUpgraders(table, current.GetRoot())) << "version 2 is read as it is";
	}
}

// A table written at version 1 (Blank's BlankShapes.frt as committed before R9c) is read through the upgrader as the world
// BASE built, materials included: built into a DDC and loaded through a dev stage, then cooked loose and loaded through a
// cooked stage, as the committed documents are (see the file comment).
TEST(BlankDataTest, AVersionOneShapesTableLoadsThroughTheUpgraderAsBasesWorldFromTheDdcAndAgainFromALooseCook)
{
#if FRT_WITH_DEV_TOOLS
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types(
		{ test::TypeDescOf<SBlankSceneData>(), test::TypeDescOf<SBlankShapeRow>() }, BlankModule);
	ASSERT_TRUE(types.IsRegistered()) << FString(reflect::CTypeRegistry::Get().GetLastErrorText()).CStr();
	const SBlankProject project("Blank v1 дані");
	ASSERT_TRUE(project.bWritten) << "Blank's content copied into " << FString::FromPath(project.Tree.Root).CStr();
	const std::filesystem::path shapes = project.Tree.ProjectContent() / "Data" / "BlankShapes.frt";
	ASSERT_TRUE(platform::WriteFileBytes(shapes, FStringView(VersionOneShapes).AsBytes()))
		<< FString::FromPath(shapes).CStr();

	ExpectTheBaseWorldFromTheDdcAndALooseCook(project);
#else
	GTEST_SKIP() << "this build has no dev pipeline to build or cook Blank's documents";
#endif
}

// A Material name version 1's enum did not have (which was DATA004 then) is left as written by the upgrader, and the
// field, a reference since version 2, cannot hold it: Analyze reports DATA009 at that row's Material, an error, and gives
// it no edge, while the rows that name the three materials keep theirs.
TEST(BlankDataTest, AMaterialNameVersionOneDidNotHaveIsAValueTheReferenceCannotHold)
{
#if FRT_WITH_DEV_TOOLS
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types(
		{ test::TypeDescOf<SBlankSceneData>(), test::TypeDescOf<SBlankShapeRow>() }, BlankModule);
	ASSERT_TRUE(types.IsRegistered()) << FString(reflect::CTypeRegistry::Get().GetLastErrorText()).CStr();
	const SBlankProject project("Blank wood");
	ASSERT_TRUE(project.bWritten);
	const FString text = FString(FStringView(VersionOneShapes)).Replace(
		"    Material: Shape\n    Translation: [ -1.5, 0.5, 0 ]\n",
		"    Material: Wood\n    Translation: [ -1.5, 0.5, 0 ]\n");
	ASSERT_NE(text.View(), FStringView(VersionOneShapes)) << "the Cube row names Wood";
	ASSERT_TRUE(
		platform::WriteFileBytes(project.Tree.ProjectContent() / "Data" / "BlankShapes.frt", text.View().AsBytes()));

	const SAnalyzeResult result = test::importers::AnalyzeAt(*project.Mounts, "/Project/Data/BlankShapes.frt");
	std::vector<const SDiagnostic*> data009;
	for (const SDiagnostic& diagnostic : result.Diagnostics)
	{
		if (diagnostic.Code == Data009)
		{
			data009.push_back(&diagnostic);
		}
	}
	ASSERT_EQ(data009.size(), 1u) << Describe(result.Diagnostics).CStr();
	EXPECT_EQ(data009[0]->Severity, ESeverity::Error);
	EXPECT_EQ(data009[0]->FieldPath, "Rows.Cube.Material");
	EXPECT_TRUE(data009[0]->Message.Contains("Wood")) << data009[0]->Message.CStr();
	uint32 materialEdges = 0u;
	for (const SEdgeDecl& edge : result.Edges)
	{
		for (const SBlankMaterial* material : BlankMaterials)
		{
			materialEdges += edge.Target.Guid == material->Asset.Guid ? 1u : 0u;
		}
	}
	EXPECT_EQ(materialEdges, 3u) << "Floor's, Light's and the Sphere's edges; none for the Cube";
#else
	GTEST_SKIP() << "this build has no dev pipeline to analyze Blank's documents";
#endif
}
