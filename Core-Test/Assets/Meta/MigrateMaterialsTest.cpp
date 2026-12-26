// The two material migrations (Assets/Meta/MigrateMaterials.h; AssetManager-Design §14.1, §14.8; M7 decisions 15-18, 36;
// piece D7), in process over small projects through a real registry opened as `migrate` opens it (a writer with the
// recording provider, or for a dry run a reader). Invariants:
// - material-refs rewrites each v2 and v3 file as decision 16's state - the legacy header `version: 4` and `name:` over
//   the canonical v4 body, EmitDocument's whole output: colour sequences, relative texture paths as `$asset` maps with the
//   textures' GUIDs and path hints, `""` as null, no shaders or raster keys - and a second run changes nothing; a v3 null
//   is left out and the compare agrees with the runtime's read under a recorded default; a file with comments, one whose
//   texture path resolves to nothing and, without recordings, one with a partial colour are refused (Refused, a problem
//   naming the field) and left as they are while the others are converted; with recordings the partial colour is
//   converted and listed, a dropped `blend.enable: true` is listed; a recorded default the file is silent on changes the
//   compare, and any difference - that one, or a texture whose path is now another file's former path - aborts the root
//   before anything is written;
// - documents renames each v4-header file and its meta in one Move call (the GUID kept, the old path appended to
//   FormerPaths), writes the canonical `.frt` where the Move put it, lists a `name:` that is not the stem, refreshes the
//   path hint of a `.frt` document's reference to a renamed material (a referrer whose rewrite would pass the op journal's
//   step limit keeps its hint, with a warning, and blocks no rename), refuses a file below v4, one with a comment (left as
//   it is) and one whose `.frt` exists (naming both paths), and after it the old spelling resolves to the new file
//   through FormerPaths; a Move the VCS refuses is VCS002 and writes nothing; through git's provider git finds each
//   rename, and under None (no VCS) both steps write the same files;
// - each file's line and JSON object are printed once the root's op is written, so an aborted root or a refused op reports
//   no conversion or rename;
// - a dry run of either step writes nothing (every file's bytes and modification time stay) and prints the plan; a second
//   `migrate --all` changes no byte or modification time, the ledger's included, and reports 0 files; a root with no
//   legacy material is complete with nothing changed.
// Every tree holds at most eleven files, in temp directories with non-ASCII names. Dev only: the migrations, the compare
// and the recording reader are dev tools (Release has no AssetTool), so the cases skip in Release.
#include <gtest/gtest.h>

#include "TestCommon.h"

#if FRT_WITH_DEV_TOOLS
#include <algorithm>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <system_error>
#include <vector>

#include "../Rules/RulesTestUtils.h"
#include "../Vcs/GitTestUtils.h"
#include "Assets/Vcs/RecordingVcsProvider.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaVerbs.h"
#include "Assets/Meta/MigrateMaterials.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/GitVcsProvider.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialUseReader.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Text/JsonWriter.h"

using namespace frt;
using namespace frt::assets;
using frt::test::CRecordingVcsProvider;
using frt::test::rules::CRulesTree;


namespace
{
constexpr FStringLiteral Salt = "Матеріали";
constexpr FStringLiteral RockGuid = "1b0c2d3e4f5a46b7889900aabbccdd01";
constexpr FStringLiteral MossGuid = "1b0c2d3e4f5a46b7889900aabbccdd02";
constexpr FStringLiteral StoneGuid = "2c0c2d3e4f5a46b7889900aabbccdd03";
constexpr FStringLiteral MossyGuid = "2c0c2d3e4f5a46b7889900aabbccdd04";
constexpr FStringLiteral OtherGuid = "2c0c2d3e4f5a46b7889900aabbccdd05";
constexpr FStringLiteral ChildGuid = "3d0c2d3e4f5a46b7889900aabbccdd06";

// v2: a relative texture path and a name.
constexpr FStringLiteral StoneBytes =
	"version: 2\nname: Камінь\n\nshaders:\n  vertex: VertexShader\n  pixel: PixelShader\n\n"
	"albedo:\n  texture: ../Textures/Rock.png\n\nroughness: 0.5\n";
constexpr FStringLiteral StoneV4 =
	"version: 4\nname: Камінь\n$type: frt.Material\n$version: 4\nalbedo:\n"
	"  texture: { $asset: 1b0c2d3e4f5a46b7889900aabbccdd01, path: /Project/Textures/Rock.png }\nroughness: 0.5\n";
constexpr FStringLiteral StoneFrt =
	"$type: frt.Material\n$version: 4\nalbedo:\n"
	"  texture: { $asset: 1b0c2d3e4f5a46b7889900aabbccdd01, path: /Project/Textures/Rock.png }\nroughness: 0.5\n";

// v3 with every key Sponza's writer wrote: empty textures, the raster keys, `blend.enable: true`, an alpha word in another case.
constexpr FStringLiteral MossyBytes =
	"version: 3\nname: Mossy\nshaders:\n  vertex: VertexShader\n  pixel: PixelShader\n"
	"albedo:\n  color: {r: 0.588, g: 0.588, b: 0.588, a: 1}\n  texture: \"\"\nmetallic: 0\nroughness: 1\n"
	"emissive:\n  color: {r: 0, g: 0, b: 0, a: 1}\n  intensity: 0\n  texture: \"\"\nmetallicRoughnessTexture: \"\"\n"
	"normal:\n  texture: ../Textures/Moss.png\n  scale: 1\nocclusion:\n  texture: \"\"\n  strength: 1\n"
	"alpha:\n  mode: Mask\n  cutoff: 0.5\ndoubleSided: true\nspecular:\n  factor: 1\n  ior: 1.5\n  transmission: 0\n"
	"depth:\n  enable: true\n  write: true\n  func: less\ncull: front\nblend:\n  enable: true\n";
constexpr FStringLiteral MossyV4 =
	"version: 4\nname: Mossy\n$type: frt.Material\n$version: 4\n"
	"albedo:\n  color: [ 0.588, 0.588, 0.588, 1 ]\n  texture: null\nmetallic: 0\nroughness: 1\n"
	"emissive:\n  color: [ 0, 0, 0, 1 ]\n  intensity: 0\n  texture: null\nmetallicRoughnessTexture: null\n"
	"normal:\n  texture: { $asset: 1b0c2d3e4f5a46b7889900aabbccdd02, path: /Project/Textures/Moss.png }\n  scale: 1\n"
	"occlusion:\n  texture: null\n  strength: 1\nalpha:\n  mode: mask\n  cutoff: 0.5\ndoubleSided: true\n"
	"specular:\n  factor: 1\n  ior: 1.5\n  transmission: 0\n";

// A partial colour (no alpha), as Blank's Light and Demo's light_mat0 are.
constexpr FStringLiteral GlowBytes =
	"version: 2\nname: Glow\n\nemissive:\n  color: { r: 1.0, g: 0.85, b: 0.6 }\n  intensity: 40\n";
constexpr FStringLiteral GlowV4 =
	"version: 4\nname: Glow\n$type: frt.Material\n$version: 4\nemissive:\n  color: [ 1, 0.85, 0.6, 1 ]\n"
	"  intensity: 40\n";

// v3 nulls: the runtime's reader skipped each, so each decides nothing and is left out.
constexpr FStringLiteral NullsBytes =
	"version: 3\nname: Nulls\nalbedo:\n  texture:\nroughness: ~\nemissive:\nnormal:\n  texture: Null\n"
	"metallic: 0.25\n";
constexpr FStringLiteral NullsV4 = "version: 4\nname: Nulls\n$type: frt.Material\n$version: 4\nmetallic: 0.25\n";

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


// Every file below Root: its bytes and modification time.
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
		// The writer's own journal and the registry's state (the root's Local/) are not content.
		const std::filesystem::path relative = entry.path().lexically_relative(Root);
		if (entry.is_regular_file(ec) && !relative.empty() && *relative.begin() != FStringView("Local").ToPath())
		{
			SFileState& state = files[entry.path()];
			state.Bytes = platform::ReadFileBytesUncached(entry.path()).value_or(std::vector<uint8> {});
			state.Time = entry.last_write_time(ec);
		}
	}
	return files;
}


// A project whose Content holds two textures with metas, and whatever materials a test adds.
class CMaterialProject
{
public:
	explicit CMaterialProject (FStringView Name)
		: Tree(Name)
	{
		WriteAsset("Textures/Rock.png", MakePng(4u), RockGuid);
		WriteAsset("Textures/Moss.png", MakePng(5u), MossGuid);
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

	[[nodiscard]] FString Read (FStringView Relative) const { return ReadText(Abs(Relative)); }

	[[nodiscard]] bool Exists (FStringView Relative) const
	{
		std::error_code ec;
		return std::filesystem::exists(Abs(Relative), ec);
	}

	[[nodiscard]] std::optional<SAssetMeta> ReadMeta (FStringView Relative) const
	{
		SMetaParseResult parsed;
		ParseMeta(Read(FString::Format("{}.meta", Relative)), parsed);
		return parsed.State == EMetaParseState::Ok ? std::optional<SAssetMeta>(parsed.Meta) : std::nullopt;
	}

	CRulesTree Tree;
};


jobs::SWorkerPoolDesc MakePoolDesc ()
{
	jobs::SWorkerPoolDesc desc;
	desc.ThreadCount = 2u;
	desc.Name = "Migrate Materials Test";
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
 * test gives another) and the project salt, a writer that repairs, or for a dry run a reader that writes nothing.
 */
class CMigrateRig
{
public:
	// bNone: no provider on /Project (None: plain file operations).
	CMigrateRig (const CMaterialProject& Project, bool bWriter, IVcsProvider* Provider = nullptr, bool bNone = false)
		: Pool(MakePoolDesc())
		, Root(Project.Root())
	{
		ProviderInUse = bNone ? nullptr : Provider != nullptr ? Provider : &Vcs;
		if (ProviderInUse != nullptr)
		{
			Lifecycle.Providers = { { ProjectMountId, ProviderInUse } };
		}
		Lifecycle.ProjectSalt = FString(Salt);
		Lifecycle.bRepairs = bWriter;
		Desc.Mounts = std::make_shared<const CMountTable>(Project.Tree.Resolve());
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

	[[nodiscard]] SMigrateResult Refs (std::span<const std::filesystem::path> Uses = {})
	{
		return MigrateMaterialRefs(Context(Uses));
	}

	[[nodiscard]] SMigrateResult Documents (std::span<const std::filesystem::path> Uses = {})
	{
		return MigrateDocumentsMaterial(Context(Uses));
	}

	// The record a mount path resolves to now (through FormerPaths too), as the registry reads the disk after the step.
	[[nodiscard]] std::optional<SAssetData> Resolve (FStringView MountPath) const
	{
		const CRegistryView& view = Registry->Live();
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		SAssetData data;
		return record.has_value() && view.GetRecord(*record, data) ? std::optional<SAssetData>(data) : std::nullopt;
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

const SDiagnostic* FindProblem (const SMigrateResult& Result, FStringView Subject, FStringView FieldPath = {})
{
	for (const SDiagnostic& problem : Result.Problems)
	{
		if (problem.Subject == Subject && (FieldPath.IsEmpty() || problem.FieldPath == FieldPath))
		{
			return &problem;
		}
	}
	return nullptr;
}

// A recording (format v1) of one use of the material at MaterialPath (GUID Guid) by a model, with Default as its default.
std::filesystem::path WriteRecording (
	const CMaterialProject& Project,
	FStringView Name,
	FStringView Guid,
	FStringView MaterialPath,
	const graphics::SMaterialFields& Default)
{
	graphics::SMaterialUse use;
	use.Guid = *SGuid::Parse(Guid);
	use.MaterialPath = FString(MaterialPath);
	use.ModelPath = FString("/Project/Models/Rock.gltf");
	use.AssimpIndex = 0u;
	use.Default = graphics::FormatMaterialDefault(Default);
	use.DefaultHash = hash::Xxh3_64(use.Default.View());
	const graphics::SMaterialUse uses[] = { use };
	const std::filesystem::path file = Project.Tree.Tree.Root / Name.ToPath();
	test::rules::WriteFile(file, graphics::FormatMaterialUses(uses));
	return file;
}
}


// material-refs: decision 16's bytes for a v2 and a v3 file (references with GUIDs and hints, "" as null, colours as
// sequences, no shaders or raster keys, the alpha word lower-cased), the dropped blend.enable listed, one journalled op
// (one CheckOut of the files it rewrites), and a second run, in a new registry as a new AssetTool run opens one, changes
// nothing.
TEST(MigrateMaterials, MaterialRefsWritesTheHeaderOverTheCanonicalBodyAndASecondRunChangesNothing)
{
	CMaterialProject project("Посилання матеріалів");
	project.WriteAsset("Materials/Камінь.frtmat.yml", StoneBytes, StoneGuid);
	project.WriteAsset("Materials/Mossy.frtmat.yml", MossyBytes, MossyGuid);
	{
		CMigrateRig rig(project, true);
		ASSERT_TRUE(rig.bOpened);
		const SMigrateResult result = rig.Refs();
		EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 2u) << Describe(result).CStr();
		EXPECT_TRUE(result.Refused.empty());
		EXPECT_EQ(project.Read("Materials/Камінь.frtmat.yml"), StoneV4);
		EXPECT_EQ(project.Read("Materials/Mossy.frtmat.yml"), MossyV4);
		EXPECT_EQ(project.ReadMeta("Materials/Камінь.frtmat.yml")->Guid.ToString(), StoneGuid)
			<< "the meta is untouched";
		EXPECT_TRUE(rig.Output.Has("comparing over SMaterial{} alone")) << rig.Output.Joined().CStr();
		EXPECT_TRUE(rig.Output.Has("Mossy.frtmat.yml: blend.enable was true")) << rig.Output.Joined().CStr();
		EXPECT_TRUE(rig.Output.Has("converted  /Project/Materials/Камінь.frtmat.yml (v2 -> v4"))
			<< rig.Output.Joined().CStr();
		ASSERT_EQ(rig.Output.Json.size(), 2u) << "one record per file written";
		EXPECT_TRUE(
			rig.Output.Json[0].Contains("\"kind\":\"material\"") && rig.Output.Json[0].Contains("\"dryRun\":false"))
			<< rig.Output.Json[0].CStr();
		const std::vector<CRecordingVcsProvider::SCall> writes = rig.Vcs.GetWriteCalls();
		ASSERT_EQ(writes.size(), 1u) << "one op";
		EXPECT_EQ(writes[0].Name, "CheckOut");
		const std::optional<SAssetData> stone = rig.Resolve("/Project/Materials/Камінь.frtmat.yml");
		ASSERT_TRUE(stone.has_value());
		EXPECT_EQ(stone->Id.Guid.ToString(), StoneGuid);
	}
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	CMigrateRig again(project, true);
	ASSERT_TRUE(again.bOpened);
	const SMigrateResult second = again.Refs();
	EXPECT_TRUE(second.bComplete) << Describe(second).CStr();
	EXPECT_EQ(second.Changed, 0u);
	EXPECT_TRUE(again.Vcs.GetWriteCalls().empty());
	EXPECT_EQ(SnapshotFiles(project.Root()), before) << "a second run writes nothing";
}

// A v3 null (an empty texture, `~`, an empty group, `Null`) is left out of the body, as the runtime's reader skipped it, so
// the compare agrees under a recorded default that sets every one of those fields (and over SMaterial{}).
TEST(MigrateMaterials, AV3NullIsLeftOutAndTheCompareAgreesWithTheRuntimesReadUnderARecordedDefault)
{
	CMaterialProject project("Нулі матеріалу");
	project.WriteAsset("Materials/Nulls.frtmat.yml", NullsBytes, OtherGuid);
	graphics::SMaterialFields imported;
	imported.BaseColorTexturePath = "../Textures/Rock.png";
	imported.NormalTexturePath = "../Textures/Moss.png";
	imported.Roughness = 0.3f;
	imported.Emissive = SColor(0.5f, 0.25f, 0.125f, 1.0f);
	imported.EmissiveIntensity = 2.0f;
	const std::filesystem::path recording =
		WriteRecording(project, "Nulls-uses.txt", OtherGuid, "/Project/Materials/Nulls.frtmat.yml", imported);
	const std::filesystem::path uses[] = { recording };

	CMigrateRig rig(project, true);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Refs(uses);
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 1u);
	EXPECT_EQ(project.Read("Materials/Nulls.frtmat.yml"), NullsV4);
	EXPECT_TRUE(rig.Output.Has("compared equal over 2 default(s)")) << rig.Output.Joined().CStr();
	EXPECT_TRUE(rig.Output.Has("the 1 use(s) recorded in 1 file(s)")) << rig.Output.Joined().CStr();
}

// A file with comments, one whose texture path resolves to nothing and, without recordings, one with a partial colour are
// each refused with a problem a person can act on, and left as they are; the others are converted. With a recording whose
// default is the C++ one, the partial colour is converted and listed.
TEST(MigrateMaterials, RefusedFilesAreLeftAsTheyAreWhileTheOthersAreConvertedAndARecordingConvertsAPartialColour)
{
	CMaterialProject project("Відмови матеріалів");
	project.WriteAsset("Materials/Камінь.frtmat.yml", StoneBytes, StoneGuid);
	constexpr FStringLiteral noted = "version: 2\nroughness: 0.5  # glossy\n";
	constexpr FStringLiteral missing = "version: 2\nalbedo:\n  texture: ../Textures/Missing.png\n";
	project.WriteAsset("Materials/Noted.frtmat.yml", noted, OtherGuid);
	project.WriteAsset("Materials/Lost.frtmat.yml", missing, MossyGuid);
	project.WriteAsset("Materials/Glow.frtmat.yml", GlowBytes, ChildGuid);
	{
		CMigrateRig rig(project, true);
		ASSERT_TRUE(rig.bOpened);
		const SMigrateResult result = rig.Refs();
		EXPECT_FALSE(result.bComplete);
		EXPECT_EQ(result.Changed, 1u) << Describe(result).CStr();
		EXPECT_TRUE(result.Error.IsEmpty()) << Describe(result).CStr();
		EXPECT_EQ(
			result.Refused,
			(std::vector<FString> {
				"/Project/Materials/Glow.frtmat.yml", "/Project/Materials/Lost.frtmat.yml",
				"/Project/Materials/Noted.frtmat.yml"
			}))
			<< Describe(result).CStr();
		const SDiagnostic* comments = FindProblem(result, "/Project/Materials/Noted.frtmat.yml");
		ASSERT_NE(comments, nullptr);
		EXPECT_TRUE(comments->Message.Contains("comments")) << comments->Message.CStr();
		const SDiagnostic* lost = FindProblem(result, "/Project/Materials/Lost.frtmat.yml", "albedo.texture");
		ASSERT_NE(lost, nullptr) << Describe(result).CStr();
		EXPECT_TRUE(lost->Message.Contains("/Project/Textures/Missing.png")) << lost->Message.CStr();
		EXPECT_EQ(lost->Line, 3u);
		const SDiagnostic* partial = FindProblem(result, "/Project/Materials/Glow.frtmat.yml", "emissive.color");
		ASSERT_NE(partial, nullptr) << Describe(result).CStr();
		EXPECT_TRUE(partial->Message.Contains("--material-uses")) << partial->Message.CStr();
		EXPECT_EQ(project.Read("Materials/Noted.frtmat.yml"), noted);
		EXPECT_EQ(project.Read("Materials/Lost.frtmat.yml"), missing);
		EXPECT_EQ(project.Read("Materials/Glow.frtmat.yml"), GlowBytes);
		EXPECT_EQ(project.Read("Materials/Камінь.frtmat.yml"), StoneV4);
	}
	const std::filesystem::path recording = WriteRecording(
		project, "Glow-uses.txt", ChildGuid, "/Project/Materials/Glow.frtmat.yml", graphics::SMaterialFields());
	const std::filesystem::path uses[] = { recording };
	CMigrateRig rig(project, true);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Refs(uses);
	EXPECT_EQ(result.Changed, 1u) << Describe(result).CStr();
	EXPECT_EQ(project.Read("Materials/Glow.frtmat.yml"), GlowV4);
	EXPECT_TRUE(rig.Output.Has("completed  /Project/Materials/Glow.frtmat.yml: emissive.color"))
		<< rig.Output.Joined().CStr();
	EXPECT_EQ(result.Refused.size(), 2u) << "the comments and the missing texture still need a person";
}

// A value the conversion keeps as written and frt.Material's typed read refuses - a quoted number (which the legacy reader
// leaves at the default) or a boolean word other than true or false (which it reads) - leaves nothing to compare: under
// either step that file alone is refused, naming the field and its line, and the others are migrated; nothing aborts.
TEST(MigrateMaterials, AValueTheTypedReadRefusesRefusesThatFileAloneUnderEitherStep)
{
	CMaterialProject project("Нечитане значення");
	project.WriteAsset("Materials/Камінь.frtmat.yml", StoneBytes, StoneGuid);
	constexpr FStringLiteral quoted = "version: 3\nname: Quoted\nroughness: \"0.5\"\n";
	constexpr FStringLiteral yes = "version: 2\nmetallic: 0.25\ndoubleSided: yes\n";
	constexpr FStringLiteral yesV4 = "version: 4\n$type: frt.Material\n$version: 4\ndoubleSided: Yes\n";
	project.WriteAsset("Materials/Quoted.frtmat.yml", quoted, OtherGuid);
	project.WriteAsset("Materials/Shiny.frtmat.yml", yes, MossyGuid);
	CMigrateRig rig(project, true);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult refs = rig.Refs();
	EXPECT_FALSE(refs.bComplete);
	EXPECT_TRUE(refs.Error.IsEmpty()) << Describe(refs).CStr();
	EXPECT_EQ(refs.Changed, 1u) << Describe(refs).CStr();
	EXPECT_EQ(
		refs.Refused,
		(std::vector<FString> { "/Project/Materials/Quoted.frtmat.yml", "/Project/Materials/Shiny.frtmat.yml" }))
		<< Describe(refs).CStr();
	const SDiagnostic* number = FindProblem(refs, "/Project/Materials/Quoted.frtmat.yml", "roughness");
	ASSERT_NE(number, nullptr) << Describe(refs).CStr();
	EXPECT_EQ(number->Line, 3u);
	EXPECT_TRUE(number->Message.Contains("does not read the value as written")) << number->Message.CStr();
	const SDiagnostic* word = FindProblem(refs, "/Project/Materials/Shiny.frtmat.yml", "doubleSided");
	ASSERT_NE(word, nullptr) << Describe(refs).CStr();
	EXPECT_EQ(word->Line, 3u);
	EXPECT_EQ(project.Read("Materials/Quoted.frtmat.yml"), quoted);
	EXPECT_EQ(project.Read("Materials/Shiny.frtmat.yml"), yes);
	EXPECT_EQ(project.Read("Materials/Камінь.frtmat.yml"), StoneV4);

	// documents: a v4 body holding such a word is refused alone, before the other material's rename is planned.
	project.Write("Materials/Shiny.frtmat.yml", yesV4);
	(void)rig.Registry->ScanPathsSynchronous(std::vector<FString> { FString("/Project/Materials/Shiny.frtmat.yml") });
	const SMigrateResult documents = rig.Documents();
	EXPECT_FALSE(documents.bComplete);
	EXPECT_TRUE(documents.Error.IsEmpty()) << Describe(documents).CStr();
	EXPECT_EQ(documents.Changed, 1u) << Describe(documents).CStr();
	EXPECT_EQ(
		documents.Refused,
		(std::vector<FString> { "/Project/Materials/Quoted.frtmat.yml", "/Project/Materials/Shiny.frtmat.yml" }))
		<< Describe(documents).CStr();
	ASSERT_NE(FindProblem(documents, "/Project/Materials/Shiny.frtmat.yml", "doubleSided"), nullptr)
		<< Describe(documents).CStr();
	EXPECT_EQ(project.Read("Materials/Shiny.frtmat.yml"), yesV4);
	EXPECT_EQ(project.Read("Materials/Камінь.frt"), StoneFrt);
}

// A recorded default the file is silent on changes the compare: the runtime keeps the default's alpha where the partial
// colour has none, the conversion completes it with 1, and that difference aborts the root before anything is written
// (no file's bytes or time change, the convertible one's neither).
TEST(MigrateMaterials, ARecordedDefaultTheFileIsSilentOnChangesTheCompareAndADifferenceAbortsTheRootBeforeAnyWrite)
{
	CMaterialProject project("Різниця матеріалу");
	project.WriteAsset("Materials/Камінь.frtmat.yml", StoneBytes, StoneGuid);
	project.WriteAsset("Materials/Glow.frtmat.yml", GlowBytes, ChildGuid);
	graphics::SMaterialFields translucent;
	translucent.Emissive = SColor(0.0f, 0.0f, 0.0f, 0.5f);
	const std::filesystem::path recording =
		WriteRecording(project, "Glow-uses.txt", ChildGuid, "/Project/Materials/Glow.frtmat.yml", translucent);
	const std::filesystem::path uses[] = { recording };
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	{
		CMigrateRig rig(project, true);
		ASSERT_TRUE(rig.bOpened);
		const SMigrateResult result = rig.Refs(uses);
		EXPECT_FALSE(result.bComplete);
		EXPECT_EQ(result.Changed, 0u);
		EXPECT_TRUE(result.Error.Contains("Glow.frtmat.yml")) << result.Error.CStr();
		EXPECT_TRUE(result.Error.Contains("Emissive")) << result.Error.CStr();
		EXPECT_TRUE(result.Error.Contains("the default recorded for /Project/Materials/Glow.frtmat.yml"))
			<< result.Error.CStr();
		EXPECT_TRUE(result.Error.Contains("nothing in /Project was written")) << result.Error.CStr();
		EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
		EXPECT_EQ(SnapshotFiles(project.Root()), before);
	}

	// Over SMaterial{} alone the same file is refused (a partial colour), and the other converted: the recording decided.
	CMigrateRig plain(project, true);
	ASSERT_TRUE(plain.bOpened);
	const SMigrateResult refused = plain.Refs();
	EXPECT_TRUE(refused.Error.IsEmpty()) << Describe(refused).CStr();
	EXPECT_EQ(refused.Refused, (std::vector<FString> { "/Project/Materials/Glow.frtmat.yml" }));
	EXPECT_EQ(refused.Changed, 1u);
}

// A texture path that is now another file's former path resolves to that file's GUID, but the runtime opened the path it
// was given (a missing file): the texture fields differ, as files, and the root is aborted with nothing written. The file
// planned before it (Amber) is neither written nor reported: no line or JSON object claims its conversion.
TEST(MigrateMaterials, ATexturePathThatIsAnotherFilesFormerPathDiffersFromTheRuntimesReadAndAbortsTheRoot)
{
	CMaterialProject project("Колишній шлях");
	project.WriteAsset(
		"Textures/Lichen.png", MakePng(6u), "1b0c2d3e4f5a46b7889900aabbccdd09",
		"FormerPaths: [ /Project/Old/Lichen.png ]\n");
	project.WriteAsset("Materials/Amber.frtmat.yml", "version: 2\nroughness: 0.5\n", StoneGuid);
	project.WriteAsset("Materials/Moved.frtmat.yml", "version: 2\nalbedo:\n  texture: ../Old/Lichen.png\n", OtherGuid);
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());

	CMigrateRig rig(project, true);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Refs();
	EXPECT_FALSE(result.bComplete);
	EXPECT_TRUE(result.Error.Contains("BaseColorTexturePath")) << Describe(result).CStr();
	EXPECT_TRUE(result.Error.Contains("/Project/Old/Lichen.png")) << result.Error.CStr();
	EXPECT_EQ(SnapshotFiles(project.Root()), before);
	EXPECT_TRUE(rig.Output.Has("comparing over SMaterial{} alone")) << rig.Output.Joined().CStr();
	EXPECT_FALSE(rig.Output.Has("Amber.frtmat.yml")) << rig.Output.Joined().CStr();
	EXPECT_EQ(rig.Output.Json.size(), 0u);
}

// --dry-run writes nothing for either step (every file's bytes and modification time) and prints what it would do.
TEST(MigrateMaterials, ADryRunOfEitherStepWritesNothingAndPrintsThePlan)
{
	CMaterialProject project("Пробний прогін");
	project.WriteAsset("Materials/Камінь.frtmat.yml", StoneBytes, StoneGuid);
	project.WriteAsset("Materials/Mossy.frtmat.yml", MossyV4, MossyGuid);
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	CMigrateRig rig(project, false);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult refs = rig.Refs();
	EXPECT_TRUE(refs.bComplete) << Describe(refs).CStr();
	EXPECT_EQ(refs.Changed, 1u) << "Mossy is at v4 already";
	EXPECT_TRUE(rig.Output.Has("would convert  /Project/Materials/Камінь.frtmat.yml (v2 -> v4"))
		<< rig.Output.Joined().CStr();
	const SMigrateResult documents = rig.Documents();
	EXPECT_EQ(documents.Changed, 1u) << Describe(documents).CStr();
	EXPECT_EQ(documents.Refused, (std::vector<FString> { "/Project/Materials/Камінь.frtmat.yml" }))
		<< "below v4 until material-refs ran";
	EXPECT_TRUE(rig.Output.Has("would rename  /Project/Materials/Mossy.frtmat.yml -> /Project/Materials/Mossy.frt"))
		<< rig.Output.Joined().CStr();
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	EXPECT_EQ(SnapshotFiles(project.Root()), before);
}

// documents: each file and its meta renamed in one Move call (file and meta of each material), the GUID kept and the old
// path appended to FormerPaths, the canonical `.frt` written where the Move put it (the body material-refs wrote, without
// the header), `name:` other than the stem listed, the hint of a `.frt` document's `base:` reference refreshed (only that
// byte run changes), and afterwards the old spelling resolves to the new file through FormerPaths.
TEST(MigrateMaterials, DocumentsRenamesFileAndMetaInOneMoveKeepsTheGuidWritesTheFrtAndRefreshesAReferencesHint)
{
	CMaterialProject project("Документи матеріалів");
	project.WriteAsset("Materials/Камінь.frtmat.yml", StoneBytes, StoneGuid);
	project.WriteAsset("Materials/Duck_mat0.frtmat.yml", "version: 2\nname: blinn3-fx\nroughness: 0.9\n", MossyGuid);
	const FString child = FString::Format(
		"$type: frt.Material\n$version: 4\nbase: {{ $asset: {}, path: /Project/Materials/Камінь.frtmat.yml }}\n"
		"roughness: 0.25\n",
		StoneGuid);
	project.WriteAsset("Materials/Child.frt", child, ChildGuid);
	{
		CMigrateRig rig(project, true);
		ASSERT_TRUE(rig.bOpened);
		const SMigrateResult refs = rig.Refs();
		ASSERT_TRUE(refs.bComplete) << Describe(refs).CStr();
		rig.Vcs.ClearCalls();

		const SMigrateResult result = rig.Documents();
		EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 3u) << "two materials and the referencing document";
		EXPECT_FALSE(project.Exists("Materials/Камінь.frtmat.yml"));
		EXPECT_FALSE(project.Exists("Materials/Камінь.frtmat.yml.meta"));
		EXPECT_EQ(project.Read("Materials/Камінь.frt"), StoneFrt);
		EXPECT_EQ(project.Read("Materials/Duck_mat0.frt"), "$type: frt.Material\n$version: 4\nroughness: 0.9\n");
		const std::optional<SAssetMeta> meta = project.ReadMeta("Materials/Камінь.frt");
		ASSERT_TRUE(meta.has_value());
		EXPECT_EQ(meta->Guid.ToString(), StoneGuid);
		EXPECT_EQ(meta->FormerPaths, (std::vector<FString> { "/Project/Materials/Камінь.frtmat.yml" }));
		EXPECT_EQ(
			project.Read("Materials/Child.frt"),
			child.Replace("/Project/Materials/Камінь.frtmat.yml", "/Project/Materials/Камінь.frt"));
		EXPECT_TRUE(rig.Output.Has("Duck_mat0.frtmat.yml: its name: 'blinn3-fx' is not its stem 'Duck_mat0'"))
			<< rig.Output.Joined().CStr();
		EXPECT_FALSE(rig.Output.Has("Камінь.frtmat.yml: its name:")) << "its name is its stem";
		EXPECT_TRUE(rig.Output.Has("refreshed  /Project/Materials/Child.frt")) << rig.Output.Joined().CStr();
		EXPECT_TRUE(rig.Output.Has("renamed  /Project/Materials/Камінь.frtmat.yml -> /Project/Materials/Камінь.frt"))
			<< rig.Output.Joined().CStr();

		uint32 moves = 0u;
		for (const CRecordingVcsProvider::SCall& call : rig.Vcs.GetWriteCalls())
		{
			if (call.Name == "Move")
			{
				++moves;
				ASSERT_EQ(call.Files.size(), 8u) << "from and to of two files and two metas";
				EXPECT_TRUE(call.Files[0].EndsWith("Duck_mat0.frtmat.yml") && call.Files[1].EndsWith("Duck_mat0.frt"))
					<< call.Files[0].CStr();
				EXPECT_TRUE(
					call.Files[2].EndsWith("Duck_mat0.frtmat.yml.meta") && call.Files[3].EndsWith("Duck_mat0.frt.meta"))
					<< call.Files[2].CStr();
			}
		}
		EXPECT_EQ(moves, 1u) << "one Move call for every file and meta";

		const std::optional<SAssetData> renamed = rig.Resolve("/Project/Materials/Камінь.frtmat.yml");
		ASSERT_TRUE(renamed.has_value()) << "the old spelling resolves through FormerPaths";
		EXPECT_EQ(renamed->MountPath, "/Project/Materials/Камінь.frt");
		EXPECT_EQ(renamed->Id.Guid.ToString(), StoneGuid);
	}
	// A second run finds no legacy material: complete, nothing written.
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	CMigrateRig again(project, true);
	ASSERT_TRUE(again.bOpened);
	const SMigrateResult second = again.Documents();
	EXPECT_TRUE(second.bComplete) << Describe(second).CStr();
	EXPECT_EQ(second.Changed, 0u);
	EXPECT_EQ(SnapshotFiles(project.Root()), before);
}

// A referrer whose hint refresh would pass the op journal's 16 MiB step is left out of the op with a warning (its hint keeps
// the old path, and the GUID still resolves): in the op it would make the writer refuse every material's Move, on every run.
// The material is renamed and the part is complete. Longer than ~2 s for a reason: the step limit is 16 MiB, so 17 MB of
// YAML are parsed twice (the registry's Analyze and the hint pass), ~3 s in Development; Debug, where that takes far longer,
// skips it (the check is configuration-independent), and Release has no migrations.
TEST(MigrateMaterials, AReferrerTooLargeForOneJournalStepKeepsItsHintWhileTheMaterialIsRenamed)
{
#if FRT_BUILD_DEBUG
	GTEST_SKIP() << "17 MB of YAML parsed twice takes over a minute in Debug: Development runs this test";
#else
	CMaterialProject project("Завеликий документ");
	project.WriteAsset("Materials/Камінь.frtmat.yml", StoneV4, StoneGuid);
	// An unknown key holds the bulk: kept verbatim by the rewrite, so the refreshed document stays past the limit.
	const FString big = FString::Format(
		"$type: frt.Material\n$version: 4\nbase: {{ $asset: {}, path: /Project/Materials/Камінь.frtmat.yml }}\n"
		"Bulk: {}\n",
		StoneGuid, FString::Repeat("xxxxxxxxxxxxxxxx", 1024u * 1024u + 4096u));
	project.WriteAsset("Materials/Big.frt", big, ChildGuid);
	CMigrateRig rig(project, true);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Documents();
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_TRUE(result.Refused.empty()) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 1u) << "the material alone";
	EXPECT_EQ(project.Read("Materials/Камінь.frt"), StoneFrt);
	EXPECT_FALSE(project.Exists("Materials/Камінь.frtmat.yml"));
	const SDiagnostic* tooLarge = FindProblem(result, "/Project/Materials/Big.frt");
	ASSERT_NE(tooLarge, nullptr) << Describe(result).CStr();
	EXPECT_EQ(tooLarge->Severity, ESeverity::Warning);
	EXPECT_TRUE(tooLarge->Message.Contains("past the 16 MiB the operation journal holds in one step"))
		<< tooLarge->Message.CStr();
	EXPECT_TRUE(tooLarge->Message.Contains("keep their old paths")) << tooLarge->Message.CStr();
	EXPECT_FALSE(rig.Output.Has("Big.frt")) << rig.Output.Joined().CStr();
	EXPECT_TRUE(project.Read("Materials/Big.frt") == big) << "the referrer is left as it was";
#endif
}

// documents refuses a file still below v4, and one whose `.frt` exists already (naming both paths), and moves the rest.
TEST(MigrateMaterials, DocumentsRefusesAFileBelowV4AndOneWhoseFrtExistsNamingBothPaths)
{
	CMaterialProject project("Зайнятий шлях");
	project.WriteAsset("Materials/Камінь.frtmat.yml", StoneV4, StoneGuid);
	project.WriteAsset("Materials/Mossy.frtmat.yml", MossyV4, MossyGuid);
	project.WriteAsset("Materials/Mossy.frt", "$type: frt.Material\n$version: 4\nroughness: 0.1\n", OtherGuid);
	project.WriteAsset("Materials/Glow.frtmat.yml", GlowBytes, ChildGuid);
	CMigrateRig rig(project, true);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Documents();
	EXPECT_FALSE(result.bComplete);
	EXPECT_EQ(result.Changed, 1u) << Describe(result).CStr();
	EXPECT_EQ(
		result.Refused,
		(std::vector<FString> { "/Project/Materials/Glow.frtmat.yml", "/Project/Materials/Mossy.frtmat.yml" }))
		<< Describe(result).CStr();
	const SDiagnostic* taken = FindProblem(result, "/Project/Materials/Mossy.frtmat.yml");
	ASSERT_NE(taken, nullptr);
	EXPECT_TRUE(
		taken->Message.Contains("/Project/Materials/Mossy.frtmat.yml")
		&& taken->Message.Contains("/Project/Materials/Mossy.frt,"))
		<< taken->Message.CStr();
	const SDiagnostic* below = FindProblem(result, "/Project/Materials/Glow.frtmat.yml");
	ASSERT_NE(below, nullptr);
	EXPECT_TRUE(below->Message.Contains("migrate material-refs")) << below->Message.CStr();
	EXPECT_EQ(project.Read("Materials/Mossy.frtmat.yml"), MossyV4);
	EXPECT_EQ(project.Read("Materials/Камінь.frt"), StoneFrt);
}

// documents refuses a v4-header file with a comment, which the canonical `.frt` cannot keep (decision 18): a person may add
// one between the two steps (decision 16's state). Its bytes and meta stay as they were, no `.frt` appears beside it, the
// problem names the comments, and the clean file beside it is still renamed.
TEST(MigrateMaterials, DocumentsRefusesAV4HeaderFileWithACommentAndStillRenamesTheCleanOne)
{
	CMaterialProject project("Нотатка в матеріалі");
	project.WriteAsset("Materials/Камінь.frtmat.yml", StoneV4, StoneGuid);
	const FString noted = FString(MossyV4).Replace("\nroughness: 1\n", "\nroughness: 1  # hand note\n");
	ASSERT_NE(noted, FString(MossyV4));
	project.WriteAsset("Materials/Mossy.frtmat.yml", noted, MossyGuid);
	const FString notedMeta = project.Read("Materials/Mossy.frtmat.yml.meta");
	CMigrateRig rig(project, true);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Documents();
	EXPECT_FALSE(result.bComplete);
	EXPECT_EQ(result.Changed, 1u) << Describe(result).CStr();
	EXPECT_EQ(result.Refused, (std::vector<FString> { "/Project/Materials/Mossy.frtmat.yml" }))
		<< Describe(result).CStr();
	const SDiagnostic* comments = FindProblem(result, "/Project/Materials/Mossy.frtmat.yml");
	ASSERT_NE(comments, nullptr) << Describe(result).CStr();
	EXPECT_TRUE(comments->Message.Contains("comments")) << comments->Message.CStr();
	EXPECT_EQ(project.Read("Materials/Mossy.frtmat.yml"), noted);
	EXPECT_EQ(project.Read("Materials/Mossy.frtmat.yml.meta"), notedMeta);
	EXPECT_FALSE(project.Exists("Materials/Mossy.frt"));
	EXPECT_FALSE(project.Exists("Materials/Mossy.frt.meta"));
	EXPECT_EQ(project.Read("Materials/Камінь.frt"), StoneFrt);
	EXPECT_FALSE(project.Exists("Materials/Камінь.frtmat.yml"));
}

// A Move the VCS refuses is VCS002, and nothing is written: every planned file stays where and as it was, the part is not
// complete, and no line or JSON object reports a rename.
TEST(MigrateMaterials, AMoveTheVcsRefusesIsVcs002AndWritesNothing)
{
	CMaterialProject project("Відмова VCS");
	project.WriteAsset("Materials/Камінь.frtmat.yml", StoneV4, StoneGuid);
	project.WriteAsset("Materials/Mossy.frtmat.yml", MossyV4, MossyGuid);
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	CMigrateRig rig(project, true);
	ASSERT_TRUE(rig.bOpened);
	rig.Vcs.Refuse("Move", EVcsError::Failed, "the index is locked");
	const SMigrateResult result = rig.Documents();
	EXPECT_FALSE(result.bComplete);
	EXPECT_EQ(result.Refused.size(), 2u) << Describe(result).CStr();
	EXPECT_TRUE(std::any_of(result.Problems.begin(), result.Problems.end(), [] (const SDiagnostic& Problem)
	{
		return Problem.Code == Vcs002;
	})) << Describe(result).CStr();
	EXPECT_EQ(SnapshotFiles(project.Root()), before);
	EXPECT_FALSE(rig.Output.Has(".frtmat.yml -> ")) << rig.Output.Joined().CStr();
	EXPECT_EQ(rig.Output.Json.size(), 0u);
}

// Through git's provider: once staged, git finds the material and its meta renamed (no file deleted), the `.frt` written
// after the move.
TEST(MigrateMaterials, DocumentsRenamesThroughGitSoGitFindsEachMaterialAndItsMetaRenamed)
{
	const std::optional<std::filesystem::path> git = platform::FindOnPath("git");
	if (!git.has_value())
	{
		GTEST_SKIP() << "no git.exe on PATH";
	}
	CMaterialProject project("Git матеріали");
	project.WriteAsset("Materials/Камінь.frtmat.yml", StoneV4, StoneGuid);
	const std::filesystem::path repository = project.Root();
	ASSERT_EQ(test::RunGit(*git, repository, { "init", "-q" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(*git, repository, { "add", "-A" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(*git, repository, { "commit", "-q", "-m", "materials" }).ExitCode, 0);
	CGitVcsProvider provider;
	ASSERT_TRUE(provider.Detect(FString::FromPath(project.Content())));

	CMigrateRig rig(project, true, &provider);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Documents();
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(project.Read("Materials/Камінь.frt"), StoneFrt);
	// Git's provider renames plainly (`git mv` only for a case-only rename, M4), and git finds each rename by its content.
	ASSERT_EQ(test::RunGit(*git, repository, { "add", "-A", "--", "Content" }).ExitCode, 0);
	const test::SProcessResult status =
		test::RunGit(*git, repository, { "diff", "--cached", "--name-status", "-M20%" });
	ASSERT_EQ(status.ExitCode, 0) << status.Errors.CStr();
	EXPECT_TRUE(status.Output.Contains("Content/Materials/Камінь.frtmat.yml.meta\tContent/Materials/Камінь.frt.meta"))
		<< status.Output.CStr();
	EXPECT_TRUE(status.Output.Contains("Content/Materials/Камінь.frtmat.yml\tContent/Materials/Камінь.frt\n"))
		<< status.Output.CStr();
	EXPECT_FALSE(status.Output.Contains("\nD\t") || status.Output.StartsWith("D\t"))
		<< "no file deleted: " << status.Output.CStr();
}

// Under the None provider (no VCS: plain file operations) both steps write the same files: the legacy material becomes its
// `.frt` and its meta its `.frt.meta`, with the GUID kept and the old path among FormerPaths.
TEST(MigrateMaterials, BothStepsRunUnderTheNoneProvider)
{
	CMaterialProject project("Без VCS");
	project.WriteAsset("Materials/Камінь.frtmat.yml", StoneBytes, StoneGuid);
	CMigrateRig rig(project, true, nullptr, true);
	ASSERT_TRUE(rig.bOpened);
	ASSERT_EQ(rig.Context().Provider, nullptr);
	const SMigrateResult refs = rig.Refs();
	EXPECT_TRUE(refs.bComplete) << Describe(refs).CStr();
	EXPECT_EQ(project.Read("Materials/Камінь.frtmat.yml"), StoneV4);
	const SMigrateResult documents = rig.Documents();
	EXPECT_TRUE(documents.bComplete) << Describe(documents).CStr();
	EXPECT_EQ(project.Read("Materials/Камінь.frt"), StoneFrt);
	EXPECT_FALSE(project.Exists("Materials/Камінь.frtmat.yml"));
	const std::optional<SAssetMeta> meta = project.ReadMeta("Materials/Камінь.frt");
	ASSERT_TRUE(meta.has_value());
	EXPECT_EQ(meta->Guid.ToString(), StoneGuid);
	EXPECT_EQ(meta->FormerPaths, (std::vector<FString> { "/Project/Materials/Камінь.frtmat.yml" }));
}

// A second `migrate --all` (both steps available, as C7's builds have them) changes no byte or modification time, the
// ledger's included, and reports 0 files; the first recorded both names, and texture-colorspaces' (available since C8;
// it finds Rock.png already in the Srgb space the albedo slot needs) and model-materials' (available since C9; --all
// runs it last, and the project has no model).
TEST(MigrateMaterials, ASecondMigrateAllChangesNoByteOrTimeAndReportsNoFile)
{
	std::vector<SMigrationStep> table(GetMigrationSteps().begin(), GetMigrationSteps().end());
	for (SMigrationStep& step : table)
	{
		step.bAvailable = step.bAvailable || FStringView(step.Milestone) == "M7";
	}
	SetMigrationStepsForTest(table);
	struct SPutBack
	{
		~SPutBack () { SetMigrationStepsForTest({}); }
	} putBack;

	CMaterialProject project("Двічі все");
	project.WriteAsset("Materials/Камінь.frtmat.yml", StoneBytes, StoneGuid);
	FString ledger;
	const FString recorded[] = { FString("metas") };
	ASSERT_TRUE(EmitMigrations(recorded, ledger));
	test::rules::WriteFile(GetMigrationsPath(project.Root()), ledger);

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
	ASSERT_EQ(first.size(), 4u);
	EXPECT_EQ(first[0].Changed, 1u) << Describe(first[0]).CStr();
	EXPECT_EQ(first[1].Changed, 1u) << Describe(first[1]).CStr();
	EXPECT_EQ(first[2].Changed, 0u) << Describe(first[2]).CStr();
	EXPECT_EQ(first[3].Changed, 0u) << Describe(first[3]).CStr();
	EXPECT_EQ(project.Read("Materials/Камінь.frt"), StoneFrt);
	FString after;
	const FString all[] = {
		FString("documents.input"), FString("documents.material"), FString("material-refs"), FString("metas"),
		FString("model-materials"), FString("texture-colorspaces")
	};
	ASSERT_TRUE(EmitMigrations(all, after));
	EXPECT_EQ(ReadText(GetMigrationsPath(project.Root())), after);

	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(project.Root());
	std::vector<SMigrateResult> second;
	EXPECT_TRUE(runAll(second));
	EXPECT_TRUE(second.empty()) << "--all runs no recorded step";
	for (const SMigrationStep* step : { FindMigrationStep("material-refs"), FindMigrationStep("documents") })
	{
		ASSERT_NE(step, nullptr);
		const SMigrationStep* steps[] = { step };
		CMigrateRig rig(project, true);
		ASSERT_TRUE(rig.bOpened);
		uint32 changed = ~0u;
		EXPECT_TRUE(RunMigrations(
			steps, rig.Context(), [&] (const SMigrationStep&, const SMigrateResult& Result, const SMigrationStep*)
		{
			changed = Result.Changed;
		})) << "a named step runs again";
		EXPECT_EQ(changed, 0u) << step->Name.CStr();
	}
	EXPECT_EQ(SnapshotFiles(project.Root()), before);
}

// A root with no legacy material (the engine's) is complete with nothing changed, under both steps.
TEST(MigrateMaterials, ARootWithNoLegacyMaterialIsCompleteWithNothingChanged)
{
	CMaterialProject project("Без матеріалів");
	CMigrateRig rig(project, true);
	ASSERT_TRUE(rig.bOpened);
	for (const SMigrateResult& result : { rig.Refs(), rig.Documents() })
	{
		EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 0u);
		EXPECT_TRUE(result.Refused.empty());
	}
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
}

#else

TEST(MigrateMaterials, IsADevTool)
{
	GTEST_SKIP()
		<< "the material migrations, their compare and the recording reader are dev tools (FRT_WITH_DEV_TOOLS)";
}

#endif
