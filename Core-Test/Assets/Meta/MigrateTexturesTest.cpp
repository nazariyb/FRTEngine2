// `migrate texture-colorspaces` (Assets/Meta/MigrateTextures.h; AssetManager-Design §14.2, §14.8 step 4; M8 decisions
// 26-28; piece T8), in process over small projects through a real registry opened as `migrate` opens it (a writer with the
// recording provider, Git's or none, or for a dry run a reader). Invariants:
// - one space per texture: the meta's Settings.ColorSpace is written only where the effective space differs (a Normal and
//   a Linear use write `SettingsVersion: 1` and the override; an Srgb use, the rules' space, writes nothing), and
//   occlusion, which has no slot, decides nothing;
// - a texture used in two or more spaces gets Settings.Variants (the other spaces, enum order), its main space the
//   effective one if used (even when another space is used more), else the most used, ties Srgb, Linear, Normal (Srgb
//   before Linear, Linear before Normal); each document field that used a non-main space
//   is rewritten to claim `sub: "variant:<Space>"` (and nothing else of the document changes), and the registry then holds
//   that variant;
// - the uses are each document's effective tree: a field a `base:` decides counts for the base and for every document
//   that inherits it, and a recorded default is no use for a leaf the material's `base:` chain decides;
// - a recorded default string is a use (a model material whose document decides only albedo, its recorded default naming
//   a normal map: Skull) and a leaf the document decides, null included, is none; a material the recording names but no
//   record holds (`-`) leaves every leaf to the default. Recordings are optional for a root with a glTF model;
// - the slots of glTF materials with builds decide their textures' spaces (M9a decision 41), including URI escape
//   decoding when the as-written probe finds no texture. A glTF that fails to parse is refused and leaves the step
//   unrecorded. A slot takes the image Assimp imports (a KHR_texture_basisu source when the glTF lists the extension in
//   extensionsUsed). A model material ends a document's `base:` chain, decides every leaf for recorded defaults, and
//   contributes its slots once for the model;
// - a root whose Schemas/Migrations.yml does not record material-refs, or that holds a REF007, is refused writing nothing;
// - a mismatch the plan check finds (its test seam) aborts the root before any write: no byte or modification time moves;
// - `--dry-run` writes nothing (bytes and times) and prints the plan; a second run changes no byte or time and reports 0
//   files; the metas and documents go through the VCS provider as one operation (one CheckOut naming every file); the
//   dispatcher records `texture-colorspaces` in the ledger; Git's provider and none write the same;
// - `migrate --all --dry-run` over a root whose ledger lacks material-refs, and in which material-refs and documents would
//   change nothing, previews the step over the ledger those steps would record, exactly as the run then goes, while a dry
//   run of the step alone still refuses.
// The temporary trees hold at most twenty files and have non-ASCII names. Dev only: the migration and the
// recording reader are dev tools (Release has no AssetTool), so the cases skip in Release.
#include <gtest/gtest.h>

#include "TestCommon.h"

#if FRT_WITH_DEV_TOOLS
#include <algorithm>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <system_error>
#include <utility>
#include <vector>

#include "../Importers/ImporterTestUtils.h"
#include "../Rules/RulesTestUtils.h"
#include "../Vcs/GitTestUtils.h"
#include "Assets/Vcs/RecordingVcsProvider.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaVerbs.h"
#include "Assets/Meta/MigrateTextures.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/GitVcsProvider.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialUseReader.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/DataTreeYaml.h"
#include "Text/JsonWriter.h"

using namespace frt;
using namespace frt::assets;
using frt::test::CRecordingVcsProvider;
using frt::test::rules::CRulesTree;


namespace
{
constexpr FStringLiteral ModelGuid = "9c0c2d3e4f5a46b7889900aabbccdd21";
constexpr FStringLiteral Salt = "Кольори";
constexpr FStringLiteral RockGuid = "7a0c2d3e4f5a46b7889900aabbccdd01";
constexpr FStringLiteral NormalGuid = "7a0c2d3e4f5a46b7889900aabbccdd02";
constexpr FStringLiteral RoughGuid = "7a0c2d3e4f5a46b7889900aabbccdd03";
constexpr FStringLiteral AoGuid = "7a0c2d3e4f5a46b7889900aabbccdd04";
constexpr FStringLiteral SharedGuid = "7a0c2d3e4f5a46b7889900aabbccdd05";
constexpr FStringLiteral MostGuid = "7a0c2d3e4f5a46b7889900aabbccdd06";
constexpr FStringLiteral TieGuid = "7a0c2d3e4f5a46b7889900aabbccdd07";
constexpr FStringLiteral MaterialGuids[] = {
	"8b0c2d3e4f5a46b7889900aabbccdd11", "8b0c2d3e4f5a46b7889900aabbccdd12", "8b0c2d3e4f5a46b7889900aabbccdd13",
	"8b0c2d3e4f5a46b7889900aabbccdd14", "8b0c2d3e4f5a46b7889900aabbccdd15", "8b0c2d3e4f5a46b7889900aabbccdd16"
};

// A PNG's header as stb_image's info reads it; Size makes the bytes differ.
FString MakePng (uint32 Size)
{
	std::vector<uint8> png = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	const auto u32 = [&] (uint32 Value)
	{
		png.insert(png.end(), { uint8(Value >> 24u), uint8(Value >> 16u), uint8(Value >> 8u), uint8(Value) });
	};
	u32(13u);
	png.insert(png.end(), { 'I', 'H', 'D', 'R' });
	u32(Size);
	u32(Size);
	png.insert(png.end(), { 8u, 6u, 0u, 0u, 0u });
	u32(0u);
	for (const char* type : { "IDAT", "IEND" })
	{
		u32(0u);
		png.insert(png.end(), type, type + 4);
		u32(0u);
	}
	return FString(FStringView(reinterpret_cast<const char*>(png.data()), static_cast<uint32>(png.size())));
}

FString ReadText (const std::filesystem::path& Path)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(Path);
	return bytes.has_value()
		? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
		: FString();
}


// Every file below Root but its Local/ (the writer's journal, the registry's state): its bytes and modification time.
struct SFileState
{
	std::vector<uint8> Bytes;
	std::filesystem::file_time_type Time;

	[[nodiscard]] bool operator== (const SFileState& Other) const = default;
};


std::map<std::filesystem::path, SFileState> SnapshotFiles (const std::filesystem::path& Root)
{
	std::map<std::filesystem::path, SFileState> files;
	std::error_code ec;
	for (const std::filesystem::directory_entry& entry : std::filesystem::recursive_directory_iterator(Root, ec))
	{
		const std::filesystem::path relative = entry.path().lexically_relative(Root);
		if (entry.is_regular_file(ec) && !relative.empty() && *relative.begin() != FStringView("Local").ToPath()
			&& *relative.begin() != FStringView(".git").ToPath())
		{
			SFileState& state = files[entry.path()];
			state.Bytes = platform::ReadFileBytesUncached(entry.path()).value_or(std::vector<uint8> {});
			state.Time = entry.last_write_time(ec);
		}
	}
	return files;
}

// `{ $asset: <Guid>, path: /Project/<Relative> }`, a reference as `migrate material-refs` writes one.
FString Ref (FStringView Guid, FStringView Relative)
{
	return FString::Format("{{ $asset: {}, path: /Project/{} }}", Guid, Relative);
}

// A canonical frt.Material document holding Body (its keys in the type's order).
FString Material (FStringView Body)
{
	return FString::Format("$type: frt.Material\n$version: 4\n{}", Body);
}

// The meta `migrate texture-colorspaces` writes: the GUID, then the settings it sets.
FString MetaWith (FStringView Guid, FStringView Settings)
{
	return FString::Format("FormatVersion: 1\nGuid: {}\nSettingsVersion: 1\nSettings:\n{}", Guid, Settings);
}


/**
 * A project whose Content holds textures and materials a test adds, and whose Schemas/Migrations.yml records the M7
 * steps (metas, material-refs, documents by its parts) unless a test writes another.
 */
class CTextureProject
{
public:
	explicit CTextureProject (FStringView Name)
		: Tree(Name)
	{
		WriteLedger({ "documents.input", "documents.material", "material-refs", "metas" });
	}

	[[nodiscard]] std::filesystem::path Root () const { return Tree.Tree.ProjectDir(); }
	[[nodiscard]] std::filesystem::path Content () const { return Tree.Tree.ProjectContent(); }
	[[nodiscard]] std::filesystem::path Abs (FStringView Relative) const { return Content() / Relative.ToPath(); }

	void Write (FStringView Relative, FStringView Bytes) const { test::rules::WriteFile(Abs(Relative), Bytes); }

	void WriteAsset (FStringView Relative, FStringView Bytes, FStringView Guid, FStringView MetaRest = {}) const
	{
		Write(Relative, Bytes);
		Write(FString::Format("{}.meta", Relative), FString::Format("FormatVersion: 1\nGuid: {}\n{}", Guid, MetaRest));
	}

	void WriteTexture (FStringView Relative, FStringView Guid, uint32 Size) const
	{
		WriteAsset(Relative, MakePng(Size), Guid);
	}

	void WriteLedger (std::initializer_list<FStringView> Steps) const
	{
		std::vector<FString> names;
		for (const FStringView step : Steps)
		{
			names.emplace_back(step);
		}
		FString text;
		ASSERT_TRUE(EmitMigrations(names, text));
		test::rules::WriteFile(GetMigrationsPath(Root()), text);
	}

	[[nodiscard]] FString Read (FStringView Relative) const { return ReadText(Abs(Relative)); }
	[[nodiscard]] FString ReadMeta (FStringView Relative) const { return Read(FString::Format("{}.meta", Relative)); }

	CRulesTree Tree;
};


jobs::SWorkerPoolDesc MakePoolDesc ()
{
	jobs::SWorkerPoolDesc desc;
	desc.ThreadCount = 2u;
	desc.Name = "Migrate Textures Test";
	return desc;
}


class CCollectedOutput final : public IMigrateOutput
{
public:
	virtual void Print (FStringView Line) override { Lines.emplace_back(Line); }
	virtual void PrintJson (const json::CJsonObject& Object) override { Json.push_back(Object.ToString()); }
	virtual void PrintError (FStringView Line) override { Errors.emplace_back(Line); }

	[[nodiscard]] bool Has (FStringView Text) const
	{
		return std::any_of(Lines.begin(), Lines.end(), [&] (const FString& Line) { return Line.Contains(Text); });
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
 * The registry `migrate` opens in AssetTool: a lifecycle of its own with a provider on /Project (the recording one unless a
 * test gives another; bNone: none), the project salt, a writer that repairs, or for a dry run a reader that writes nothing.
 */
class CMigrateRig
{
public:
	CMigrateRig (const CTextureProject& Project, bool bWriter, IVcsProvider* Provider = nullptr, bool bNone = false)
		: CMigrateRig(Project.Tree.Resolve(), Project.Root(), bWriter, Provider, bNone)
	{}

	CMigrateRig (
		CMountTable Mounts,
		const std::filesystem::path& ProjectRoot,
		bool bWriter,
		IVcsProvider* Provider = nullptr,
		bool bNone = false)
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
		bOpened = Registry->WaitForInitialScan(60.0);
		bDryRun = !bWriter;
	}

	~CMigrateRig () { Registry->ShutDown(); }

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
		context.Writer =
			Registry->GetRepairs() != nullptr ? Registry->GetRepairs()->GetWriterOf(ProjectMountId) : nullptr;
		context.bDryRun = bDryRun;
		context.MaterialUseFiles = Uses;
		context.Output = &Output;
		return context;
	}

	[[nodiscard]] SMigrateResult Run (std::span<const std::filesystem::path> Uses = {})
	{
		return MigrateTextureColorSpaces(Context(Uses));
	}

	// The spaces the texture at MountPath is built in now, as the registry's rules and its meta on disk give them.
	[[nodiscard]] std::optional<STextureSpaces> Spaces (FStringView MountPath) const
	{
		const CRegistryView& view = Registry->Live();
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		SAssetData data;
		if (!record.has_value() || !view.GetRecord(*record, data))
		{
			return std::nullopt;
		}
		SMetaParseResult meta;
		ParseMeta(ReadText(*Desc.Mounts->FromMountPath(FString::Format("{}.meta", MountPath))), meta);
		return ResolveTextureSpaces(Registry->GetRules(), MountPath, data.Type, &meta.Meta);
	}

	// Whether the registry holds the record of Guid's sub-asset Label ("variant:Linear").
	[[nodiscard]] bool HasSubAsset (FStringView Guid, FStringView Label) const
	{
		return Registry->Live().Find(SAssetId { *SGuid::Parse(Guid), MakeSubId(Label) }).has_value();
	}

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


// One triangle uses material 0. The caller supplies the images, textures and material declarations.
void WriteGltf (const CTextureProject& Project, FStringView Declarations)
{
	FString json = R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],
		"meshes":[{"primitives":[{"attributes":{"POSITION":0},"material":0}]}],
		"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]}],
		"bufferViews":[{"buffer":0,"byteLength":36}],"buffers":[{"byteLength":36,"uri":"Skull.bin"}],)";
	json += Declarations;
	json += '}';
	Project.WriteAsset("Models/Skull/Skull.gltf", json, ModelGuid);
	const float positions[] = { 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f };
	static_assert(sizeof(positions) == 36u);
	Project.Write("Models/Skull/Skull.bin", FStringView(reinterpret_cast<const char*>(positions), sizeof(positions)));
}

// What a result says, for failure messages.
FString Describe (const SMigrateResult& Result)
{
	FString text =
		FString::Format("changed {}, complete {}, error '{}'", Result.Changed, Result.bComplete, Result.Error);
	for (const FString& refused : Result.Refused)
	{
		text += FString::Format("\n  refused {}", refused);
	}
	for (const SDiagnostic& problem : Result.Problems)
	{
		text += FString::Format(
			"\n  [{}] {} {}: {}", FormatDiagnosticCode(problem.Code), problem.Subject, problem.FieldPath,
			problem.Message);
	}
	return text;
}

// A recording (format v1) of one use: the material Guid (empty: `-`) requested at MaterialPath by the Skull model, with Default.
std::filesystem::path WriteRecording (
	const CTextureProject& Project,
	FStringView Name,
	FStringView Guid,
	FStringView MaterialPath,
	const graphics::SMaterialFields& Default)
{
	graphics::SMaterialUse use;
	use.Guid = Guid.IsEmpty() ? SGuid {} : *SGuid::Parse(Guid);
	use.MaterialPath = FString(MaterialPath);
	use.ModelPath = FString("/Project/Models/Skull/Skull.gltf");
	use.AssimpIndex = 0u;
	use.Default = graphics::FormatMaterialDefault(Default);
	use.DefaultHash = hash::Xxh3_64(use.Default.View());
	const graphics::SMaterialUse uses[] = { use };
	const std::filesystem::path file = Project.Tree.Tree.Root / Name.ToPath();
	test::rules::WriteFile(file, graphics::FormatMaterialUses(uses));
	return file;
}

// The reference a document's field holds, as the registry and the Material builder read it.
SArchiveRef ReadField (FStringView Document, FStringView Field)
{
	reflect::CDataTree tree;
	EXPECT_TRUE(reflect::ParseYaml(Document, tree));
	SArchiveRef reference;
	EXPECT_TRUE(reflect::ReadAssetRefNode(tree.GetRoot().Find(Field), reference)) << Field.ToStdString();
	return reference;
}


// The plan check's seam on for one texture, off again on every way out.
class CScopedMismatch
{
public:
	explicit CScopedMismatch (FStringView MountPath) { SetTextureColorSpaceMismatchForTest(MountPath); }
	~CScopedMismatch () { SetTextureColorSpaceMismatchForTest({}); }
	CScopedMismatch (const CScopedMismatch&) = delete;
	CScopedMismatch& operator= (const CScopedMismatch&) = delete;
};


// The one-space project: a rock (albedo), a normal map (normal, and occlusion elsewhere), a roughness map (metallic-
// roughness) and an occlusion map used only as occlusion.
void WriteOneSpaceProject (const CTextureProject& Project)
{
	Project.WriteTexture("Textures/Камінь.png", RockGuid, 4u);
	Project.WriteTexture("Textures/Нормаль.png", NormalGuid, 5u);
	Project.WriteTexture("Textures/Шорсткість.png", RoughGuid, 6u);
	Project.WriteTexture("Textures/Тінь.png", AoGuid, 7u);
	Project.WriteAsset(
		"Materials/Стіна.frt",
		Material(FString::Format(
			"albedo:\n  texture: {}\nmetallicRoughnessTexture: {}\nnormal:\n  texture: {}\n"
			"occlusion:\n  texture: {}\n",
			Ref(RockGuid, "Textures/Камінь.png"), Ref(RoughGuid, "Textures/Шорсткість.png"),
			Ref(NormalGuid, "Textures/Нормаль.png"), Ref(AoGuid, "Textures/Тінь.png"))),
		MaterialGuids[0]);
	Project.WriteAsset(
		"Materials/Підлога.frt",
		Material(FString::Format("occlusion:\n  texture: {}\n", Ref(NormalGuid, "Textures/Нормаль.png"))),
		MaterialGuids[1]);
}
}


// One space per texture: the Normal and Linear uses write their metas' ColorSpace (SettingsVersion 1 with the new Settings),
// the Srgb use (the rules' space) and the occlusion-only texture write nothing (bytes and times), both metas go through one
// CheckOut, and the registry then resolves each texture's new space. A second run, in a new registry as a new AssetTool run
// opens one, changes no byte or time and reports 0 files.
TEST(MigrateTextures, OneSpacePerTextureWritesTheOverrideOnlyWhereTheEffectiveSpaceDiffersAndOcclusionDecidesNothing)
{
	CTextureProject project("Один простір");
	WriteOneSpaceProject(project);
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	{
		CMigrateRig rig(project, true);
		ASSERT_TRUE(rig.bOpened);
		const SMigrateResult result = rig.Run();
		EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 2u) << Describe(result).CStr();
		EXPECT_EQ(project.ReadMeta("Textures/Нормаль.png"), MetaWith(NormalGuid, "  ColorSpace: Normal\n"));
		EXPECT_EQ(project.ReadMeta("Textures/Шорсткість.png"), MetaWith(RoughGuid, "  ColorSpace: Linear\n"));
		const std::map<std::filesystem::path, SFileState> after = SnapshotFiles(project.Root());
		for (const FStringView unchanged : {
			FStringView("Textures/Камінь.png.meta"), FStringView("Textures/Тінь.png.meta"),
			FStringView("Materials/Стіна.frt"), FStringView("Materials/Підлога.frt")
		})
		{
			EXPECT_TRUE(after.at(project.Abs(unchanged)) == before.at(project.Abs(unchanged)))
				<< unchanged.ToStdString();
		}
		// One op: one CheckOut naming each meta with its texture, as the writer pairs them.
		const std::vector<CRecordingVcsProvider::SCall> writes = rig.Vcs.GetWriteCalls();
		ASSERT_EQ(writes.size(), 1u) << "one op";
		EXPECT_EQ(writes[0].Name, "CheckOut");
		EXPECT_EQ(writes[0].Files.size(), 4u);
		for (const FStringView file : { FStringView("Нормаль.png.meta"), FStringView("Шорсткість.png.meta") })
		{
			EXPECT_TRUE(std::any_of(writes[0].Files.begin(), writes[0].Files.end(), [&] (const FString& Written)
			{
				return Written.EndsWith(file);
			})) << file.ToStdString();
		}
		EXPECT_TRUE(rig.Output.Has(
			"wrote  /Project/Textures/Нормаль.png.meta (ColorSpace Srgb -> Normal; used as Normal by 1 field(s), 0 default(s) and 0 glTF slot(s))"))
			<< rig.Output.Joined().CStr();
		EXPECT_TRUE(
			rig.Output.Has("3 used texture(s): 2 meta(s) and 0 document(s) written, 1 already as their uses need"))
			<< rig.Output.Joined().CStr();
		ASSERT_EQ(rig.Output.Json.size(), 2u);
		EXPECT_TRUE(
			rig.Output.Json[0].Contains("\"kind\":\"texture\"")
			&& rig.Output.Json[0].Contains("\"colorSpace\":\"Normal\"")
			&& rig.Output.Json[0].Contains("\"dryRun\":false"))
			<< rig.Output.Json[0].CStr();
		const std::optional<STextureSpaces> normal = rig.Spaces("/Project/Textures/Нормаль.png");
		ASSERT_TRUE(normal.has_value());
		EXPECT_EQ(normal->Main, ETextureColorSpace::Normal);
		EXPECT_TRUE(normal->Variants.empty());
	}
	const std::map<std::filesystem::path, SFileState> migrated = SnapshotFiles(project.Root());
	CMigrateRig again(project, true);
	ASSERT_TRUE(again.bOpened);
	const SMigrateResult second = again.Run();
	EXPECT_TRUE(second.bComplete) << Describe(second).CStr();
	EXPECT_EQ(second.Changed, 0u);
	EXPECT_TRUE(again.Vcs.GetWriteCalls().empty());
	EXPECT_TRUE(again.Output.Has("0 meta(s) and 0 document(s) written")) << again.Output.Joined().CStr();
	EXPECT_EQ(SnapshotFiles(project.Root()), migrated) << "a second run writes nothing";
}

// Two or more spaces: Settings.Variants lists the others, the main space is the effective one if used (the shared map:
// Srgb), else the most used (Linear twice over Normal once), ties Srgb, Linear, Normal (Linear and Normal once each: Linear);
// each field that used a non-main space now claims its variant and nothing else of its document changed; the metas and the
// documents went through one CheckOut; the registry holds the variants. A second run changes nothing.
TEST(MigrateTextures, ATextureUsedInTwoSpacesGetsVariantsAndItsNonMainFieldsClaimThem)
{
	CTextureProject project("Два простори");
	project.WriteTexture("Textures/Спільна.png", SharedGuid, 4u);
	project.WriteTexture("Textures/Найчастіша.png", MostGuid, 5u);
	project.WriteTexture("Textures/Нічия.png", TieGuid, 6u);
	const FString paint =
		Material(FString::Format("albedo:\n  texture: {}\n", Ref(SharedGuid, "Textures/Спільна.png")));
	const FString rough =
		Material(FString::Format("metallicRoughnessTexture: {}\n", Ref(SharedGuid, "Textures/Спільна.png")));
	const FString rough2 = Material(FString::Format(
		"metallicRoughnessTexture: {}\nnormal:\n  texture: {}\n", Ref(MostGuid, "Textures/Найчастіша.png"),
		Ref(TieGuid, "Textures/Нічия.png")));
	const FString rough3 =
		Material(FString::Format("metallicRoughnessTexture: {}\n", Ref(MostGuid, "Textures/Найчастіша.png")));
	const FString bumpy = Material(FString::Format(
		"metallicRoughnessTexture: {}\nnormal:\n  texture: {}\n", Ref(TieGuid, "Textures/Нічия.png"),
		Ref(MostGuid, "Textures/Найчастіша.png")));
	project.WriteAsset("Materials/Фарба.frt", paint, MaterialGuids[0]);
	project.WriteAsset("Materials/Шорстка.frt", rough, MaterialGuids[1]);
	project.WriteAsset("Materials/Шорстка2.frt", rough2, MaterialGuids[2]);
	project.WriteAsset("Materials/Шорстка3.frt", rough3, MaterialGuids[3]);
	project.WriteAsset("Materials/Горбата.frt", bumpy, MaterialGuids[4]);
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	{
		CMigrateRig rig(project, true);
		ASSERT_TRUE(rig.bOpened);
		const SMigrateResult result = rig.Run();
		EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 6u) << "three metas and three documents: " << Describe(result).CStr();
		EXPECT_EQ(project.ReadMeta("Textures/Спільна.png"), MetaWith(SharedGuid, "  Variants: Linear\n"));
		EXPECT_EQ(
			project.ReadMeta("Textures/Найчастіша.png"),
			MetaWith(MostGuid, "  ColorSpace: Linear\n  Variants: Normal\n"));
		EXPECT_EQ(
			project.ReadMeta("Textures/Нічия.png"), MetaWith(TieGuid, "  ColorSpace: Linear\n  Variants: Normal\n"));

		// The fields that used a non-main space claim its variant, with the hint as it was; nothing else changed.
		const FString variantLinear = FString::Format(
			"{{ $asset: {}, sub: \"variant:Linear\", path: /Project/Textures/Спільна.png }}", SharedGuid);
		EXPECT_EQ(
			project.Read("Materials/Шорстка.frt"),
			Material(FString::Format("metallicRoughnessTexture: {}\n", variantLinear)));
		EXPECT_EQ(
			project.Read("Materials/Шорстка2.frt"),
			rough2.Replace(
				Ref(TieGuid, "Textures/Нічия.png"),
				FString::Format(
					"{{ $asset: {}, sub: \"variant:Normal\", path: /Project/Textures/Нічия.png }}", TieGuid)));
		EXPECT_EQ(
			project.Read("Materials/Горбата.frt"),
			bumpy.Replace(
				Ref(MostGuid, "Textures/Найчастіша.png"),
				FString::Format(
					"{{ $asset: {}, sub: \"variant:Normal\", path: /Project/Textures/Найчастіша.png }}", MostGuid)));
		const SArchiveRef claim = ReadField(project.Read("Materials/Шорстка.frt"), "metallicRoughnessTexture");
		EXPECT_EQ(claim.Id.Guid.ToString(), SharedGuid);
		EXPECT_EQ(claim.Id.SubId, MakeSubId("variant:Linear"));
		const std::map<std::filesystem::path, SFileState> after = SnapshotFiles(project.Root());
		for (const FStringView unchanged :
			{ FStringView("Materials/Фарба.frt"), FStringView("Materials/Шорстка3.frt") })
		{
			EXPECT_TRUE(after.at(project.Abs(unchanged)) == before.at(project.Abs(unchanged)))
				<< unchanged.ToStdString();
		}

		// One operation through the provider: every meta and document in one CheckOut, each with its pair (a texture, a
		// document's meta), as the writer checks them out.
		const std::vector<CRecordingVcsProvider::SCall> writes = rig.Vcs.GetWriteCalls();
		ASSERT_EQ(writes.size(), 1u) << "one op";
		EXPECT_EQ(writes[0].Name, "CheckOut");
		EXPECT_EQ(writes[0].Files.size(), 12u);
		for (const FStringView file : {
			FStringView("Спільна.png.meta"), FStringView("Найчастіша.png.meta"), FStringView("Нічия.png.meta"),
			FStringView("Шорстка.frt"), FStringView("Шорстка2.frt"), FStringView("Горбата.frt")
		})
		{
			EXPECT_TRUE(std::any_of(writes[0].Files.begin(), writes[0].Files.end(), [&] (const FString& Written)
			{
				return Written.EndsWith(file);
			})) << file.ToStdString();
		}
		EXPECT_TRUE(
			rig.Output.Has("wrote  /Project/Materials/Шорстка.frt (metallicRoughnessTexture claims variant:Linear)"))
			<< rig.Output.Joined().CStr();
		EXPECT_TRUE(rig.Output.Has(
			"(ColorSpace Srgb -> Linear, Variants: Normal; used as Linear by 2 field(s), 0 default(s) and 0 glTF slot(s); Normal by 1 field(s)"))
			<< rig.Output.Joined().CStr();

		// The registry analyzed the metas again: the variants exist, and the spaces are the plan's.
		EXPECT_TRUE(rig.HasSubAsset(SharedGuid, "variant:Linear"));
		EXPECT_TRUE(rig.HasSubAsset(MostGuid, "variant:Normal"));
		EXPECT_TRUE(rig.HasSubAsset(TieGuid, "variant:Normal"));
		const std::optional<STextureSpaces> most = rig.Spaces("/Project/Textures/Найчастіша.png");
		ASSERT_TRUE(most.has_value());
		EXPECT_EQ(most->Main, ETextureColorSpace::Linear);
		EXPECT_EQ(most->Variants, (std::vector<ETextureColorSpace> { ETextureColorSpace::Normal }));
	}
	const std::map<std::filesystem::path, SFileState> migrated = SnapshotFiles(project.Root());
	CMigrateRig again(project, true);
	ASSERT_TRUE(again.bOpened);
	const SMigrateResult second = again.Run();
	EXPECT_TRUE(second.bComplete) << Describe(second).CStr();
	EXPECT_EQ(second.Changed, 0u) << Describe(second).CStr();
	EXPECT_TRUE(again.Vcs.GetWriteCalls().empty());
	EXPECT_EQ(SnapshotFiles(project.Root()), migrated) << "a second run writes nothing";
}

// The main space where the counts alone would choose another: a texture whose effective space (Srgb, the rules') is used
// once and Linear twice keeps Srgb as its main space (effective if used), and one whose effective space (Normal, its meta's)
// is unused and whose uses tie Srgb once and Linear once takes Srgb (the most used, ties Srgb first). Each gets
// `Variants: Linear`, and each field that used it as Linear now claims that variant.
TEST(MigrateTextures, TheMainSpaceIsTheEffectiveOneWhileUsedAndSrgbWinsATieOfTheMostUsed)
{
	CTextureProject project("Головний простір");
	project.WriteTexture("Textures/Ефективна.png", SharedGuid, 4u);
	project.WriteAsset(
		"Textures/Нормальна.png", MakePng(5u), TieGuid, "SettingsVersion: 1\nSettings:\n  ColorSpace: Normal\n");
	const FString both = Material(FString::Format(
		"albedo:\n  texture: {}\nmetallicRoughnessTexture: {}\n", Ref(SharedGuid, "Textures/Ефективна.png"),
		Ref(TieGuid, "Textures/Нормальна.png")));
	const FString swapped = Material(FString::Format(
		"albedo:\n  texture: {}\nmetallicRoughnessTexture: {}\n", Ref(TieGuid, "Textures/Нормальна.png"),
		Ref(SharedGuid, "Textures/Ефективна.png")));
	const FString rough =
		Material(FString::Format("metallicRoughnessTexture: {}\n", Ref(SharedGuid, "Textures/Ефективна.png")));
	project.WriteAsset("Materials/Обидві.frt", both, MaterialGuids[0]);
	project.WriteAsset("Materials/Навпаки.frt", swapped, MaterialGuids[1]);
	project.WriteAsset("Materials/Шорстка.frt", rough, MaterialGuids[2]);

	CMigrateRig rig(project, true);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Run();
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 5u) << "two metas and three documents: " << Describe(result).CStr();
	EXPECT_EQ(project.ReadMeta("Textures/Ефективна.png"), MetaWith(SharedGuid, "  Variants: Linear\n"))
		<< "Srgb used once beats Linear twice";
	EXPECT_EQ(project.ReadMeta("Textures/Нормальна.png"), MetaWith(TieGuid, "  ColorSpace: Srgb\n  Variants: Linear\n"))
		<< "Srgb before Linear";
	EXPECT_TRUE(rig.Output.Has(
		"Ефективна.png.meta (ColorSpace Srgb -> Srgb, Variants: Linear; used as Srgb by 1 field(s), 0 default(s) and 0 glTF slot(s); Linear by "
		"2 field(s), 0 default(s) and 0 glTF slot(s))"))
		<< rig.Output.Joined().CStr();
	EXPECT_TRUE(rig.Output.Has(
		"Нормальна.png.meta (ColorSpace Normal -> Srgb, Variants: Linear; used as Srgb by 1 field(s), 0 default(s) and 0 glTF slot(s); Linear by "
		"1 field(s), 0 default(s) and 0 glTF slot(s))"))
		<< rig.Output.Joined().CStr();

	// Every metallic-roughness field now claims its texture's Linear variant; the albedo fields keep the main asset.
	const auto variant = [] (FStringView Guid, FStringView Relative)
	{
		return FString::Format("{{ $asset: {}, sub: \"variant:Linear\", path: /Project/{} }}", Guid, Relative);
	};
	EXPECT_EQ(
		project.Read("Materials/Обидві.frt"),
		both.Replace(Ref(TieGuid, "Textures/Нормальна.png"), variant(TieGuid, "Textures/Нормальна.png")));
	EXPECT_EQ(
		project.Read("Materials/Навпаки.frt"),
		swapped.Replace(Ref(SharedGuid, "Textures/Ефективна.png"), variant(SharedGuid, "Textures/Ефективна.png")));
	EXPECT_EQ(
		project.Read("Materials/Шорстка.frt"),
		rough.Replace(Ref(SharedGuid, "Textures/Ефективна.png"), variant(SharedGuid, "Textures/Ефективна.png")));
	for (const FStringView guid : { FStringView(SharedGuid), FStringView(TieGuid) })
	{
		EXPECT_TRUE(rig.HasSubAsset(guid, "variant:Linear")) << guid.ToStdString();
	}
	const std::optional<STextureSpaces> tie = rig.Spaces("/Project/Textures/Нормальна.png");
	ASSERT_TRUE(tie.has_value());
	EXPECT_EQ(tie->Main, ETextureColorSpace::Srgb);
	EXPECT_EQ(tie->Variants, (std::vector<ETextureColorSpace> { ETextureColorSpace::Linear }));
}

// Skull: a model whose material document decides albedo (and metallic-roughness as null) and leaves normal to its caller's
// recorded default. Without --material-uses the glTF has no slots and the run writes nothing. With the recording the
// default's normal map is a Normal use (its meta written), the decided null and the
// occlusion default are no use (their metas unchanged), and a use whose material no record holds (`-`) leaves every leaf to
// its default (its roughness map a Linear use), read from a second recording file.
TEST(MigrateTextures, ARecordedDefaultStringDecidesATextureAndAGltfRootNeedsNoRecordings)
{
	CTextureProject project("Череп");
	project.Write("Models/Skull/Skull.gltf", "{\"asset\":{\"version\":\"2.0\"}}");
	project.Write("Models/Skull/Skull.gltf.meta", "FormatVersion: 1\nGuid: 9c0c2d3e4f5a46b7889900aabbccdd21\n");
	project.WriteTexture("Models/Skull/skull_albedo.png", RockGuid, 4u);
	project.WriteTexture("Models/Skull/skull_normal.png", NormalGuid, 5u);
	project.WriteTexture("Models/Skull/skull_mr.png", RoughGuid, 6u);
	project.WriteTexture("Models/Skull/skull_ao.png", AoGuid, 7u);
	project.WriteTexture("Models/Skull/skull_rough.png", MostGuid, 8u);
	project.WriteAsset(
		"Models/Skull/Skull_mat0.frt",
		Material(FString::Format(
			"albedo:\n  texture: {}\nmetallicRoughnessTexture: null\n",
			Ref(RockGuid, "Models/Skull/skull_albedo.png"))),
		MaterialGuids[0]);
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	{
		CMigrateRig rig(project, true);
		ASSERT_TRUE(rig.bOpened);
		const SMigrateResult result = rig.Run();
		EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 0u);
		EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
		EXPECT_EQ(SnapshotFiles(project.Root()), before);
	}

	graphics::SMaterialFields imported;
	imported.BaseColorTexturePath = "skull_albedo.png";
	imported.NormalTexturePath = "skull_normal.png";
	imported.MetallicRoughnessTexturePath = "skull_mr.png";
	imported.OcclusionTexturePath = "skull_ao.png";
	graphics::SMaterialFields lost;
	lost.MetallicRoughnessTexturePath = "skull_rough.png";
	const std::filesystem::path uses[] = {
		WriteRecording(
			project, "Skull-uses.txt", MaterialGuids[0], "/Project/Models/Skull/Skull_mat0.frtmat.yml", imported),
		WriteRecording(project, "Lost-uses.txt", {}, "/Project/Models/Skull/Lost_mat1.frtmat.yml", lost),
	};
	CMigrateRig rig(project, true);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Run(uses);
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 2u) << Describe(result).CStr();
	EXPECT_EQ(project.ReadMeta("Models/Skull/skull_normal.png"), MetaWith(NormalGuid, "  ColorSpace: Normal\n"));
	EXPECT_EQ(project.ReadMeta("Models/Skull/skull_rough.png"), MetaWith(MostGuid, "  ColorSpace: Linear\n"));
	const std::map<std::filesystem::path, SFileState> after = SnapshotFiles(project.Root());
	for (const FStringView unchanged : {
		FStringView("Models/Skull/skull_mr.png.meta"), FStringView("Models/Skull/skull_ao.png.meta"),
		FStringView("Models/Skull/skull_albedo.png.meta"), FStringView("Models/Skull/Skull_mat0.frt")
	})
	{
		EXPECT_TRUE(after.at(project.Abs(unchanged)) == before.at(project.Abs(unchanged))) << unchanged.ToStdString();
	}
	EXPECT_TRUE(rig.Output.Has(
		"uses from 1 material document(s) and the material slots of 1 glTF model(s) and the 2 use(s) recorded in 2 file(s) (--material-uses)"))
		<< rig.Output.Joined().CStr();
	EXPECT_TRUE(rig.Output.Has(
		"skull_normal.png.meta (ColorSpace Srgb -> Normal; used as Normal by 0 field(s), 1 default(s) and 0 glTF slot(s))"))
		<< rig.Output.Joined().CStr();
}

// M9a decision 41: without --material-uses a root with a glTF model is migrated from the slots of the glTF materials that have
// a build. The normal map in material 0's normal slot (its URI written with a %20 escape, so only the decoded probe finds
// the file) gets Normal and its metallic-roughness texture Linear; the base colour texture (the rules' Srgb), the occlusion
// texture (no slot) and the normal map of material 1, which no primitive uses so Assimp imports nothing of it, keep their
// metas (bytes and times). A second run changes nothing.
TEST(MigrateTextures, AGltfRootWithoutRecordingsIsMigratedFromTheGltfsMaterialSlots)
{
	CTextureProject project("Матеріали моделі");
	WriteGltf(project, R"("images":[{"uri":"Color.png"},{"uri":"Normal%20Map.png"},{"uri":"Surface.png"},
		{"uri":"Occlusion.png"},{"uri":"Unused.png"}],
		"textures":[{"source":0},{"source":1},{"source":2},{"source":3},{"source":4}],
		"materials":[{"pbrMetallicRoughness":{"baseColorTexture":{"index":0},"metallicRoughnessTexture":{"index":2}},
			"normalTexture":{"index":1},"occlusionTexture":{"index":3}},{"normalTexture":{"index":4}}])");
	project.WriteTexture("Models/Skull/Color.png", RockGuid, 4u);
	project.WriteTexture("Models/Skull/Normal Map.png", NormalGuid, 5u);
	project.WriteTexture("Models/Skull/Surface.png", RoughGuid, 6u);
	project.WriteTexture("Models/Skull/Occlusion.png", AoGuid, 7u);
	project.WriteTexture("Models/Skull/Unused.png", MostGuid, 8u);
	const auto before = SnapshotFiles(project.Root());
	{
		CMigrateRig rig(project, true);
		ASSERT_TRUE(rig.bOpened);
		const SMigrateResult result = rig.Run();
		EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 2u) << Describe(result).CStr();
		EXPECT_EQ(project.ReadMeta("Models/Skull/Normal Map.png"), MetaWith(NormalGuid, "  ColorSpace: Normal\n"));
		EXPECT_EQ(project.ReadMeta("Models/Skull/Surface.png"), MetaWith(RoughGuid, "  ColorSpace: Linear\n"));
		EXPECT_TRUE(
			rig.Output.Has("uses from 0 material document(s) and the material slots of 1 glTF model(s) "
				"(no --material-uses: no recorded default)"))
			<< rig.Output.Joined().CStr();
		EXPECT_TRUE(rig.Output.Has(
			"Normal Map.png.meta (ColorSpace Srgb -> Normal; used as Normal by 0 field(s), 0 default(s) and 1 glTF slot(s))"))
			<< rig.Output.Joined().CStr();
	}
	const auto after = SnapshotFiles(project.Root());
	for (const FStringView unchanged : {
		FStringView("Models/Skull/Color.png.meta"), FStringView("Models/Skull/Occlusion.png.meta"),
		FStringView("Models/Skull/Unused.png.meta")
	})
	{
		EXPECT_TRUE(after.at(project.Abs(unchanged)) == before.at(project.Abs(unchanged))) << unchanged.ToStdString();
	}
	CMigrateRig again(project, true);
	ASSERT_TRUE(again.bOpened);
	const SMigrateResult repeated = again.Run();
	EXPECT_TRUE(repeated.bComplete) << Describe(repeated).CStr();
	EXPECT_EQ(repeated.Changed, 0u) << Describe(repeated).CStr();
	EXPECT_TRUE(again.Vcs.GetWriteCalls().empty());
	EXPECT_EQ(SnapshotFiles(project.Root()), after);
}

// A registered glTF the step cannot read or parse hides its material slots, which may be the only uses of a texture: it is
// refused (an Error on its path, in Refused), so the dispatcher leaves texture-colorspaces unrecorded, while the readable
// model's normal map is still written. Before the fix it was a warning, the step complete and recorded.
TEST(MigrateTextures, AGltfThatDoesNotParseIsRefusedAndTheStepIsNotRecorded)
{
	CTextureProject project("Пошкоджена модель");
	WriteGltf(project, R"("images":[{"uri":"Normal.png"}],"textures":[{"source":0}],
		"materials":[{"normalTexture":{"index":0}}])");
	project.WriteTexture("Models/Skull/Normal.png", NormalGuid, 5u);
	// Analyze keeps the Model.Gltf record after a parse failure, so the malformed file is present from the initial scan.
	project.WriteAsset("Models/Broken.gltf", "{ \"asset\": ", "9c0c2d3e4f5a46b7889900aabbccdd22");
	const auto ledger = GetMigrationsPath(project.Root());
	const FString before = ReadText(ledger);

	CMigrateRig rig(project, true);
	ASSERT_TRUE(rig.bOpened);
	const FStringView brokenModel = "/Project/Models/Broken.gltf";
	const CRegistryView& view = rig.Registry->Live();
	const std::optional<SRecordId> record = view.FindByPath(brokenModel);
	ASSERT_TRUE(record.has_value());
	ASSERT_EQ(view.GetImporterName(*record), "Model.Gltf");
	const SMigratePlan plan = PlanMigrations("texture-colorspaces", project.Root());
	ASSERT_TRUE(plan.Error.IsEmpty() && plan.InternalError.IsEmpty() && plan.UsageError.IsEmpty())
		<< plan.Error.CStr() << plan.InternalError.CStr() << plan.UsageError.CStr();
	ASSERT_EQ(plan.Steps.size(), 1u);
	SMigrateResult result;
	EXPECT_FALSE(RunMigrations(
		plan.Steps, rig.Context(),
		[&] (const SMigrationStep&, const SMigrateResult& Result, const SMigrationStep*) { result = Result; }));
	EXPECT_EQ(result.Refused, (std::vector<FString> { FString(brokenModel) })) << Describe(result).CStr();
	EXPECT_TRUE(std::any_of(result.Problems.begin(), result.Problems.end(), [&] (const SDiagnostic& Problem)
	{
		return Problem.Severity == ESeverity::Error && Problem.Subject == brokenModel;
	})) << Describe(result).CStr();
	EXPECT_FALSE(result.bComplete) << Describe(result).CStr();
	EXPECT_FALSE(result.bRecorded);
	EXPECT_EQ(ReadText(ledger), before);
	EXPECT_EQ(result.Changed, 1u) << Describe(result).CStr();
	EXPECT_EQ(project.ReadMeta("Models/Skull/Normal.png"), MetaWith(NormalGuid, "  ColorSpace: Normal\n"));
}

// A texture with a KHR_texture_basisu source, in a glTF whose extensionsUsed lists the extension, is the basisu image for
// Assimp (Texture::Read, glTF2Asset.inl), so the built model material never claims the fallback PNG: the PNG is no use and
// its meta keeps its bytes and time. Without extensionsUsed Assimp ignores the extension, and the PNG is a Normal use.
// Before the fix the fallback was counted in both cases and became Normal.
TEST(MigrateTextures, AGltfSlotWhoseTextureHasABasisuImageCountsTheImageAssimpImports)
{
	CTextureProject project("Джерело текстури");
	const FStringView declarations = R"("images":[{"uri":"Fallback.png"},{"uri":"Normal.ktx2"}],
		"textures":[{"source":0,"extensions":{"KHR_texture_basisu":{"source":1}}}],
		"materials":[{"normalTexture":{"index":0}}])";
	WriteGltf(project, FString::Format("\"extensionsUsed\":[\"KHR_texture_basisu\"],{}", declarations));
	// The texture importer does not claim .ktx2, so only the fallback has a texture record the migration could use.
	project.WriteTexture("Models/Skull/Fallback.png", NormalGuid, 5u);
	const auto fallbackMeta = project.Abs("Models/Skull/Fallback.png.meta");
	const auto before = SnapshotFiles(project.Root());
	{
		CMigrateRig rig(project, true);
		ASSERT_TRUE(rig.bOpened);
		ASSERT_TRUE(rig.HasSubAsset(ModelGuid, "material:#0"));
		const SMigrateResult result = rig.Run();
		EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 0u) << Describe(result).CStr();
		EXPECT_FALSE(rig.Output.Has("glTF slot(s)")) << rig.Output.Joined().CStr();
	}
	const auto after = SnapshotFiles(project.Root());
	EXPECT_TRUE(after.at(fallbackMeta) == before.at(fallbackMeta));

	WriteGltf(project, declarations);
	CMigrateRig rig(project, true);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Run();
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 1u) << Describe(result).CStr();
	EXPECT_EQ(project.ReadMeta("Models/Skull/Fallback.png"), MetaWith(NormalGuid, "  ColorSpace: Normal\n"));
	EXPECT_TRUE(rig.Output.Has(
		"Fallback.png.meta (ColorSpace Srgb -> Normal; used as Normal by 0 field(s), 0 default(s) and 1 glTF slot(s))"))
		<< rig.Output.Joined().CStr();
}

// A document whose base: names a model's material (what `migrate model-materials` writes from M9a) reads without a
// chain warning: the model material ends the chain and decides every leaf (M9a decision 17), so the recorded default's
// metallic-roughness texture, a leaf the document leaves to its base, is no use (its meta unchanged), while the model's
// normal slot is counted once, for the model (Normal).
TEST(MigrateTextures, ADocumentWhoseBaseIsAModelsMaterialTakesEveryLeafFromIt)
{
	CTextureProject project("База моделі");
	WriteGltf(project, R"("images":[{"uri":"Normal Map.png"}],"textures":[{"source":0}],
		"materials":[{"normalTexture":{"index":0}}])");
	project.WriteTexture("Models/Skull/Normal Map.png", NormalGuid, 5u);
	project.WriteTexture("Models/Skull/Color.png", RockGuid, 4u);
	project.WriteTexture("Models/Skull/Surface.png", RoughGuid, 6u);
	project.WriteAsset(
		"Models/Skull/Skull_mat0.frt",
		Material(FString::Format(
			"base: {{ $asset: {}, sub: \"material:#0\", path: /Project/Models/Skull/Skull.gltf }}\n"
			"albedo:\n  texture: {}\n",
			ModelGuid, Ref(RockGuid, "Models/Skull/Color.png"))),
		MaterialGuids[0]);
	graphics::SMaterialFields defaults;
	defaults.MetallicRoughnessTexturePath = "Surface.png";
	const std::filesystem::path uses[] = {
		WriteRecording(project, "Skull-uses.txt", MaterialGuids[0], "/Project/Models/Skull/Skull_mat0.frt", defaults),
	};
	const auto before = SnapshotFiles(project.Root());
	CMigrateRig rig(project, true);
	ASSERT_TRUE(rig.bOpened);
	ASSERT_TRUE(rig.HasSubAsset(ModelGuid, "material:#0"));
	const SMigrateResult result = rig.Run(uses);
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 1u) << Describe(result).CStr();
	EXPECT_TRUE(std::none_of(result.Problems.begin(), result.Problems.end(), [] (const SDiagnostic& Problem)
	{
		return Problem.Message.Contains("base:");
	})) << Describe(result).CStr();
	EXPECT_EQ(project.ReadMeta("Models/Skull/Normal Map.png"), MetaWith(NormalGuid, "  ColorSpace: Normal\n"));
	EXPECT_TRUE(rig.Output.Has(
		"Normal Map.png.meta (ColorSpace Srgb -> Normal; used as Normal by 0 field(s), 0 default(s) and 1 glTF slot(s))"))
		<< rig.Output.Joined().CStr();
	const auto after = SnapshotFiles(project.Root());
	const auto surfaceMeta = project.Abs("Models/Skull/Surface.png.meta");
	EXPECT_TRUE(after.at(surfaceMeta) == before.at(surfaceMeta));
}

// Demo in place and read-only (a reader registry, a dry run, no recordings): its six glTF models are read from their JSON,
// and nothing is to write - C8 and the orchestrator's 504e51e set every non-Srgb space already (decision 41's expectation).
// The initial scan reads the Demo template in place, so this case may take more than two seconds.
TEST(MigrateTextures, DemosRunInPlaceIsReadOnlyAndWritesNothing)
{
	const auto root = paths::GetEngineDir() / "Templates" / "Demo";
	const auto ledger = GetMigrationsPath(root);
	const FString before = ReadText(ledger);
	ASSERT_FALSE(before.IsEmpty());
	CMigrateRig rig(test::importers::ResolveDemoMounts(), root, false, nullptr, true);
	ASSERT_TRUE(rig.bOpened);
	EXPECT_EQ(rig.Context().Writer, nullptr);
	const SMigrateResult result = rig.Run();
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 0u) << Describe(result).CStr();
	EXPECT_TRUE(result.Refused.empty()) << Describe(result).CStr();
	EXPECT_TRUE(result.Error.IsEmpty()) << Describe(result).CStr();
	EXPECT_TRUE(rig.Output.Has("the material slots of 6 glTF model(s) (no --material-uses: no recorded default)"))
		<< rig.Output.Joined().CStr();
	EXPECT_TRUE(rig.Output.Has("0 meta(s) and 0 document(s) to write")) << rig.Output.Joined().CStr();
	EXPECT_EQ(ReadText(ledger), before);
}

// `base:` (M8 decision 27: each document's effective tree). A base decides a tile's normal map and two documents inherit it
// without a normal of their own, while one document uses the tile as albedo and emissive and its meta says Linear, which
// nothing uses: the tile is used as Normal three times (the base and both children) and as Srgb twice, so Normal is its main
// space, Srgb its variant, and the two Srgb fields claim the variant; the base's normal field, which already claims the main
// asset, and the children are not written. The base's albedo field claims a stone's Normal variant, which no slot of its
// three uses needs: that one field is rewritten once to claim the main asset. A recorded use of a child leaves out the normal
// leaf its base decides (its default's normal map is no use, its meta unchanged) and takes the metallic-roughness leaf no
// document of the chain decides (a Linear use). A second run changes nothing.
TEST(MigrateTextures, AFieldABaseDecidesIsAUseOfEachDocumentThatInheritsItAndNoRecordedDefaultsLeaf)
{
	CTextureProject project("Основа кольорів");
	project.WriteAsset(
		"Textures/Плитка.png", MakePng(4u), SharedGuid, "SettingsVersion: 1\nSettings:\n  ColorSpace: Linear\n");
	project.WriteTexture("Textures/Камінь.png", RockGuid, 7u);
	project.WriteTexture("Textures/Шум.png", NormalGuid, 5u);
	project.WriteTexture("Textures/Шорсткість.png", RoughGuid, 6u);
	const FString stoneVariant =
		FString::Format("{{ $asset: {}, sub: \"variant:Normal\", path: /Project/Textures/Камінь.png }}", RockGuid);
	const FString base = Material(FString::Format(
		"albedo:\n  texture: {}\nnormal:\n  texture: {}\n", stoneVariant, Ref(SharedGuid, "Textures/Плитка.png")));
	const FString child =
		Material(FString::Format("base: {{ $asset: {}, path: /Project/Materials/Основа.frt }}\n", MaterialGuids[0]));
	const FString paint = Material(FString::Format(
		"albedo:\n  texture: {}\nemissive:\n  texture: {}\n", Ref(SharedGuid, "Textures/Плитка.png"),
		Ref(SharedGuid, "Textures/Плитка.png")));
	project.WriteAsset("Materials/Основа.frt", base, MaterialGuids[0]);
	project.WriteAsset("Materials/Дитя1.frt", child, MaterialGuids[1]);
	project.WriteAsset("Materials/Дитя2.frt", child, MaterialGuids[2]);
	project.WriteAsset("Materials/Фарба.frt", paint, MaterialGuids[3]);
	graphics::SMaterialFields defaults;
	defaults.NormalTexturePath = "../Textures/Шум.png";
	defaults.MetallicRoughnessTexturePath = "../Textures/Шорсткість.png";
	const std::filesystem::path uses[] = {
		WriteRecording(project, "Child-uses.txt", MaterialGuids[1], "/Project/Materials/Дитя1.frt", defaults)
	};
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	{
		CMigrateRig rig(project, true);
		ASSERT_TRUE(rig.bOpened);
		const SMigrateResult result = rig.Run(uses);
		EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 4u) << "two metas and two documents: " << Describe(result).CStr();
		EXPECT_EQ(
			project.ReadMeta("Textures/Плитка.png"), MetaWith(SharedGuid, "  ColorSpace: Normal\n  Variants: Srgb\n"));
		EXPECT_EQ(project.ReadMeta("Textures/Шорсткість.png"), MetaWith(RoughGuid, "  ColorSpace: Linear\n"));
		EXPECT_TRUE(rig.Output.Has(
			"Плитка.png.meta (ColorSpace Linear -> Normal, Variants: Srgb; used as Srgb by 2 field(s), 0 default(s) and 0 glTF slot(s); Normal by "
			"3 field(s), 0 default(s) and 0 glTF slot(s))"))
			<< rig.Output.Joined().CStr();
		EXPECT_TRUE(rig.Output.Has(
			"wrote  /Project/Materials/Фарба.frt (albedo.texture claims variant:Srgb, emissive.texture claims variant:Srgb)"))
			<< rig.Output.Joined().CStr();
		EXPECT_TRUE(rig.Output.Has("wrote  /Project/Materials/Основа.frt (albedo.texture claims the main asset)"))
			<< "one rewrite for three uses: " << rig.Output.Joined().CStr();
		EXPECT_EQ(
			project.Read("Materials/Фарба.frt"),
			paint.Replace(
				Ref(SharedGuid, "Textures/Плитка.png"),
				FString::Format(
					"{{ $asset: {}, sub: \"variant:Srgb\", path: /Project/Textures/Плитка.png }}", SharedGuid)));
		EXPECT_EQ(
			project.Read("Materials/Основа.frt"), base.Replace(stoneVariant, Ref(RockGuid, "Textures/Камінь.png")));
		const std::map<std::filesystem::path, SFileState> after = SnapshotFiles(project.Root());
		for (const FStringView unchanged : {
			FStringView("Textures/Шум.png.meta"), FStringView("Textures/Камінь.png.meta"),
			FStringView("Materials/Дитя1.frt"), FStringView("Materials/Дитя2.frt")
		})
		{
			EXPECT_TRUE(after.at(project.Abs(unchanged)) == before.at(project.Abs(unchanged)))
				<< unchanged.ToStdString();
		}
		EXPECT_TRUE(rig.HasSubAsset(SharedGuid, "variant:Srgb"));
	}
	const std::map<std::filesystem::path, SFileState> migrated = SnapshotFiles(project.Root());
	CMigrateRig again(project, true);
	ASSERT_TRUE(again.bOpened);
	const SMigrateResult second = again.Run(uses);
	EXPECT_TRUE(second.bComplete) << Describe(second).CStr();
	EXPECT_EQ(second.Changed, 0u) << Describe(second).CStr();
	EXPECT_EQ(SnapshotFiles(project.Root()), migrated) << "a second run writes nothing";
}

// A root whose Schemas/Migrations.yml does not record material-refs, and one that holds a REF007 (a legacy material's
// relative texture path), are refused before anything is planned: nothing is written, and the problem names the step to
// run first.
TEST(MigrateTextures, ARootWithoutMaterialRefsOrWithARef007IsRefusedWritingNothing)
{
	CTextureProject project("Відмови кольорів");
	WriteOneSpaceProject(project);
	project.WriteLedger({ "metas" });
	{
		const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
		CMigrateRig rig(project, true);
		ASSERT_TRUE(rig.bOpened);
		const SMigrateResult result = rig.Run();
		EXPECT_FALSE(result.bComplete);
		EXPECT_EQ(result.Changed, 0u);
		EXPECT_TRUE(
			result.Error.Contains("does not record material-refs: run FRT.bat assets migrate material-refs first"))
			<< result.Error.CStr();
		EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
		EXPECT_EQ(SnapshotFiles(project.Root()), before);
	}

	project.WriteLedger({ "documents.material", "material-refs", "metas" });
	project.WriteAsset(
		"Materials/Стара.frtmat.yml", "version: 2\nalbedo:\n  texture: ../Textures/Камінь.png\n", MaterialGuids[5]);
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	CMigrateRig rig(project, true);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Run();
	EXPECT_FALSE(result.bComplete);
	EXPECT_EQ(result.Changed, 0u);
	EXPECT_EQ(result.Refused, (std::vector<FString> { "/Project/Materials/Стара.frtmat.yml" }))
		<< Describe(result).CStr();
	EXPECT_TRUE(result.Error.Contains("REF007") && result.Error.Contains("migrate material-refs"))
		<< result.Error.CStr();
	ASSERT_FALSE(result.Problems.empty());
	EXPECT_EQ(result.Problems[0].Code, Ref007);
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	EXPECT_EQ(SnapshotFiles(project.Root()), before);
}

// The plan check (its seam takes the normal map's claims as built in another space): the root is aborted before any write,
// so no file's bytes or time move, no CheckOut is asked for and no line claims a write.
TEST(MigrateTextures, AMismatchThePlanCheckFindsAbortsTheRootBeforeAnyWrite)
{
	CTextureProject project("Перевірка плану");
	WriteOneSpaceProject(project);
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	CMigrateRig rig(project, true);
	ASSERT_TRUE(rig.bOpened);
	CScopedMismatch mismatch("/Project/Textures/Нормаль.png");
	const SMigrateResult result = rig.Run();
	EXPECT_FALSE(result.bComplete);
	EXPECT_EQ(result.Changed, 0u);
	EXPECT_TRUE(result.Error.Contains(
		"the plan check: /Project/Materials/Стіна.frt normal.texture claims the main asset of /Project/Textures/Нормаль.png, "
		"which would be built as Srgb, not Normal"))
		<< result.Error.CStr();
	EXPECT_TRUE(result.Error.Contains("nothing in /Project was written")) << result.Error.CStr();
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	EXPECT_EQ(SnapshotFiles(project.Root()), before);
	EXPECT_FALSE(rig.Output.Has("wrote")) << rig.Output.Joined().CStr();
	EXPECT_TRUE(rig.Output.Json.empty());
}

// --dry-run (a reader, no writer): nothing is written (bytes and times), and the plan is printed, each file and JSON object
// marked as what would be done.
TEST(MigrateTextures, ADryRunWritesNothingAndPrintsThePlan)
{
	CTextureProject project("Пробний колір");
	WriteOneSpaceProject(project);
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	CMigrateRig rig(project, false);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Run();
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 2u) << "what a run would write";
	EXPECT_TRUE(rig.Output.Has("would write  /Project/Textures/Нормаль.png.meta (ColorSpace Srgb -> Normal"))
		<< rig.Output.Joined().CStr();
	EXPECT_TRUE(rig.Output.Has("2 meta(s) and 0 document(s) to write")) << rig.Output.Joined().CStr();
	ASSERT_EQ(rig.Output.Json.size(), 2u);
	EXPECT_TRUE(rig.Output.Json[0].Contains("\"dryRun\":true")) << rig.Output.Json[0].CStr();
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	EXPECT_EQ(SnapshotFiles(project.Root()), before);
}

// Through the dispatcher, with the step made available as C8's build has it: `migrate --all` runs it, then model-materials
// (available since C9; the project has no model), and the ledger records both; a second `--all` runs no step, the named
// step changes nothing, and no byte or time moves.
TEST(MigrateTextures, TheLedgerRecordsTheStepAndASecondRunChangesNothing)
{
	std::vector<SMigrationStep> table(GetMigrationSteps().begin(), GetMigrationSteps().end());
	for (SMigrationStep& step : table)
	{
		step.bAvailable = step.bAvailable || FStringView(step.Name) == "texture-colorspaces";
	}
	SetMigrationStepsForTest(table);
	struct SPutBack
	{
		~SPutBack () { SetMigrationStepsForTest({}); }
	} putBack;

	CTextureProject project("Двічі кольори");
	WriteOneSpaceProject(project);
	const auto runAll = [&] (std::vector<SMigrateResult>& Results)
	{
		CMigrateRig rig(project, true);
		EXPECT_TRUE(rig.bOpened);
		const SMigratePlan plan = PlanMigrations({}, project.Root());
		EXPECT_TRUE(plan.Error.IsEmpty() && plan.InternalError.IsEmpty() && plan.UsageError.IsEmpty())
			<< plan.Error.CStr() << plan.InternalError.CStr();
		return RunMigrations(
			plan.Steps, rig.Context(), [&] (const SMigrationStep&, const SMigrateResult& Result, const SMigrationStep*)
		{
			Results.push_back(Result);
		});
	};
	std::vector<SMigrateResult> first;
	ASSERT_TRUE(runAll(first));
	ASSERT_EQ(first.size(), 2u);
	EXPECT_EQ(first[0].Changed, 2u) << Describe(first[0]).CStr();
	EXPECT_EQ(first[1].Changed, 0u) << Describe(first[1]).CStr();
	FString ledger;
	const FString all[] = {
		FString("documents.input"), FString("documents.material"), FString("material-refs"), FString("metas"),
		FString("model-materials"), FString("texture-colorspaces")
	};
	ASSERT_TRUE(EmitMigrations(all, ledger));
	EXPECT_EQ(ReadText(GetMigrationsPath(project.Root())), ledger);

	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	std::vector<SMigrateResult> second;
	EXPECT_TRUE(runAll(second));
	EXPECT_TRUE(second.empty()) << "--all runs no recorded step";
	const SMigrationStep* step = FindMigrationStep("texture-colorspaces");
	ASSERT_NE(step, nullptr);
	const SMigrationStep* steps[] = { step };
	CMigrateRig rig(project, true);
	ASSERT_TRUE(rig.bOpened);
	uint32 changed = ~0u;
	EXPECT_TRUE(RunMigrations(
		steps, rig.Context(), [&] (const SMigrationStep&, const SMigrateResult& Result, const SMigrationStep*)
	{
		changed = Result.Changed;
	})) << "the named step runs again";
	EXPECT_EQ(changed, 0u);
	EXPECT_EQ(SnapshotFiles(project.Root()), before);
}

// `migrate --all --dry-run` over a root behind M7 (its ledger lists only metas) that holds no legacy material, as an M6-era
// project without a `.frtmat.yml`: material-refs and documents would change nothing and would record themselves, so
// texture-colorspaces is previewed over the ledger as they would leave it, not refused for the material-refs record the run
// writes before it. The preview is the run's: the --all that follows gives each step the same files and completeness and
// records them, while the dry run wrote nothing (bytes, times, the ledger). model-materials (available since C9) comes after
// texture-colorspaces, which would write, so the preview waits for it there; the run finds no model and records it too. A
// dry run of the step alone, where no earlier step would record material-refs, still refuses, as its run would.
TEST(MigrateTextures, ADryRunOfAllPreviewsTheStepOverTheLedgerItsEarlierStepsWouldRecord)
{
	CTextureProject project("Пробний ланцюг");
	WriteOneSpaceProject(project);
	project.WriteLedger({ "metas" });
	struct SStepRun
	{
		FString Step;
		SMigrateResult Result;
		FString WaitsFor;
	};
	const auto run = [&] (FStringView Step, bool bDryRun, std::vector<SStepRun>& Steps)
	{
		CMigrateRig rig(project, !bDryRun);
		EXPECT_TRUE(rig.bOpened);
		const SMigratePlan plan = PlanMigrations(Step, project.Root());
		EXPECT_TRUE(plan.Error.IsEmpty() && plan.InternalError.IsEmpty() && plan.UsageError.IsEmpty())
			<< plan.Error.CStr() << plan.InternalError.CStr() << plan.UsageError.CStr();
		return RunMigrations(
			plan.Steps, rig.Context(),
			[&] (const SMigrationStep& Ran, const SMigrateResult& Result, const SMigrationStep* WaitsFor)
		{
			Steps.push_back({ FString(Ran.Name), Result, WaitsFor != nullptr ? FString(WaitsFor->Name) : FString() });
		});
	};
	const std::vector<FString> pending = { "material-refs", "documents", "texture-colorspaces" };
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	std::vector<SStepRun> preview;
	EXPECT_TRUE(run({}, true, preview)) << "every step previews complete";
	ASSERT_EQ(preview.size(), pending.size() + 1u);
	for (size_t i = 0u; i < pending.size(); ++i)
	{
		EXPECT_EQ(preview[i].Step, pending[i]);
		EXPECT_TRUE(preview[i].WaitsFor.IsEmpty())
			<< preview[i].Step.CStr() << " waits for " << preview[i].WaitsFor.CStr();
		EXPECT_TRUE(preview[i].Result.bComplete)
			<< preview[i].Step.CStr() << ": " << Describe(preview[i].Result).CStr();
		EXPECT_FALSE(preview[i].Result.bRecorded) << preview[i].Step.CStr();
	}
	EXPECT_EQ(preview[0].Result.Changed + preview[1].Result.Changed, 0u) << "no legacy material to convert";
	EXPECT_EQ(preview[2].Result.Changed, 2u) << "the two metas the run writes";
	// A dry run previews no step after one that would write: model-materials waits for texture-colorspaces' two metas.
	EXPECT_EQ(preview[3].Step, "model-materials");
	EXPECT_EQ(preview[3].WaitsFor, "texture-colorspaces");
	EXPECT_FALSE(preview[3].Result.bRecorded);
	EXPECT_EQ(SnapshotFiles(project.Root()), before) << "a dry run writes nothing, the ledger included";

	std::vector<SStepRun> alone;
	EXPECT_FALSE(run("texture-colorspaces", true, alone));
	ASSERT_EQ(alone.size(), 1u);
	EXPECT_TRUE(
		alone[0].Result.Error.Contains("does not record material-refs: run FRT.bat assets migrate material-refs first"))
		<< Describe(alone[0].Result).CStr();
	EXPECT_EQ(SnapshotFiles(project.Root()), before);

	std::vector<SStepRun> applied;
	EXPECT_TRUE(run({}, false, applied));
	ASSERT_EQ(applied.size(), preview.size());
	for (size_t i = 0u; i < pending.size(); ++i)
	{
		EXPECT_EQ(applied[i].Step, preview[i].Step);
		EXPECT_EQ(applied[i].Result.Changed, preview[i].Result.Changed) << applied[i].Step.CStr();
		EXPECT_EQ(applied[i].Result.bComplete, preview[i].Result.bComplete)
			<< applied[i].Step.CStr() << ": " << Describe(applied[i].Result).CStr();
		EXPECT_TRUE(applied[i].Result.bRecorded) << applied[i].Step.CStr();
	}
	EXPECT_EQ(applied[3].Step, "model-materials");
	EXPECT_TRUE(applied[3].WaitsFor.IsEmpty()) << applied[3].WaitsFor.CStr();
	EXPECT_EQ(applied[3].Result.Changed, 0u) << Describe(applied[3].Result).CStr();
	EXPECT_TRUE(applied[3].Result.bComplete) << Describe(applied[3].Result).CStr();
	EXPECT_TRUE(applied[3].Result.bRecorded);
	EXPECT_EQ(project.ReadMeta("Textures/Нормаль.png"), MetaWith(NormalGuid, "  ColorSpace: Normal\n"));
	FString ledger;
	const FString all[] = {
		FString("documents.input"), FString("documents.material"), FString("material-refs"), FString("metas"),
		FString("model-materials"), FString("texture-colorspaces")
	};
	ASSERT_TRUE(EmitMigrations(all, ledger));
	EXPECT_EQ(ReadText(GetMigrationsPath(project.Root())), ledger);
}

// Through Git's provider: once run, git sees the two metas modified and nothing else; under None (no VCS: plain file
// operations) the same metas are written.
TEST(MigrateTextures, GitsProviderAndNoneWriteTheSameMetas)
{
	const std::optional<std::filesystem::path> git = platform::FindOnPath("git");
	if (!git.has_value())
	{
		GTEST_SKIP() << "no git.exe on PATH";
	}
	CTextureProject project("Git кольори");
	WriteOneSpaceProject(project);
	const std::filesystem::path repository = project.Root();
	ASSERT_EQ(test::RunGit(*git, repository, { "init", "-q" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(*git, repository, { "add", "-A" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(*git, repository, { "commit", "-q", "-m", "textures" }).ExitCode, 0);
	{
		CGitVcsProvider provider;
		ASSERT_TRUE(provider.Detect(FString::FromPath(project.Content())));
		CMigrateRig rig(project, true, &provider);
		ASSERT_TRUE(rig.bOpened);
		const SMigrateResult result = rig.Run();
		EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 2u);
	}
	const test::SProcessResult status =
		test::RunGit(*git, repository, { "-c", "core.quotepath=false", "status", "--porcelain", "--", "Content" });
	ASSERT_EQ(status.ExitCode, 0) << status.Errors.CStr();
	EXPECT_EQ(status.Output, " M Content/Textures/Нормаль.png.meta\n M Content/Textures/Шорсткість.png.meta\n")
		<< status.Output.CStr();
	const FString normal = project.ReadMeta("Textures/Нормаль.png");
	const FString rough = project.ReadMeta("Textures/Шорсткість.png");

	CTextureProject plain("Без VCS кольори");
	WriteOneSpaceProject(plain);
	CMigrateRig rig(plain, true, nullptr, true);
	ASSERT_TRUE(rig.bOpened);
	ASSERT_EQ(rig.Context().Provider, nullptr);
	const SMigrateResult result = rig.Run();
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(plain.ReadMeta("Textures/Нормаль.png"), normal);
	EXPECT_EQ(plain.ReadMeta("Textures/Шорсткість.png"), rough);
}

#else

TEST(MigrateTextures, IsADevTool)
{
	GTEST_SKIP() << "the texture migration and the recording reader are dev tools (FRT_WITH_DEV_TOOLS)";
}

#endif
