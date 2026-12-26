// `migrate model-materials` (Assets/Meta/MigrateModels.h; AssetManager-Design §14.3, §14.8; M9a decision 39; piece T9), in
// process through a real registry opened as `migrate` opens it (a writer with a recording provider, Git's or none, or for a
// dry run a reader) and the step's own build service over a DDC of the test's (FRT_DDC_DIR). Invariants:
// - Demo, in place and read-only, with its frozen recordings (MaterialUses-Demo.txt) as a dry run: 30 documents owned by
//   model call sites (Sponza 26, Duck 2, Skull 2), 4 standalone, 0 mixed; every call site compares equal; each label is
//   decision 39's (Sponza_mat1 -> #3, Sponza_mat12 -> #2, Sponza_mat25 -> #default, Duck's blinn3-fx, Skull's defaultMat);
//   Duck_mat1 and scene_mat1 (the models' #default) take their recorded override as albedo.texture; nothing is written and
//   nothing appended to BuildState. Once C9 has migrated Demo the same run finds every document migrated already: 0 files.
// - a copy of Duck/ before the migration (its documents and meta written from their pre-migration bytes, since C9 migrates
//   the template's) with its two recorded call sites: each document gains `base:` naming its label (Duck_mat0 ->
//   blinn3-fx, Duck_mat1 -> #default) and keeps every authored key; Duck_mat1, whose base has no base colour texture and
//   which sets none, takes its recorded override as albedo.texture; Duck.gltf.meta keeps its GUID and gains the two Remap
//   entries in Assimp index order (the meta writer); the documents and the meta go through one CheckOut; a second run in a
//   new registry, the named step through the dispatcher once the ledger records it, writes nothing and changes no byte or
//   time, Local/ included, with no comparison;
// - a synthetic glTF whose primitives use its three materials out of document order: labels follow Assimp's retrieval
//   order (its _mat1 is the material retrieved second, not glTF #1), #default last, and the Remap entries follow it; the
//   recorded override is written only where neither the document nor its base has a base colour texture; every recorded
//   call site's planned document, built through the transient build, equals the old read; an override whose texture has a
//   variant of the albedo slot's space is written as that variant, as the pre-M9a runtime claimed it (validate clean);
// - ownership comes from the recordings: one model call site migrates, a document a model and standalone code both use
//   is refused (its bytes kept), a standalone-only one and a `_mat<N>` beside the model no use names are left;
// - a forced mismatch (the recorded-default seam) aborts before any write, Local/ included, the dispatcher answering
//   incomplete (AssetTool exits 1) and recording nothing, printing decision 39's line and its remedy; writing the printed
//   `metallic: 0.25` into the document lets the next run migrate it, keeping that key, and record the step;
// - a document whose base: is in place while its Remap entry is not (a plan merged by hand) is built as it is and
//   compared before the entry is written; a base: naming the material by its native id is written again by label;
// - a dry run writes nothing, appends nothing to BuildState, and prints the plan and the comparison;
// - refusals, each naming its remedy: a root that does not record material-refs and documents.material; `_mat<N>`
//   documents and no --material-uses (the M7/M8 engine's recorder, or Demo's frozen golden), while a root that recorded the
//   step leaves them as standalone, and without recordings a `.glb` model's documents and a document without its Remap
//   entry count as unmigrated; a document with comments (its planned bytes printed once they compare equal, the others
//   migrated; the merged plan then writes only its Remap entry); a model without a meta, its documents and its `-` call
//   sites alike; an owned document whose meta does not read (a provisional GUID); a `-` call site whose default differs
//   from the model's material (create the empty document: the next run owns it by its `.frt` spelling and writes the
//   override), while one whose default equals it, a texture and its derived flag included, is no refusal;
// - through the dispatcher the ledger records model-materials, the Model builder's import table then names both documents'
//   GUIDs (the Remap applied) and `validate` reports no MIG002; Git's provider and none write the same three files;
// - the step's builds read no BuildState: a root whose BuildState names values the step's DDC lacks (its owner built into
//   another DDC) is planned as it is without that BuildState, which stays as it was; a transient build that failed on a
//   DDC value a crash damaged is built again once the build service repaired it; every "does not build" refusal carries
//   the build's failure (here Assimp's, for a model whose buffer is gone).
// Every case skips in Release: the migration, the recordings' reader and the build service are dev tools.
#include <gtest/gtest.h>

#include "TestCommon.h"

#if FRT_WITH_DEV_TOOLS
#include <algorithm>
#include <filesystem>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

#include "../Importers/ImporterTestUtils.h"
#include "../Vcs/GitTestUtils.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Builders/ModelBuildTestSupport.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/MaterialMigrationCompare.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaVerbs.h"
#include "Assets/Meta/MigrateModels.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Vcs/GitVcsProvider.h"
#include "Assets/Vcs/RecordingVcsProvider.h"
#include "EnginePaths.h"
#include "Graphics/Render/MaterialData.h"
#include "Graphics/Render/MaterialFields.h"
#include "Graphics/Render/MaterialUseReader.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"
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
	return bytes.has_value()
		? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
		: FString();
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

	[[nodiscard]] uint32 Count (FStringView Text) const
	{
		return static_cast<uint32>(
			std::count_if(Lines.begin(), Lines.end(), [&] (const FString& Line) { return Line.Contains(Text); }));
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
		// A writer's scan leaves a worker writing Rules.cache, which Flush does not wait for. Several tests list every file of the
		// project before and after a step, so what is no step's doing has to be on disk once the rig is there.
		bOpened = Registry->WaitForInitialScan(120.0) && Registry->Flush(120.0)
			&& Pool.PumpUntil([this] { return Pool.IsIdle(); }, 120.0);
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
		return MigrateModelMaterials(Context(Uses));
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


// A directory of its own for the step's DDC (FRT_DDC_DIR, which CDerivedDataCache::OpenDefault reads), removed after.
class CScopedDdc
{
public:
	explicit CScopedDdc (FStringView Name)
		: Dir(std::filesystem::temp_directory_path()
			/ FString::Format("FRT Міграція DDC {} {}", Name, platform::GetCurrentProcessId()).ToPath())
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


class CModelProject
{
public:
	explicit CModelProject (FStringView Name)
		: Tree(Name)
	{
		WriteLedger({ "documents.material", "material-refs", "metas", "texture-colorspaces" });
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

	test::rules::CRulesTree Tree;
};


// Every project file's bytes and modification time, Local/ included, but Git's own files and the registry's own journal
// (Local/Assets/AssetRegistry.*: the host's registry, a writer, commits to it whether or not a step runs).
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
		if (entry.is_regular_file(ec) && !relative.empty() && *relative.begin() != FStringView(".git").ToPath()
			&& !FString::FromPath(relative.filename()).View().StartsWith("AssetRegistry."))
		{
			auto bytes = platform::ReadFileBytesUncached(entry.path());
			EXPECT_TRUE(bytes.has_value()) << entry.path();
			const auto time = entry.last_write_time(ec);
			EXPECT_FALSE(ec) << entry.path() << ": " << ec.message();
			files.emplace(entry.path(), SFileState { bytes ? std::move(*bytes) : std::vector<uint8> {}, time });
		}
	}
	EXPECT_FALSE(ec) << Root << ": " << ec.message();
	return files;
}

// The paths whose bytes or time differ between two snapshots (added and removed ones too), for failure messages.
FString DescribeChanges (
	const std::map<std::filesystem::path, SFileState>& Before,
	const std::map<std::filesystem::path, SFileState>& After)
{
	FString text;
	for (const auto& [path, state] : After)
	{
		const auto found = Before.find(path);
		if (found == Before.end() || !(found->second == state))
		{
			text += found == Before.end() ? "added " : found->second.Bytes != state.Bytes ? "changed " : "touched ";
			text += FString::FromPath(path);
			text += '\n';
		}
	}
	for (const auto& [path, state] : Before)
	{
		if (!After.contains(path))
		{
			text += "removed ";
			text += FString::FromPath(path);
			text += '\n';
		}
	}
	return text;
}

constexpr FStringLiteral DuckModel = "Models/Duck/Duck.gltf";
constexpr FStringLiteral DuckMeta = "Models/Duck/Duck.gltf.meta";
constexpr FStringLiteral DuckMat0 = "Models/Duck/Duck_mat0.frt";
constexpr FStringLiteral DuckMat1 = "Models/Duck/Duck_mat1.frt";
constexpr FStringLiteral DuckTexture = "/Project/Models/Duck/DuckCM.png";
constexpr FStringLiteral DuckModelGuid = "38cc1301eff24814951eedafd5800f8d";
constexpr FStringLiteral DuckMat0Guid = "a5737728d59f41aa91114cc08654f84b";
constexpr FStringLiteral DuckMat1Guid = "835eb0dbdb1045eb90a47e76cbc6a92f";
constexpr FStringLiteral DuckTextureGuid = "66d6cc786ffc48999852aeab007e9eee";
constexpr FStringView DuckWrites[] = { DuckMeta, DuckMat0, DuckMat1 };
constexpr FStringLiteral ModelFolder = "Models/Модель";
constexpr FStringLiteral ModelPath = "/Project/Models/Модель/Модель.gltf";
constexpr FStringLiteral ModelGuid = "10000000000040008000000000000001";
constexpr FStringLiteral StoneGuid = "10000000000040008000000000000002";
constexpr FStringLiteral TileGuid = "10000000000040008000000000000003";
constexpr FStringView MaterialGuids[] = {
	"10000000000040008000000000000004", "10000000000040008000000000000005",
	"10000000000040008000000000000006", "10000000000040008000000000000007",
};
constexpr FStringLiteral EmptyMaterial = "$type: frt.Material\n$version: 4\n";

// Demo's Duck as it was before `migrate model-materials` (Demo at 636a397): the two documents and the model meta are
// written from these bytes, not copied, because C9's content commit migrates the template's own (base:, Remap), and a copy
// of those would start every Duck case migrated already.
constexpr FStringLiteral DuckMat0Before =
	"$type: frt.Material\n$version: 4\nalbedo:\n  texture: { $asset: 66d6cc786ffc48999852aeab007e9eee, "
	"path: /Project/Models/Duck/DuckCM.png }\nroughness: 0.9\n";
constexpr FStringLiteral DuckMat1Before =
	"$type: frt.Material\n$version: 4\nalbedo:\n  color: [ 1, 0, 0, 1 ]\nmetallic: 1\nroughness: 0\n";
constexpr FStringLiteral DuckMetaBefore = "FormatVersion: 1\nGuid: 38cc1301eff24814951eedafd5800f8d\n";

// A copy of Demo's Duck/ before the migration: the model, its buffer, its texture and the documents' metas copied from the
// template (no migration changes them), the two documents and the model meta from the pre-migration bytes above.
void CopyDuck (const CModelProject& Project)
{
	const std::filesystem::path source = paths::GetEngineDir() / "Templates" / "Demo" / "Content";
	for (const FStringView file : {
		FStringView(DuckModel), FStringView("Models/Duck/Duck0.bin"), FStringView("Models/Duck/DuckCM.png"),
		FStringView("Models/Duck/DuckCM.png.meta"), FStringView("Models/Duck/Duck_mat0.frt.meta"),
		FStringView("Models/Duck/Duck_mat1.frt.meta")
	})
	{
		const auto bytes = platform::ReadFileBytes(source / file.ToPath());
		ASSERT_TRUE(bytes.has_value()) << file.ToStdString();
		Project.Write(
			file, FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())));
	}
	Project.Write(DuckMat0, DuckMat0Before);
	Project.Write(DuckMat1, DuckMat1Before);
	Project.Write(DuckMeta, DuckMetaBefore);
}

// Demo's recorded Duck call sites (both, or only the lines naming Only).
std::filesystem::path DuckRecordings (const CModelProject& Project, FStringView Only = {})
{
	const FString source =
		ReadText(paths::GetEngineDir() / "Core-Test" / "Assets" / "Golden" / "MaterialUses-Demo.txt");
	FString text("# FRT material uses v1\n");
	uint32 count = 0u;
	for (const FStringView line : source.View().Lines())
	{
		if (line.Contains(" model:/Project/Models/Duck/") && (Only.IsEmpty() || line.Contains(Only)))
		{
			text += line;
			text += '\n';
			++count;
		}
	}
	EXPECT_EQ(count, Only.IsEmpty() ? 2u : 1u);
	const auto file = Project.Tree.Tree.Root / FStringView("Записи качки.txt").ToPath();
	test::rules::WriteFile(file, text);
	return file;
}


// A built material's Header decoded as the material asset type decodes it: its present mask and its data.
struct SBuiltMaterial
{
	uint64 Mask = 0u;
	graphics::SMaterialData Data;
};


// Builds fixture assets through the registry with publication to the test DDC (the one FRT_DDC_DIR names now) and no
// BuildState on disk; or, given an owner root, as that root's owner builds them: its BuildState.log appended.
class CTestBuilds
{
public:
	explicit CTestBuilds (const CMigrateRig& Rig, const std::filesystem::path& OwnerRoot = {})
		: Pool(MakePoolDesc())
	{
		FString error;
		if (!Ddc.OpenDefault(nullptr, &error))
		{
			ADD_FAILURE() << error.CStr();
			return;
		}
		Chunks = std::make_unique<CDdcChunkSource>(Ddc.GetRoot());
		SBuildServiceDesc desc;
		desc.Ddc = &Ddc;
		desc.Registry = Rig.Registry.get();
		desc.Pool = &Pool;
		desc.ChunkSource = Chunks.get();
		desc.Heap = &Heap;
		desc.StateRoot = OwnerRoot;
		desc.bWriter = !OwnerRoot.empty();
		Service = CreateBuildService(desc, &error);
		EXPECT_NE(Service, nullptr) << error.CStr();
	}

	~CTestBuilds ()
	{
		if (Service != nullptr)
		{
			Service->Quiesce();   // an owner's logs compacted and closed, as at its exit
		}
	}

	CTestBuilds (const CTestBuilds&) = delete;
	CTestBuilds& operator= (const CTestBuilds&) = delete;

	[[nodiscard]] std::optional<SBuiltMaterial> BuildMaterial (const SGuid& Model, FStringView Label)
	{
		const auto header = BuildHeader({ Model, MakeSubId(Label) });
		SCookedDataView view;
		if (!header || !ReadCookedDataChunk(*header, view) || view.Header.TypeId != GetCookedTypeId("frt.Material")
			|| view.Payload.size() < 8u)
		{
			ADD_FAILURE() << Label.ToStdString() << " has no cooked frt.Material header";
			return std::nullopt;
		}
		SBuiltMaterial out;
		out.Mask = ReadCookedLe(view.Payload, 0u, 8u);
		std::vector<SAssetId64> ids;
		for (uint32 i = 0u; i < view.ImportCount; ++i)
		{
			const SCookedImport import = view.GetImport(i);
			ids.push_back(MakeAssetId64(SAssetId { import.Guid.IsValid() ? import.Guid : Model, import.SubId }));
		}
		const std::span<const uint8> stream = view.Payload.subspan(8u);
		const reflect::TypeId type = reflect::CTypeRegistry::Get().Find("frt.Material").Type;
		if (reflect::ReadCooked(type, stream, &out.Data, ids) != stream.size())
		{
			ADD_FAILURE() << Label.ToStdString() << " did not decode the whole material stream";
			return std::nullopt;
		}
		return out;
	}

	[[nodiscard]] std::vector<SAssetId> ModelImports (const SGuid& Model)
	{
		const auto header = BuildHeader({ Model, {} });
		SCookedDataView view;
		if (!header || !ReadCookedDataChunk(*header, view))
		{
			ADD_FAILURE() << "the model has no cooked header";
			return {};
		}
		std::vector<SAssetId> imports;
		for (uint32 i = 0u; i < view.ImportCount; ++i)
		{
			const SCookedImport import = view.GetImport(i);
			imports.push_back({ import.Guid, import.SubId });
		}
		return imports;
	}

private:
	[[nodiscard]] std::optional<std::vector<uint8>> BuildHeader (const SAssetId& Asset)
	{
		if (Service == nullptr)
		{
			return std::nullopt;
		}
		const SAssetId64 id = MakeAssetId64(Asset);
		if (Service->EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::None, 120.0) != EEnsureResult::Ready)
		{
			FString error;
			(void)Service->GetFailure(id, error);
			ADD_FAILURE() << error.CStr();
			return std::nullopt;
		}
		const auto locations = Service->GetLocations(id);
		return locations && !locations->empty()
			? test::models::ReadDdcValue(Ddc.GetRoot(), locations->front())
			: std::nullopt;
	}

	CDerivedDataCache Ddc;
	CAssetHeap Heap;
	jobs::CWorkerPool Pool;
	std::unique_ptr<CDdcChunkSource> Chunks;
	std::unique_ptr<CBuildService> Service;
};


// What the pre-M9a runtime recorded as a model call site's default: the model's imported material (here its build, which
// MaterialFromModelGoldenTest holds equal to ImportMaterial(N)), its textures relative to the model's folder as
// ImportMaterial wrote them.
graphics::SMaterialFields RecordedDefaultOf (
	CMigrateRig& Rig,
	const SBuiltMaterial& Material,
	FStringView Model,
	FStringView ModelFolderMountPath)
{
	const SMigrateContext context = Rig.Context();
	const auto file = context.Mounts->FromMountPath(Model);
	EXPECT_TRUE(file.has_value()) << Model.ToStdString();
	graphics::SMaterialFields fields;
	CMaterialMigrationCompare(context).ReadMaterialData(
		Material.Data, Material.Mask, file.value_or(std::filesystem::path {}), graphics::SMaterialFields(), fields);
	const FString prefix = FString::Format("{}/", ModelFolderMountPath);
	for (FString* path : {
		&fields.BaseColorTexturePath, &fields.EmissiveTexturePath, &fields.MetallicRoughnessTexturePath,
		&fields.NormalTexturePath, &fields.OcclusionTexturePath
	})
	{
		if (path->View().StartsWith(prefix))
		{
			*path = FString(path->View().RightChop(prefix.Len()));
		}
	}
	return fields;
}

// One recorded use (format v1): Guid empty for `-`, Model empty for a standalone call.
graphics::SMaterialUse MakeUse (
	FStringView Guid,
	FStringView MaterialPath,
	FStringView Model,
	uint32 AssimpIndex,
	const graphics::SMaterialFields& Fields)
{
	graphics::SMaterialUse use;
	use.Guid = Guid.IsEmpty() ? SGuid {} : *SGuid::Parse(Guid);
	use.MaterialPath = FString(MaterialPath);
	use.ModelPath = FString(Model);
	use.AssimpIndex = AssimpIndex;
	use.Default = graphics::FormatMaterialDefault(Fields);
	return use;
}

// Uses as a recordings file (format v1: lines sorted by their bytes, distinct), read back once to prove it reads.
std::filesystem::path WriteUses (
	const CModelProject& Project,
	FStringView Name,
	std::vector<graphics::SMaterialUse> Uses)
{
	std::vector<FString> lines;
	for (graphics::SMaterialUse& use : Uses)
	{
		use.DefaultHash = hash::Xxh3_64(use.Default.View());
		const FString formatted = graphics::FormatMaterialUses(std::span(&use, 1u));
		lines.emplace_back(formatted.View().RightChop(graphics::MaterialUsesHeader.Len() + 1u));
	}
	std::sort(lines.begin(), lines.end(), [] (const FString& A, const FString& B) { return A.View() < B.View(); });
	lines.erase(std::unique(lines.begin(), lines.end()), lines.end());
	FString text("# FRT material uses v1\n");
	for (const FString& line : lines)
	{
		text += line;
	}
	std::vector<graphics::SMaterialUse> read;
	FString error;
	EXPECT_TRUE(graphics::ReadMaterialUses(text, read, error)) << error.CStr();
	const auto file = Project.Tree.Tree.Root / Name.ToPath();
	test::rules::WriteFile(file, text);
	return file;
}

// A synthetic glTF at <Folder>/<Stem>.gltf with its buffer, and its meta unless Guid is empty.
void WriteModel (
	const CModelProject& Project,
	FStringView Folder,
	FStringView Stem,
	FStringView Guid,
	const test::models::SGltfDesc& Desc)
{
	std::vector<uint8> buffer;
	const FString json = test::models::WriteGltfJson(Desc, buffer);
	const FString model = FString::Format("{}/{}.gltf", Folder, Stem);
	if (Guid.IsEmpty())
	{
		Project.Write(model, json);
	}
	else
	{
		Project.WriteAsset(model, json, Guid);
	}
	Project.Write(
		FString::Format("{}/{}", Folder, Desc.BufferUri),
		FStringView(reinterpret_cast<const char*>(buffer.data()), static_cast<uint32>(buffer.size())));
}

// A binary glTF holding Json as its only chunk (padded with spaces to four bytes, as the format asks): enough for a
// Model.Gltf record and its labels.
std::vector<uint8> MakeGlb (FStringView Json)
{
	const uint32 jsonBytes = (Json.Len() + 3u) & ~3u;
	std::vector<uint8> glb;
	const auto u32 = [&] (uint32 Value)
	{
		glb.insert(glb.end(), { uint8(Value), uint8(Value >> 8u), uint8(Value >> 16u), uint8(Value >> 24u) });
	};
	u32(GlbMagic);
	u32(2u);
	u32(GlbHeaderBytes + GlbChunkHeaderBytes + jsonBytes);
	u32(jsonBytes);
	u32(GlbJsonChunkType);
	glb.insert(glb.end(), Json.AsBytes().begin(), Json.AsBytes().end());
	glb.resize(GlbHeaderBytes + GlbChunkHeaderBytes + jsonBytes, uint8(' '));
	return glb;
}

test::models::SGltfDesc MakeUnnamedModel (uint32 MaterialCount)
{
	test::models::SGltfDesc desc;
	desc.Materials.resize(MaterialCount);
	desc.Meshes.emplace_back();
	for (uint32 i = 0u; i < MaterialCount; ++i)
	{
		desc.Meshes.front().push_back(test::models::MakeQuad(static_cast<float>(i), 1.0f, static_cast<int32>(i)));
	}
	return desc;
}

FString MaterialPath (uint32 Index, FStringView Extension = ".frt")
{
	return FString::Format("{}/Модель_mat{}{}", ModelFolder, Index, Extension);
}

FString MountPath (FStringView Relative)
{
	return FString::Format("/Project/{}", Relative);
}

void ExpectReference (reflect::HDataNode Node, FStringView Guid, FStringView Sub, FStringView Path)
{
	SArchiveRef reference;
	ASSERT_TRUE(reflect::ReadAssetRefNode(Node, reference)) << Path.ToStdString();
	EXPECT_EQ(reference.Id.Guid, *SGuid::Parse(Guid));
	EXPECT_EQ(reference.Sub, Sub);
	EXPECT_EQ(reference.Path, Path);
}

bool HasProblem (const SMigrateResult& Result, FStringView Subject, std::initializer_list<FStringView> Texts)
{
	return std::any_of(Result.Problems.begin(), Result.Problems.end(), [&] (const SDiagnostic& Problem)
	{
		return Problem.Subject == Subject
			&& std::all_of(
				Texts.begin(), Texts.end(), [&] (FStringView Text) { return Problem.Message.Contains(Text); });
	});
}


// The forced-mismatch seam on for one document, off again on every way out.
class CScopedMetallic
{
public:
	CScopedMetallic (FStringView MountPath, float Value) { SetModelMaterialsRecordedMetallicForTest(MountPath, Value); }
	~CScopedMetallic () { SetModelMaterialsRecordedMetallicForTest({}, 0.0f); }
	CScopedMetallic (const CScopedMetallic&) = delete;
	CScopedMetallic& operator= (const CScopedMetallic&) = delete;
};


// A step table of the test's, the engine's back on every way out.
class CScopedMigrationSteps
{
public:
	explicit CScopedMigrationSteps (std::span<const SMigrationStep> Steps) { SetMigrationStepsForTest(Steps); }
	~CScopedMigrationSteps () { SetMigrationStepsForTest({}); }
	CScopedMigrationSteps (const CScopedMigrationSteps&) = delete;
	CScopedMigrationSteps& operator= (const CScopedMigrationSteps&) = delete;
};


// The model-materials step available, as C9's availability commit makes it (the engine's table names its milestone until then).
constexpr SMigrationStep ModelMaterialsTable[] = { { "model-materials", "M9a", true, {}, &MigrateModelMaterials } };

/**
 * `FRT.bat assets migrate model-materials` in process: the step planned by name (a named step runs even when the ledger
 * records it, unlike --all) and run through the dispatcher, which records it once complete. The dispatcher's answer is the
 * commandlet's exit status: true is 0, false is 1 (MetaCommandlets.cpp, `bComplete ? ExitSuccess : ExitProblems`). Out is
 * the step's result as the dispatcher reports it.
 */
bool RunNamedStep (CMigrateRig& Rig, std::span<const std::filesystem::path> Uses, SMigrateResult& Out)
{
	const CScopedMigrationSteps steps(ModelMaterialsTable);
	const SMigratePlan plan = PlanMigrations("model-materials", Rig.Root);
	EXPECT_TRUE(plan.Error.IsEmpty() && plan.InternalError.IsEmpty() && plan.UsageError.IsEmpty())
		<< plan.Error.CStr() << plan.InternalError.CStr() << plan.UsageError.CStr();
	if (plan.Steps.size() != 1u)
	{
		ADD_FAILURE() << "the named step is planned once, recorded or not: " << plan.Steps.size() << " step(s)";
		return false;
	}
	uint32 reported = 0u;
	const bool bComplete = RunMigrations(
		plan.Steps, Rig.Context(Uses), [&] (const SMigrationStep&, const SMigrateResult& Result, const SMigrationStep*)
	{
		Out = Result;
		++reported;
	});
	EXPECT_EQ(reported, 1u);
	return bComplete;
}
}


// Demo in place and read-only, as C9 runs it first: a dry run over the frozen recordings. Reading Demo in place scans its
// 56 MB of images and the step translates Sponza, Duck and Skull through its build service, so this case runs for several
// seconds (longer in Debug); it writes nothing in the template (a reader registry and a dry run) and builds into a DDC
// of its own. It reads no Templates/Demo/Local/Assets/BuildState.log either, so a BuildState some other run left there
// with its own DDC (a gate's) gives the same answer.
TEST(MigrateModels, DemosDryRunInPlaceOwnsThirtyDocumentsComparesEveryCallSiteEqualAndWritesNothing)
{
	const CScopedDdc ddc("Demo");
	const std::filesystem::path root = paths::GetEngineDir() / "Templates" / "Demo";
	const std::filesystem::path uses[] = {
		paths::GetEngineDir() / "Core-Test" / "Assets" / "Golden" / "MaterialUses-Demo.txt"
	};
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
	EXPECT_TRUE(rig.Output.Has(
		"ownership from the 34 use(s) recorded in 1 file(s) (--material-uses): 30 document(s) owned by a model call site, "
		"4 standalone, 0 mixed"))
		<< rig.Output.Joined().CStr();
	EXPECT_EQ(rig.Output.Count("migrate model-materials: "), 0u)
		<< "no call site differs: " << rig.Output.Joined().CStr();
	for (const FStringView standalone : {
		FStringView("/Project/Models/Floor/floor_mat0.frt"), FStringView("/Project/Models/Pillar/pillar_mat0.frt"),
		FStringView("/Project/Models/Cube/cube_mat0.frt"), FStringView("/Project/Light/light_mat0.frt")
	})
	{
		EXPECT_TRUE(rig.Output.Has(FString::Format("left  {} (standalone uses only)", standalone)))
			<< standalone.ToStdString();
	}
	if (result.Changed == 0u)
	{
		// C9 has committed the migrated content: every document and Remap entry is in place, so nothing is compared.
		EXPECT_TRUE(
			rig.Output.Has("30 owned document(s): 0 document(s) and 0 model meta(s) to write, 30 migrated already"))
			<< rig.Output.Joined().CStr();
	}
	else
	{
		EXPECT_EQ(result.Changed, 33u) << "30 documents and three model metas: " << rig.Output.Joined().CStr();
		EXPECT_TRUE(rig.Output.Has(
			"30 owned document(s): 30 document(s) and 3 model meta(s) to write, 0 migrated already; 4 standalone, 0 mixed"))
			<< rig.Output.Joined().CStr();
		EXPECT_EQ(rig.Output.Count("compared equal over 1 call site(s))"), 30u) << rig.Output.Joined().CStr();
		const auto planned = [&] (FStringView Document, FStringView Base)
		{
			EXPECT_TRUE(rig.Output.Has(FString::Format("would write  {} (base: {}", Document, Base)))
				<< Document.ToStdString() << "\n"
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
		planned(
			"/Project/Models/Duck/Duck_mat1.frt",
			"/Project/Models/Duck/Duck.gltf#material:#default; albedo.texture: /Project/Models/Duck/DuckCM.png, "
			"the recorded override;");
		planned("/Project/Models/Skull/scene_mat0.frt", "/Project/Models/Skull/scene.gltf#material:defaultMat;");
		planned(
			"/Project/Models/Skull/scene_mat1.frt",
			"/Project/Models/Skull/scene.gltf#material:#default; albedo.texture: "
			"/Project/Models/Skull/textures/defaultMat_baseColor.jpeg, the recorded override;");
		EXPECT_EQ(rig.Output.Count("the recorded override"), 2u)
			<< "only the two #default materials lack a base colour texture: " << rig.Output.Joined().CStr();
		EXPECT_TRUE(rig.Output.Has(
			"would write  /Project/Models/Duck/Duck.gltf.meta (SubAssets.Remap: material:blinn3-fx -> Duck_mat0.frt, "
			"material:#default -> Duck_mat1.frt)"))
			<< rig.Output.Joined().CStr();
		EXPECT_TRUE(rig.Output.Has(", 0 BuildState append(s)"))
			<< "a dry run appends nothing: " << rig.Output.Joined().CStr();
	}
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	EXPECT_EQ(ReadText(GetMigrationsPath(root)), ledger);
	EXPECT_EQ(ReadText(root / "Content" / "Models" / "Duck" / "Duck.gltf.meta"), duckMeta);
}

// The Duck documents keep their authored fields and the appended default gains the recorded texture so both old calls read
// the same values. The documents and Remap are checked out together, and a fresh registry skips a fully migrated copy.
TEST(MigrateModels, ADuckCopyIsMigratedItsDefaultTakesTheRecordedOverrideAndASecondRunWritesNothing)
{
	const CScopedDdc ddc("Качка");
	CModelProject project("Копія качки");
	CopyDuck(project);
	const std::filesystem::path uses[] = { DuckRecordings(project) };
	{
		CMigrateRig rig(project.Tree.Resolve(), project.Root(), true);
		ASSERT_TRUE(rig.bOpened);
		const SMigrateResult result = rig.Run(uses);
		ASSERT_TRUE(result.bComplete) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 3u);

		reflect::CDataTree mat0;
		ASSERT_TRUE(reflect::ParseYaml(project.Read(DuckMat0), mat0));
		ExpectReference(mat0.GetRoot().Find("base"), DuckModelGuid, "material:blinn3-fx", MountPath(DuckModel));
		ExpectReference(mat0.GetRoot().Find("albedo.texture"), DuckTextureGuid, {}, DuckTexture);
		EXPECT_EQ(mat0.GetRoot().Find("roughness").AsDouble(), 0.9);

		reflect::CDataTree mat1;
		ASSERT_TRUE(reflect::ParseYaml(project.Read(DuckMat1), mat1));
		ExpectReference(mat1.GetRoot().Find("base"), DuckModelGuid, "material:#default", MountPath(DuckModel));
		ExpectReference(mat1.GetRoot().Find("albedo.texture"), DuckTextureGuid, {}, DuckTexture);
		const reflect::HDataNode color = mat1.GetRoot().Find("albedo.color");
		ASSERT_EQ(color.GetCount(), 4u);
		EXPECT_EQ(color.GetValue(0u).AsDouble(), 1.0);
		EXPECT_EQ(color.GetValue(1u).AsDouble(), 0.0);
		EXPECT_EQ(color.GetValue(2u).AsDouble(), 0.0);
		EXPECT_EQ(color.GetValue(3u).AsDouble(), 1.0);
		EXPECT_EQ(mat1.GetRoot().Find("metallic").AsDouble(), 1.0);
		EXPECT_EQ(mat1.GetRoot().Find("roughness").AsDouble(), 0.0);

		SMetaParseResult meta;
		ParseMeta(project.Read(DuckMeta), meta);
		ASSERT_EQ(meta.State, EMetaParseState::Ok);
		EXPECT_EQ(meta.Meta.Guid, *SGuid::Parse(DuckModelGuid));
		const reflect::HDataNode remap = meta.Meta.SubAssets.GetRoot().Find("Remap");
		ASSERT_EQ(remap.GetCount(), 2u);
		EXPECT_EQ(remap.GetKey(0u), "material:blinn3-fx");
		EXPECT_EQ(remap.GetKey(1u), "material:#default");
		ExpectReference(remap.GetValue(0u), DuckMat0Guid, {}, MountPath(DuckMat0));
		ExpectReference(remap.GetValue(1u), DuckMat1Guid, {}, MountPath(DuckMat1));

		const auto writes = rig.Vcs.GetWriteCalls();
		ASSERT_EQ(writes.size(), 1u);
		EXPECT_EQ(writes[0].Name, "CheckOut");
		// One CheckOut for the root's whole op: the three written files (the writer may name each one's pair with it), and
		// nothing outside the Duck folder.
		FString checkedOut;
		for (const FString& written : writes[0].Files)
		{
			checkedOut += written;
			checkedOut += "; ";
			EXPECT_TRUE(written.Contains("/Models/Duck/") || written.Contains("Models" "\\" "Duck" "\\"))
				<< written.CStr();
		}
		for (const FStringView file : DuckWrites)
		{
			const FStringView leaf = GetMountPathLeaf(file);
			EXPECT_TRUE(std::any_of(
				writes[0].Files.begin(), writes[0].Files.end(),
				[&] (const FString& Written) { return Written.EndsWith(leaf); }))
				<< file.ToStdString() << " in " << checkedOut.CStr();
		}
		EXPECT_TRUE(rig.Output.Has(
			"wrote  /Project/Models/Duck/Duck_mat1.frt (base: /Project/Models/Duck/Duck.gltf#material:#default; "
			"albedo.texture: /Project/Models/Duck/DuckCM.png, the recorded override; compared equal over 1 call site(s))"));
	}

	// The second run is `migrate model-materials` once the ledger records the step: the named step still runs (through the
	// dispatcher, as AssetTool runs it) and writes nothing, the ledger and Local/ included.
	project.WriteLedger({ "documents.material", "material-refs", "metas", "texture-colorspaces", "model-materials" });
	const auto before = SnapshotFiles(project.Root());
	{
		CMigrateRig again(project.Tree.Resolve(), project.Root(), true);
		ASSERT_TRUE(again.bOpened);
		SMigrateResult result;
		EXPECT_TRUE(RunNamedStep(again, uses, result)) << Describe(result).CStr();
		EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 0u);
		EXPECT_TRUE(again.Vcs.GetWriteCalls().empty());
		EXPECT_TRUE(again.Output.Has("0 document(s) and 0 model meta(s) written, 2 migrated already"))
			<< again.Output.Joined().CStr();
	}
	{
		const auto now = SnapshotFiles(project.Root());
		EXPECT_TRUE(now == before) << DescribeChanges(before, now).CStr();
	}
}

// The step judges from the sources and this process's DDC alone, never from the root's BuildState: here the copy's owner
// built Duck's Translate step and both materials into a DDC that is gone by the dry run (as a gate's private DDC, another
// FRT_DDC_DIR or a collected store leave it), so BuildState.log names an intermediate and two Headers no file of the step's
// DDC holds. The dry run plans both documents as it does without that BuildState, translating Duck again, and leaves
// BuildState.log as it was. Before the fix the step read that BuildState: Duck_mat1 was refused because its base "does not
// build" with no reason (its stale entry published a Header no file holds) and Duck_mat0 because its transient build failed
// on its base's stale step with nothing said, as Demo's dry run was in a worktree whose Templates/Demo/Local held a gate's
// BuildState.
TEST(MigrateModels, ARootWhoseBuildStateNamesValuesItsDdcLacksIsPlannedAsWithoutIt)
{
	const CScopedDdc ddc("Чужий стан");
	CModelProject project("Чужий стан збірки");
	CopyDuck(project);
	const std::filesystem::path uses[] = { DuckRecordings(project) };
	const std::filesystem::path state = GetBuildStatePath(project.Root());
	{
		const CScopedDdc ownerDdc("Власника");
		CMigrateRig owner(project.Tree.Resolve(), project.Root(), false);
		ASSERT_TRUE(owner.bOpened);
		CTestBuilds builds(owner, project.Root());
		ASSERT_TRUE(builds.BuildMaterial(*SGuid::Parse(DuckModelGuid), "material:blinn3-fx").has_value());
		ASSERT_TRUE(builds.BuildMaterial(*SGuid::Parse(DuckModelGuid), "material:#default").has_value());
	}
	const FString stateBefore = ReadText(state);
	ASSERT_TRUE(stateBefore.Contains("material:blinn3-fx") && stateBefore.Contains("material:#default"))
		<< "the owner's BuildState names both materials";

	CMigrateRig rig(project.Tree.Resolve(), project.Root(), false);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Run(uses);
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr() << rig.Output.Joined().CStr();
	EXPECT_TRUE(result.Refused.empty()) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 3u) << rig.Output.Joined().CStr();
	EXPECT_TRUE(rig.Output.Has(
		"would write  /Project/Models/Duck/Duck_mat0.frt (base: /Project/Models/Duck/Duck.gltf#material:blinn3-fx; compared "
		"equal over 1 call site(s))"))
		<< rig.Output.Joined().CStr();
	EXPECT_TRUE(rig.Output.Has(
		"would write  /Project/Models/Duck/Duck_mat1.frt (base: /Project/Models/Duck/Duck.gltf#material:#default; "
		"albedo.texture: /Project/Models/Duck/DuckCM.png, the recorded override; compared equal over 1 call site(s))"))
		<< rig.Output.Joined().CStr();
	EXPECT_TRUE(rig.Output.Has("built through the step's build service: 1 Translate run(s)"))
		<< "Duck translated again for this DDC: " << rig.Output.Joined().CStr();
	EXPECT_EQ(ReadText(state), stateBefore) << "the dry run neither reads nor writes BuildState.log";
}

// Every "does not build" refusal carries the build's failure: here Duck's buffer is gone, so its Translate step fails
// (Assimp cannot read Duck0.bin) and so does every material of the model. Duck_mat1, whose override needs its base built
// as a stored step, and Duck_mat0, whose planned bytes go through a transient build whose base fails, are each refused with
// that failure in the message. Before the fix Duck_mat0's refusal said only "the transient build's [assets] warning says
// why", and no warning said it.
TEST(MigrateModels, ADocumentWhoseBuildFailsIsRefusedWithTheBuildsFailure)
{
	const CScopedDdc ddc("Збій");
	CModelProject project("Збій збірки");
	CopyDuck(project);
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::remove(project.Abs("Models/Duck/Duck0.bin"), ec)) << ec.message();
	const std::filesystem::path uses[] = { DuckRecordings(project) };
	CMigrateRig rig(project.Tree.Resolve(), project.Root(), false);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Run(uses);
	EXPECT_FALSE(result.bComplete);
	EXPECT_EQ(result.Changed, 0u);
	EXPECT_EQ(result.Refused, (std::vector<FString> { MountPath(DuckMat1), MountPath(DuckMat0) }))
		<< Describe(result).CStr();
	const FString subject1 = MountPath(DuckMat1);
	const FString subject0 = MountPath(DuckMat0);
	EXPECT_TRUE(
		HasProblem(result, subject1, { "Duck.gltf#material:#default does not build (", "Translate", "Duck0.bin" }))
		<< Describe(result).CStr();
	EXPECT_TRUE(HasProblem(result, subject0, { "its planned document does not build (", "Translate", "Duck0.bin" }))
		<< Describe(result).CStr();
	for (const SDiagnostic& problem : result.Problems)
	{
		EXPECT_FALSE(problem.Message.Contains("warning says why")) << problem.Message.CStr();
		EXPECT_FALSE(problem.Message.Contains("does not build ()")) << problem.Message.CStr();
	}
}

// A DDC value that does not read back (a crash left it zero-filled at its size, M8 decision 2) is rebuilt for the step's own
// transient builds: Duck_mat0's base is gone from the DDC (its record deleted) while Duck's intermediate is there but
// zero-filled, so the base builds again and its first build reads the damaged intermediate; the build service arms that
// intermediate's repair, which it gives only the next build of the edit, so the step builds the document again, Duck
// translating once more, and the document is planned as with a whole DDC. Before the fix the transient build that failed
// on it was never run again and Duck_mat0 was refused.
TEST(MigrateModels, ATransientBuildThatFailedOnADamagedDdcValueIsBuiltAgainAfterItsRepair)
{
	const CScopedDdc ddc("Пошкоджений");
	CModelProject project("Пошкоджений кеш");
	CopyDuck(project);
	const std::filesystem::path uses[] = { DuckRecordings(project, DuckMat0Guid) };
	const auto run = [&] (CMigrateRig& Rig)
	{
		const SMigrateResult result = Rig.Run(uses);
		EXPECT_TRUE(result.bComplete) << Describe(result).CStr() << Rig.Output.Joined().CStr();
		EXPECT_EQ(result.Changed, 2u) << Rig.Output.Joined().CStr();
		EXPECT_TRUE(Rig.Output.Has(
			"would write  /Project/Models/Duck/Duck_mat0.frt (base: /Project/Models/Duck/Duck.gltf#material:blinn3-fx; "
			"compared equal over 1 call site(s))"))
			<< Rig.Output.Joined().CStr();
	};
	{
		CMigrateRig warm(project.Tree.Resolve(), project.Root(), false);
		ASSERT_TRUE(warm.bOpened);
		run(warm);
	}
	// Every value file zero-filled at its size, and every record but the intermediates' deleted.
	uint32 zeroed = 0u;
	uint32 deleted = 0u;
	std::error_code ec;
	for (const std::filesystem::directory_entry& entry :
		std::filesystem::recursive_directory_iterator(ddc.Dir / "Values", ec))
	{
		if (entry.is_regular_file(ec))
		{
			const std::vector<uint8> zeros(static_cast<size_t>(entry.file_size(ec)), uint8(0u));
			ASSERT_TRUE(platform::WriteFileBytes(entry.path(), zeros)) << entry.path();
			++zeroed;
		}
	}
	for (const std::filesystem::directory_entry& bucket : std::filesystem::directory_iterator(ddc.Dir / "Records", ec))
	{
		if (bucket.path().filename() == "Intermediate")
		{
			continue;
		}
		for (const std::filesystem::directory_entry& entry :
			std::filesystem::recursive_directory_iterator(bucket.path(), ec))
		{
			if (entry.is_regular_file(ec))
			{
				++deleted;
			}
		}
		std::filesystem::remove_all(bucket.path(), ec);
	}
	ASSERT_GT(zeroed, 0u) << "Duck's intermediate is stored as a value file";
	ASSERT_GT(deleted, 0u) << "the material's record went";
	ASSERT_TRUE(std::filesystem::exists(ddc.Dir / "Records" / "Intermediate"));

	CMigrateRig rig(project.Tree.Resolve(), project.Root(), false);
	ASSERT_TRUE(rig.bOpened);
	run(rig);
	EXPECT_TRUE(rig.Output.Has("built through the step's build service: 1 Translate run(s)"))
		<< "the damaged intermediate rebuilt: " << rig.Output.Joined().CStr();
}

// The primitive retrieval order governs labels and Remap order because indices in recordings belong to Assimp. Only a
// recorded override missing from both the imported material and the document becomes an authored texture.
TEST(MigrateModels, LabelsFollowAssimpsOrderAndTheOverrideIsWrittenOnlyWhereTheBaseHasNoBaseColourTexture)
{
	const CScopedDdc ddc("Порядок");
	CModelProject project("Порядок матеріалів");
	test::models::SGltfDesc desc;
	desc.BufferUri = "Модель.bin";
	desc.Materials.resize(3u);
	desc.Materials[0].Name = "Перший";
	desc.Materials[1].Name = "Другий";
	desc.Materials[1].BaseColorUri = "Камінь.png";
	desc.Materials[2].Name = "Третій";
	desc.Meshes = {
		{ test::models::MakeQuad(0, 1, 2), test::models::MakeQuad(1, 1, 0), test::models::MakeQuad(2, 1, 1) }
	};
	WriteModel(project, ModelFolder, "Модель", ModelGuid, desc);
	const FString stone = FString::Format("{}/Камінь.png", ModelFolder);
	const FString tile = FString::Format("{}/Плитка.png", ModelFolder);
	project.WriteAsset(stone, MakePng(4u), StoneGuid);
	project.WriteAsset(tile, MakePng(5u), TileGuid);
	for (uint32 i = 0u; i < std::size(MaterialGuids); ++i)
	{
		const FString body = i == 1u
			? FString::Format("albedo:\n  texture: {{ $asset: {}, path: {} }}\n", StoneGuid, MountPath(stone))
			: FString();
		project.WriteAsset(MaterialPath(i), FString::Format("{}{}", EmptyMaterial, body), MaterialGuids[i]);
	}

	const FStringView labels[] = { "material:Третій", "material:Перший", "material:Другий", "material:#default" };
	std::vector<graphics::SMaterialUse> records;
	{
		CMigrateRig reader(project.Tree.Resolve(), project.Root(), false);
		ASSERT_TRUE(reader.bOpened);
		CTestBuilds builds(reader);
		for (uint32 i = 0u; i < std::size(labels); ++i)
		{
			const auto built = builds.BuildMaterial(*SGuid::Parse(ModelGuid), labels[i]);
			ASSERT_TRUE(built.has_value());
			auto fields = RecordedDefaultOf(reader, *built, ModelPath, MountPath(ModelFolder));
			if (i < 2u)
			{
				fields.BaseColorTexturePath = "Плитка.png";
			}
			records.push_back(
				MakeUse(MaterialGuids[i], MountPath(MaterialPath(i, ".frtmat.yml")), ModelPath, i, fields));
		}
	}
	const std::filesystem::path uses[] = { WriteUses(project, "Порядок.txt", records) };
	CMigrateRig rig(project.Tree.Resolve(), project.Root(), true);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Run(uses);
	ASSERT_TRUE(result.bComplete) << Describe(result).CStr() << rig.Output.Joined().CStr();
	EXPECT_EQ(result.Changed, 5u);

	SMetaParseResult meta;
	ParseMeta(project.Read(FString::Format("{}/Модель.gltf.meta", ModelFolder)), meta);
	ASSERT_EQ(meta.State, EMetaParseState::Ok);
	const reflect::HDataNode remap = meta.Meta.SubAssets.GetRoot().Find("Remap");
	ASSERT_EQ(remap.GetCount(), std::size(labels));
	for (uint32 i = 0u; i < std::size(labels); ++i)
	{
		reflect::CDataTree doc;
		ASSERT_TRUE(reflect::ParseYaml(project.Read(MaterialPath(i)), doc));
		const auto root = doc.GetRoot();
		ExpectReference(root.Find("base"), ModelGuid, labels[i], ModelPath);
		if (i == 0u)
		{
			ExpectReference(root.Find("albedo.texture"), TileGuid, {}, MountPath(tile));
		}
		else if (i == 1u)
		{
			ExpectReference(root.Find("albedo.texture"), StoneGuid, {}, MountPath(stone));
		}
		else
		{
			EXPECT_FALSE(root.Find("albedo").IsValid());
		}
		EXPECT_EQ(remap.GetKey(i), labels[i]);
		ExpectReference(remap.GetValue(i), MaterialGuids[i], {}, MountPath(MaterialPath(i)));
	}
}

// A recorded override whose texture is built Linear with an Srgb variant: the pre-M9a runtime claimed the default string's
// texture in the albedo slot's space first (GpuScene's ResolveDefault), so the override is written as that variant, `sub:
// "variant:Srgb"`, not as the main asset, which would decode the bytes as Linear while the comparison (texture fields as
// mount paths) still read equal; validate then finds no colour-space MIG002 on the document (the root records
// texture-colorspaces). Before the fix the main asset was written and validate reported MIG002.
TEST(MigrateModels, ARecordedOverrideWhoseTextureHasAnAlbedoSpaceVariantIsWrittenAsThatVariant)
{
	const CScopedDdc ddc("Варіант");
	CModelProject project("Варіант плитки");
	WriteModel(project, ModelFolder, "Модель", ModelGuid, MakeUnnamedModel(1u));
	const FString tile = FString::Format("{}/Плитка.png", ModelFolder);
	project.WriteAsset(
		tile, MakePng(4u), TileGuid, "SettingsVersion: 1\nSettings:\n  ColorSpace: Linear\n  Variants: Srgb\n");
	project.WriteAsset(MaterialPath(0u), EmptyMaterial, MaterialGuids[0]);
	graphics::SMaterialFields fields;
	{
		CMigrateRig reader(project.Tree.Resolve(), project.Root(), false);
		ASSERT_TRUE(reader.bOpened);
		CTestBuilds builds(reader);
		const auto built = builds.BuildMaterial(*SGuid::Parse(ModelGuid), "material:#0");
		ASSERT_TRUE(built.has_value());
		fields = RecordedDefaultOf(reader, *built, ModelPath, MountPath(ModelFolder));
	}
	fields.BaseColorTexturePath = "Плитка.png";
	const std::filesystem::path uses[] = {
		WriteUses(
			project, "Варіант.txt",
			{
				MakeUse(MaterialGuids[0], MountPath(MaterialPath(0u, ".frtmat.yml")), ModelPath, 0u, fields),
			})
	};
	CMigrateRig rig(project.Tree.Resolve(), project.Root(), true);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Run(uses);
	ASSERT_TRUE(result.bComplete) << Describe(result).CStr() << rig.Output.Joined().CStr();
	EXPECT_EQ(result.Changed, 2u);
	reflect::CDataTree doc;
	ASSERT_TRUE(reflect::ParseYaml(project.Read(MaterialPath(0u)), doc));
	ExpectReference(doc.GetRoot().Find("albedo.texture"), TileGuid, "variant:Srgb", MountPath(tile));
	EXPECT_TRUE(rig.Output.Has(FString::Format(
		"albedo.texture: {}#variant:Srgb, the recorded override; compared equal over 1 call site(s))",
		MountPath(tile))))
		<< rig.Output.Joined().CStr();

	SValidateOptions options;
	options.Mounts = rig.Desc.Mounts.get();
	options.Rules = &rig.Registry->GetRules();
	std::vector<SDiagnostic> problems;
	RunValidation(rig.Registry->Live(), options, problems);
	EXPECT_EQ(test::rules::CountCode(problems, Mig002), 0u) << test::rules::DescribeDiagnostics(problems).CStr();
}

// The recorded caller determines ownership so one model call can migrate even when another document needs a manual split.
// A standalone document and an unrecorded neighbour keep their bytes.
TEST(MigrateModels, OwnershipMigratesOneModelCallSiteRefusesMixedUseAndLeavesStandaloneOnes)
{
	const CScopedDdc ddc("Власники");
	CModelProject project("Власники матеріалів");
	WriteModel(project, ModelFolder, "Модель", ModelGuid, MakeUnnamedModel(2u));
	const FStringView standalone = "Materials/Окремий.frt";
	project.WriteAsset(MaterialPath(0u), EmptyMaterial, MaterialGuids[0]);
	project.WriteAsset(MaterialPath(1u), EmptyMaterial, MaterialGuids[1]);
	project.WriteAsset(standalone, EmptyMaterial, MaterialGuids[2]);
	project.WriteAsset(MaterialPath(5u), EmptyMaterial, MaterialGuids[3]);

	graphics::SMaterialFields fields;
	{
		CMigrateRig reader(project.Tree.Resolve(), project.Root(), false);
		ASSERT_TRUE(reader.bOpened);
		CTestBuilds builds(reader);
		const auto built = builds.BuildMaterial(*SGuid::Parse(ModelGuid), "material:#0");
		ASSERT_TRUE(built.has_value());
		fields = RecordedDefaultOf(reader, *built, ModelPath, MountPath(ModelFolder));
	}
	const FString legacy0 = MountPath(MaterialPath(0u, ".frtmat.yml"));
	const FString legacy1 = MountPath(MaterialPath(1u, ".frtmat.yml"));
	const std::filesystem::path uses[] = {
		WriteUses(
			project, "Власники.txt",
			{
				MakeUse(MaterialGuids[0], legacy0, ModelPath, 0u, fields),
				MakeUse(MaterialGuids[1], legacy1, ModelPath, 1u, fields),
				MakeUse(MaterialGuids[1], legacy1, {}, 0u, fields),
				MakeUse(MaterialGuids[2], "/Project/Materials/Окремий.frtmat.yml", {}, 0u, fields),
			})
	};
	CMigrateRig rig(project.Tree.Resolve(), project.Root(), true);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Run(uses);
	EXPECT_FALSE(result.bComplete);
	EXPECT_EQ(result.Changed, 2u) << Describe(result).CStr();
	const FString mixed = MountPath(MaterialPath(1u));
	EXPECT_EQ(result.Refused, (std::vector<FString> { mixed }));
	EXPECT_TRUE(HasProblem(result, mixed, { FString::Format("model:{}#1", ModelPath), "standalone" }))
		<< Describe(result).CStr();
	EXPECT_TRUE(project.Read(MaterialPath(0u)).Contains("base:"));
	EXPECT_TRUE(project.Read("Models/Модель/Модель.gltf.meta").Contains("Remap:"));
	EXPECT_EQ(project.Read(MaterialPath(1u)), EmptyMaterial);
	EXPECT_EQ(project.Read(MaterialPath(5u)), EmptyMaterial);
	EXPECT_EQ(project.Read(standalone), EmptyMaterial);
	EXPECT_TRUE(rig.Output.Has(FString::Format("left  {} (standalone uses only)", MountPath(standalone))));
	EXPECT_TRUE(rig.Output.Has(
		FString::Format("left  {} (beside {}: no recorded use names it)", MountPath(MaterialPath(5u)), ModelPath)));
	EXPECT_TRUE(rig.Output.Has("1 document(s) owned by a model call site, 1 standalone, 1 mixed"));
}

// A differing call site aborts the root before checkout. Writing the reported old value into its document keeps that
// value under the new base and lets the next run migrate both documents.
TEST(MigrateModels, AForcedMismatchAbortsBeforeAnyWriteAndThePrintedKeyLetsTheNextRunMigrate)
{
	const CScopedDdc ddc("Розбіжність");
	CModelProject project("Розбіжність качки");
	CopyDuck(project);
	const std::filesystem::path uses[] = { DuckRecordings(project) };
	const CScopedMetallic metallic(MountPath(DuckMat0), 0.25f);
	{
		CMigrateRig rig(project.Tree.Resolve(), project.Root(), true);
		ASSERT_TRUE(rig.bOpened);
		const auto before = SnapshotFiles(project.Root());
		SMigrateResult result;
		EXPECT_FALSE(RunNamedStep(rig, uses, result)) << "AssetTool exits 1: " << Describe(result).CStr();
		EXPECT_FALSE(result.bRecorded);
		EXPECT_FALSE(result.bComplete);
		EXPECT_TRUE(result.Error.Contains("nothing in /Project was written")) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 0u);
		EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
		{
			const auto now = SnapshotFiles(project.Root());
			EXPECT_TRUE(now == before) << DescribeChanges(before, now).CStr();
		}
		EXPECT_EQ(rig.Output.Count("): metallic was "), 1u);
		const FStringView difference =
			"migrate model-materials: /Project/Models/Duck/Duck_mat0.frt "
			"(/Project/Models/Duck/Duck.gltf material:blinn3-fx, call site model:/Project/Models/Duck/Duck.gltf#0, "
			"default c2bbf962caeec943): metallic was 0.25 and would be 0";
		EXPECT_TRUE(std::any_of(
			rig.Output.Lines.begin(), rig.Output.Lines.end(), [&] (const FString& Line) { return Line == difference; }))
			<< rig.Output.Joined().CStr();
		EXPECT_TRUE(rig.Output.Has("  to keep an old value, write it into that document"));
	}

	const FString old = project.Read(DuckMat0);
	project.Write(DuckMat0, FString::Format("{}metallic: 0.25\n", old));
	CMigrateRig again(project.Tree.Resolve(), project.Root(), true);
	ASSERT_TRUE(again.bOpened);
	SMigrateResult result;
	EXPECT_TRUE(RunNamedStep(again, uses, result)) << Describe(result).CStr();
	ASSERT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_TRUE(result.bRecorded);
	EXPECT_EQ(result.Changed, 3u);
	reflect::CDataTree doc;
	ASSERT_TRUE(reflect::ParseYaml(project.Read(DuckMat0), doc));
	EXPECT_EQ(doc.GetRoot().Find("metallic").AsDouble(), 0.25);
	SMigrationsFile ledger;
	ASSERT_TRUE(ReadMigrations(project.Root(), ledger));
	EXPECT_NE(
		std::find(ledger.Applied.begin(), ledger.Applied.end(), FString("model-materials")), ledger.Applied.end());
}

// A reader previews both comparisons and the model's Remap without changing project files or leaving BuildState behind.
TEST(MigrateModels, ADryRunWritesNothingAppendsNoBuildStateAndPrintsThePlanAndTheComparison)
{
	const CScopedDdc ddc("Перегляд");
	CModelProject project("Перегляд качки");
	CopyDuck(project);
	const std::filesystem::path uses[] = { DuckRecordings(project) };
	const auto before = SnapshotFiles(project.Root());
	CMigrateRig rig(project.Tree.Resolve(), project.Root(), false);
	ASSERT_TRUE(rig.bOpened);
	ASSERT_EQ(rig.Context().Writer, nullptr);
	const SMigrateResult result = rig.Run(uses);
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 3u);
	for (const FStringView doc : { FStringView(DuckMat0), FStringView(DuckMat1) })
	{
		const FString prefix = FString::Format("  would write  {} (base:", MountPath(doc));
		EXPECT_TRUE(std::any_of(rig.Output.Lines.begin(), rig.Output.Lines.end(), [&] (const FString& Line)
		{
			return Line.View().StartsWith(prefix) && Line.Contains("compared equal over 1 call site(s)");
		})) << rig.Output.Joined().CStr();
	}
	EXPECT_TRUE(rig.Output.Has(
		"would write  /Project/Models/Duck/Duck.gltf.meta (SubAssets.Remap: material:blinn3-fx -> Duck_mat0.frt, "
		"material:#default -> Duck_mat1.frt)"));
	EXPECT_TRUE(rig.Output.Has("2 document(s) and 1 model meta(s) to write"));
	EXPECT_TRUE(rig.Output.Has(", 0 BuildState append(s)"));
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	{
		const auto now = SnapshotFiles(project.Root());
		EXPECT_TRUE(now == before) << DescribeChanges(before, now).CStr();
	}
}


// A root behind the legacy material steps is refused before planning so a model cannot take unmigrated documents as overrides.
TEST(MigrateModels, ARootThatHasNotMigratedItsLegacyMaterialsIsRefusedWritingNothing)
{
	const CScopedDdc ddc("Передумови");
	CModelProject project("Попередні міграції");
	CopyDuck(project);
	project.WriteLedger({ "metas" });
	const std::filesystem::path uses[] = { DuckRecordings(project) };
	CMigrateRig rig(project.Tree.Resolve(), project.Root(), true);
	ASSERT_TRUE(rig.bOpened);
	const auto before = SnapshotFiles(project.Root());
	const SMigrateResult result = rig.Run(uses);
	EXPECT_FALSE(result.bComplete);
	EXPECT_TRUE(result.Error.Contains("does not record material-refs and documents.material"))
		<< Describe(result).CStr();
	EXPECT_EQ(result.Changed, 0u);
	EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
	{
		const auto now = SnapshotFiles(project.Root());
		EXPECT_TRUE(now == before) << DescribeChanges(before, now).CStr();
	}
}

// Without a recording the first run cannot tell who called the documents, so it names the engines and switches that
// recover that evidence. A root that already recorded the step can leave the documents as standalone.
TEST(MigrateModels, ModelMaterialDocumentsWithoutRecordingsAreRefusedNamingTheEngineThatRecordsThem)
{
	const CScopedDdc ddc("Без записів");
	CModelProject project("Немає записів качки");
	CopyDuck(project);
	{
		CMigrateRig rig(project.Tree.Resolve(), project.Root(), true);
		ASSERT_TRUE(rig.bOpened);
		const auto before = SnapshotFiles(project.Root());
		const SMigrateResult result = rig.Run();
		EXPECT_FALSE(result.bComplete);
		EXPECT_EQ(result.Changed, 0u);
		ASSERT_EQ(result.Refused.size(), 2u);
		for (const FStringView doc : { FStringView(DuckMat0), FStringView(DuckMat1) })
		{
			EXPECT_NE(std::find(result.Refused.begin(), result.Refused.end(), MountPath(doc)), result.Refused.end());
		}
		for (const FStringView remedy : {
			FStringView("M7 or M8"), FStringView("-Assets:RecordMaterialUses=<file>"),
			FStringView("--material-uses=<file>"), FStringView("Core-Test/Assets/Golden/MaterialUses-Demo.txt")
		})
		{
			EXPECT_TRUE(result.Error.Contains(remedy)) << Describe(result).CStr();
		}
		EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
		{
			const auto now = SnapshotFiles(project.Root());
			EXPECT_TRUE(now == before) << DescribeChanges(before, now).CStr();
		}
	}

	project.WriteLedger({ "documents.material", "material-refs", "metas", "texture-colorspaces", "model-materials" });
	CMigrateRig again(project.Tree.Resolve(), project.Root(), true);
	ASSERT_TRUE(again.bOpened);
	const auto before = SnapshotFiles(project.Root());
	const SMigrateResult result = again.Run();
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 0u);
	EXPECT_TRUE(result.Refused.empty());
	EXPECT_TRUE(again.Vcs.GetWriteCalls().empty());
	{
		const auto now = SnapshotFiles(project.Root());
		EXPECT_TRUE(now == before) << DescribeChanges(before, now).CStr();
	}
}

// Without recordings, a `_mat<N>` document counts as migrated only with both links in place: a document beside a `.glb`
// model is as much the model's as one beside a `.gltf`, and a document whose base: names its model's material while the
// model meta has no Remap entry for it is half migrated; both are refused, naming the recordings. Once the Remap entries
// name them the run is complete and writes nothing. Before the fix the `.glb` sibling went unseen and a base: alone counted
// as migrated, so both runs were complete.
TEST(MigrateModels, WithoutRecordingsAGlbsDocumentAndADocumentWithoutItsRemapEntryAreRefused)
{
	const CScopedDdc ddc("Половина");
	CModelProject project("Половина міграції");
	const std::vector<uint8> glb = MakeGlb(R"({"asset":{"version":"2.0"},"materials":[{"name":"Камінь"}]})");
	project.WriteAsset(
		"Models/Скеля/Скеля.glb",
		FStringView(reinterpret_cast<const char*>(glb.data()), static_cast<uint32>(glb.size())), ModelGuid);
	project.WriteAsset("Models/Скеля/Скеля_mat0.frt", EmptyMaterial, MaterialGuids[0]);
	CopyDuck(project);
	const auto withBase = [] (FStringView Document, FStringView Label)
	{
		return FString(Document).Replace(
			"$version: 4\n",
			FString::Format(
				"$version: 4\nbase: {{ $asset: {}, sub: \"{}\", path: /Project/{} }}\n", DuckModelGuid, Label,
				DuckModel).View());
	};
	project.Write(DuckMat0, withBase(DuckMat0Before, "material:blinn3-fx"));
	project.Write(DuckMat1, withBase(DuckMat1Before, "material:#default"));
	{
		CMigrateRig rig(project.Tree.Resolve(), project.Root(), false);
		ASSERT_TRUE(rig.bOpened);
		const SMigrateResult result = rig.Run();
		EXPECT_FALSE(result.bComplete) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 0u);
		std::vector<FString> refused = result.Refused;
		std::sort(
			refused.begin(), refused.end(), [] (const FString& A, const FString& B) { return A.View() < B.View(); });
		EXPECT_EQ(
			refused,
			(std::vector<FString> { MountPath(DuckMat0), MountPath(DuckMat1), "/Project/Models/Скеля/Скеля_mat0.frt" }))
			<< Describe(result).CStr();
		EXPECT_TRUE(result.Error.Contains("--material-uses=<file>")) << Describe(result).CStr();
	}

	project.Write(
		DuckMeta,
		FString::Format(
			"{}SubAssets:\n  Remap:\n    \"material:blinn3-fx\": {{ $asset: {}, path: /Project/{} }}\n"
			"    \"material:#default\": {{ $asset: {}, path: /Project/{} }}\n",
			DuckMetaBefore, DuckMat0Guid, DuckMat0, DuckMat1Guid, DuckMat1));
	project.Write(
		"Models/Скеля/Скеля_mat0.frt",
		FString::Format(
			"{}base: {{ $asset: {}, sub: \"material:Камінь\", path: /Project/Models/Скеля/Скеля.glb }}\n",
			EmptyMaterial, ModelGuid));
	project.Write(
		"Models/Скеля/Скеля.glb.meta",
		FString::Format(
			"FormatVersion: 1\nGuid: {}\nSubAssets:\n  Remap:\n    \"material:Камінь\": "
			"{{ $asset: {}, path: /Project/Models/Скеля/Скеля_mat0.frt }}\n",
			ModelGuid, MaterialGuids[0]));
	CMigrateRig again(project.Tree.Resolve(), project.Root(), false);
	ASSERT_TRUE(again.bOpened);
	const SMigrateResult result = again.Run();
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 0u);
	EXPECT_TRUE(result.Refused.empty()) << Describe(result).CStr();
}

// The canonical writer would drop comments, so the step prints the planned document for a hand merge (after it compared
// equal) and commits only the uncommented document and its Remap entry. The plan merged by hand with its comment kept: the
// next run finds the document's base:, builds and compares the document as it is, and writes only its Remap entry.
TEST(MigrateModels, ADocumentWithCommentsIsRefusedAndItsPlannedBytesArePrintedWhileTheOthersMigrate)
{
	const CScopedDdc ddc("Коментар");
	CModelProject project("Коментар до качки");
	CopyDuck(project);
	const FString commented = project.Read(DuckMat1).Replace("$version: 4\n", "$version: 4\n# червоний\n");
	project.Write(DuckMat1, commented);
	const std::filesystem::path uses[] = { DuckRecordings(project) };
	FString planned;
	{
		CMigrateRig rig(project.Tree.Resolve(), project.Root(), true);
		ASSERT_TRUE(rig.bOpened);
		const SMigrateResult result = rig.Run(uses);
		EXPECT_FALSE(result.bComplete);
		EXPECT_EQ(result.Changed, 2u) << Describe(result).CStr();
		EXPECT_EQ(result.Refused, (std::vector<FString> { MountPath(DuckMat1) }));
		EXPECT_EQ(project.Read(DuckMat1), commented);
		EXPECT_TRUE(project.Read(DuckMat0).Contains("base:"));
		const auto heading = std::find_if(rig.Output.Lines.begin(), rig.Output.Lines.end(), [] (const FString& Line)
		{
			return Line.View().StartsWith("  planned  /Project/Models/Duck/Duck_mat1.frt (it holds comments");
		});
		ASSERT_NE(heading, rig.Output.Lines.end()) << rig.Output.Joined().CStr();
		for (auto line = std::next(heading); line != rig.Output.Lines.end() && line->View().StartsWith("    "); ++line)
		{
			planned += line->View().RightChop(4u);
			planned += '\n';
		}
		EXPECT_TRUE(planned.Contains("material:#default")) << rig.Output.Joined().CStr();
		EXPECT_TRUE(
			planned.Contains(FString::Format("texture: {{ $asset: {}, path: {} }}", DuckTextureGuid, DuckTexture)))
			<< planned.CStr();

		SMetaParseResult meta;
		ParseMeta(project.Read(DuckMeta), meta);
		ASSERT_EQ(meta.State, EMetaParseState::Ok);
		const reflect::HDataNode remap = meta.Meta.SubAssets.GetRoot().Find("Remap");
		ASSERT_EQ(remap.GetCount(), 1u);
		EXPECT_EQ(remap.GetKey(0u), "material:blinn3-fx");
		ExpectReference(remap.GetValue(0u), DuckMat0Guid, {}, MountPath(DuckMat0));
	}

	const FString merged = planned.Replace("$version: 4\n", "$version: 4\n# червоний\n");
	ASSERT_NE(merged, planned);
	project.Write(DuckMat1, merged);
	CMigrateRig again(project.Tree.Resolve(), project.Root(), true);
	ASSERT_TRUE(again.bOpened);
	const SMigrateResult result = again.Run(uses);
	ASSERT_TRUE(result.bComplete) << Describe(result).CStr() << again.Output.Joined().CStr();
	EXPECT_EQ(result.Changed, 1u) << again.Output.Joined().CStr();
	EXPECT_EQ(project.Read(DuckMat1), merged);
	EXPECT_TRUE(again.Output.Has(", 1 transient, 0 BuildState append(s)"))
		<< "the merged document was built: " << again.Output.Joined().CStr();
	SMetaParseResult meta;
	ParseMeta(project.Read(DuckMeta), meta);
	ASSERT_EQ(meta.State, EMetaParseState::Ok);
	const reflect::HDataNode remap = meta.Meta.SubAssets.GetRoot().Find("Remap");
	ASSERT_EQ(remap.GetCount(), 2u);
	EXPECT_EQ(remap.GetKey(1u), "material:#default");
	ExpectReference(remap.GetValue(1u), DuckMat1Guid, {}, MountPath(DuckMat1));
}

// A document whose base: is in place while its model's Remap entry is not (a plan merged by hand, here without the
// recorded override) is built as it is and compared before the entry is written: the lost override is printed as a
// difference and nothing is written; with the printed key added the next run writes the entry and keeps the bytes. Before
// the fix such a document was taken as migrated and only its Remap entry written, uncompared.
TEST(MigrateModels, ADocumentWhoseBaseIsInPlaceIsComparedBeforeItsRemapEntryIsWritten)
{
	const CScopedDdc ddc("Злиття");
	CModelProject project("Злиття вручну");
	CopyDuck(project);
	const FString base = FString::Format(
		"base: {{ $asset: {}, sub: \"material:#default\", path: {} }}\n", DuckModelGuid, MountPath(DuckModel));
	const FString lost = FString::Format(
		"$type: frt.Material\n$version: 4\n# червоний\n{}albedo:\n  color: [ 1, 0, 0, 1 ]\nmetallic: 1\n"
		"roughness: 0\n",
		base);
	project.Write(DuckMat1, lost);
	const std::filesystem::path uses[] = { DuckRecordings(project) };
	{
		CMigrateRig rig(project.Tree.Resolve(), project.Root(), true);
		ASSERT_TRUE(rig.bOpened);
		const auto before = SnapshotFiles(project.Root());
		const SMigrateResult result = rig.Run(uses);
		EXPECT_FALSE(result.bComplete);
		EXPECT_TRUE(result.Error.Contains("nothing in /Project was written")) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 0u);
		EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
		{
			const auto now = SnapshotFiles(project.Root());
			EXPECT_TRUE(now == before) << DescribeChanges(before, now).CStr();
		}
		EXPECT_TRUE(std::any_of(rig.Output.Lines.begin(), rig.Output.Lines.end(), [] (const FString& Line)
		{
			return Line.View().StartsWith(
				"migrate model-materials: /Project/Models/Duck/Duck_mat1.frt (/Project/Models/Duck/Duck.gltf material:#default, "
				"call site model:/Project/Models/Duck/Duck.gltf#1, default ")
				&& Line.View().EndsWith(FString::Format(
					"): albedo.texture was {{ $asset: {}, path: {} }} and would be null",
					DuckTextureGuid, DuckTexture).View());
		})) << rig.Output.Joined().CStr();
	}

	const FString kept = FString::Format(
		"$type: frt.Material\n$version: 4\n# червоний\n{}albedo:\n  color: [ 1, 0, 0, 1 ]\n  texture: {{ $asset: {}, "
		"path: {} }}\nmetallic: 1\nroughness: 0\n",
		base, DuckTextureGuid, DuckTexture);
	project.Write(DuckMat1, kept);
	CMigrateRig again(project.Tree.Resolve(), project.Root(), true);
	ASSERT_TRUE(again.bOpened);
	const SMigrateResult result = again.Run(uses);
	ASSERT_TRUE(result.bComplete) << Describe(result).CStr() << again.Output.Joined().CStr();
	EXPECT_EQ(result.Changed, 2u) << "Duck_mat0 and the meta: " << again.Output.Joined().CStr();
	EXPECT_EQ(project.Read(DuckMat1), kept);
	EXPECT_TRUE(project.Read(DuckMeta).Contains("material:#default"));
}

// A base: naming the model's material by its native id (`sub: $<hex>`) names the right sub-asset, but the Material builder
// refuses that spelling (BUILD001), so the document is not taken as migrated: the next run writes its base: by label.
// Before the fix the second run took it as migrated and wrote nothing.
TEST(MigrateModels, ABaseThatNamesTheModelsMaterialByItsNativeIdIsWrittenAgainByLabel)
{
	const CScopedDdc ddc("Ідентифікатор");
	CModelProject project("Рідний ідентифікатор");
	CopyDuck(project);
	const std::filesystem::path uses[] = { DuckRecordings(project) };
	{
		CMigrateRig rig(project.Tree.Resolve(), project.Root(), true);
		ASSERT_TRUE(rig.bOpened);
		const SMigrateResult result = rig.Run(uses);
		ASSERT_TRUE(result.bComplete) << Describe(result).CStr();
		ASSERT_EQ(result.Changed, 3u);
	}
	const FString labelled = project.Read(DuckMat0);
	const FString native = labelled.Replace(
		"sub: \"material:blinn3-fx\"", FString::Format("sub: ${:016x}", MakeSubId("material:blinn3-fx")).View());
	ASSERT_NE(native, labelled);
	project.Write(DuckMat0, native);
	CMigrateRig again(project.Tree.Resolve(), project.Root(), true);
	ASSERT_TRUE(again.bOpened);
	const SMigrateResult result = again.Run(uses);
	ASSERT_TRUE(result.bComplete) << Describe(result).CStr() << again.Output.Joined().CStr();
	EXPECT_EQ(result.Changed, 1u) << again.Output.Joined().CStr();
	EXPECT_EQ(project.Read(DuckMat0), labelled);
}

// A model needs its meta to hold Remap. A reader leaves the missing meta visible and the refusal names the step that pairs it.
// A recorded `-` call site of that model (its `_mat1` is no file) is refused too, not passed over: without the meta it
// cannot be compared, and once the meta exists v10 loads the model and would drop what the call set. Before the fix that
// call site was skipped silently.
TEST(MigrateModels, AModelWithoutAMetaRefusesItsDocuments)
{
	const CScopedDdc ddc("Без мети");
	CModelProject project("Модель без мети");
	WriteModel(project, ModelFolder, "Модель", {}, MakeUnnamedModel(1u));
	project.WriteAsset(MaterialPath(0u), EmptyMaterial, MaterialGuids[0]);
	const std::filesystem::path uses[] = {
		WriteUses(
			project, "Без мети.txt",
			{
				MakeUse(MaterialGuids[0], MountPath(MaterialPath(0u, ".frtmat.yml")), ModelPath, 0u, {}),
				MakeUse({}, MountPath(MaterialPath(1u, ".frtmat.yml")), ModelPath, 1u, {}),
			})
	};
	CMigrateRig rig(project.Tree.Resolve(), project.Root(), false);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Run(uses);
	EXPECT_FALSE(result.bComplete);
	EXPECT_EQ(result.Changed, 0u);
	const FString doc = MountPath(MaterialPath(0u));
	const FString lost = MountPath(MaterialPath(1u));
	EXPECT_EQ(result.Refused, (std::vector<FString> { doc, lost })) << Describe(result).CStr();
	EXPECT_TRUE(HasProblem(result, doc, { "has no meta", "FRT.bat assets migrate metas" })) << Describe(result).CStr();
	EXPECT_TRUE(HasProblem(result, lost, { "is no file", "has no meta" })) << Describe(result).CStr();
	EXPECT_FALSE(std::filesystem::exists(project.Abs("Models/Модель/Модель.gltf.meta")));
}

// An owned document whose meta does not read has a provisional GUID: writing it into the model's Remap would leave the
// entry naming nothing once the meta is repaired, so the document is refused, naming the repair, and nothing is planned
// for it. Before the fix the dry run planned the document and the Remap entry with the provisional GUID.
TEST(MigrateModels, AnOwnedDocumentWhoseMetaDoesNotReadIsRefusedForItsProvisionalGuid)
{
	const CScopedDdc ddc("Тимчасовий");
	CModelProject project("Тимчасовий ідентифікатор");
	WriteModel(project, ModelFolder, "Модель", ModelGuid, MakeUnnamedModel(1u));
	project.Write(MaterialPath(0u), EmptyMaterial);
	project.Write(FString::Format("{}.meta", MaterialPath(0u)), "FormatVersion: 1\nGuid: [ broken\n");
	const std::filesystem::path uses[] = {
		WriteUses(
			project, "Тимчасовий.txt",
			{
				MakeUse({}, MountPath(MaterialPath(0u, ".frtmat.yml")), ModelPath, 0u, {}),
			})
	};
	CMigrateRig rig(project.Tree.Resolve(), project.Root(), false);
	ASSERT_TRUE(rig.bOpened);
	const SMigrateResult result = rig.Run(uses);
	EXPECT_FALSE(result.bComplete);
	EXPECT_EQ(result.Changed, 0u) << rig.Output.Joined().CStr();
	const FString doc = MountPath(MaterialPath(0u));
	EXPECT_EQ(result.Refused, (std::vector<FString> { doc })) << Describe(result).CStr();
	EXPECT_TRUE(HasProblem(result, doc, { "provisional", "FRT.bat assets migrate metas" })) << Describe(result).CStr();
}

// A missing document needs to be created only when the old default would be lost. Once it exists, the same GUID-less
// recording claims its .frt spelling and the migration preserves the old texture there.
TEST(MigrateModels, ALostCallSiteWhoseDefaultDiffersIsRefusedAndTheEmptyDocumentItNamesIsOwnedByTheNextRun)
{
	const CScopedDdc ddc("Втрачений виклик");
	CModelProject project("Втрачена плитка");
	const auto desc = MakeUnnamedModel(1u);
	WriteModel(project, ModelFolder, "Модель", ModelGuid, desc);
	const FString tile = FString::Format("{}/Плитка.png", ModelFolder);
	project.WriteAsset(tile, MakePng(4u), TileGuid);

	graphics::SMaterialFields defaults;
	{
		CMigrateRig reader(project.Tree.Resolve(), project.Root(), false);
		ASSERT_TRUE(reader.bOpened);
		CTestBuilds builds(reader);
		const auto built = builds.BuildMaterial(*SGuid::Parse(ModelGuid), "material:#0");
		ASSERT_TRUE(built.has_value());
		defaults = RecordedDefaultOf(reader, *built, ModelPath, MountPath(ModelFolder));
	}
	auto overridden = defaults;
	overridden.BaseColorTexturePath = "Плитка.png";
	const FString legacy = MountPath(MaterialPath(0u, ".frtmat.yml"));
	const std::filesystem::path uses[] = {
		WriteUses(project, "Втрачений.txt", { MakeUse({}, legacy, ModelPath, 0u, overridden) })
	};
	{
		CMigrateRig rig(project.Tree.Resolve(), project.Root(), true);
		ASSERT_TRUE(rig.bOpened);
		const auto before = SnapshotFiles(project.Content());
		const SMigrateResult result = rig.Run(uses);
		EXPECT_FALSE(result.bComplete);
		EXPECT_EQ(result.Changed, 0u);
		EXPECT_TRUE(rig.Vcs.GetWriteCalls().empty());
		{
			const auto now = SnapshotFiles(project.Content());
			EXPECT_TRUE(now == before) << DescribeChanges(before, now).CStr();
		}
		const FString doc = MountPath(MaterialPath(0u));
		EXPECT_EQ(result.Refused, (std::vector<FString> { doc }));
		EXPECT_TRUE(HasProblem(result, doc, { FString::Format("create {}", doc), "$type: frt.Material", "new-meta" }))
			<< Describe(result).CStr();
	}

	project.WriteAsset(MaterialPath(0u), EmptyMaterial, MaterialGuids[0]);
	{
		CMigrateRig again(project.Tree.Resolve(), project.Root(), true);
		ASSERT_TRUE(again.bOpened);
		const SMigrateResult result = again.Run(uses);
		ASSERT_TRUE(result.bComplete) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 2u);
		reflect::CDataTree doc;
		ASSERT_TRUE(reflect::ParseYaml(project.Read(MaterialPath(0u)), doc));
		ExpectReference(doc.GetRoot().Find("base"), ModelGuid, "material:#0", ModelPath);
		ExpectReference(doc.GetRoot().Find("albedo.texture"), TileGuid, {}, MountPath(tile));
	}

	// The model's material has a base colour texture here, and its recorded default names it: the recording leaves out the
	// derived base colour flag, which the call's material had, so the recorded side goes through the same apply before the
	// compare. Before the fix the flag alone differed and this call site was refused.
	CModelProject equal("Збережений типовий матеріал");
	auto textured = desc;
	textured.Materials[0].BaseColorUri = "Плитка.png";
	WriteModel(equal, ModelFolder, "Модель", ModelGuid, textured);
	equal.WriteAsset(tile, MakePng(4u), TileGuid);
	graphics::SMaterialFields texturedDefaults;
	{
		CMigrateRig reader(equal.Tree.Resolve(), equal.Root(), false);
		ASSERT_TRUE(reader.bOpened);
		CTestBuilds builds(reader);
		const auto built = builds.BuildMaterial(*SGuid::Parse(ModelGuid), "material:#0");
		ASSERT_TRUE(built.has_value());
		texturedDefaults = RecordedDefaultOf(reader, *built, ModelPath, MountPath(ModelFolder));
	}
	ASSERT_EQ(texturedDefaults.BaseColorTexturePath, "Плитка.png");
	const std::filesystem::path equalUses[] = {
		WriteUses(equal, "Однаковий.txt", { MakeUse({}, legacy, ModelPath, 0u, texturedDefaults) })
	};
	CMigrateRig equalRig(equal.Tree.Resolve(), equal.Root(), true);
	ASSERT_TRUE(equalRig.bOpened);
	const auto before = SnapshotFiles(equal.Content());
	const SMigrateResult equalResult = equalRig.Run(equalUses);
	EXPECT_TRUE(equalResult.bComplete) << Describe(equalResult).CStr();
	EXPECT_EQ(equalResult.Changed, 0u);
	EXPECT_TRUE(equalResult.Refused.empty());
	EXPECT_TRUE(equalRig.Vcs.GetWriteCalls().empty());
	{
		const auto now = SnapshotFiles(equal.Content());
		EXPECT_TRUE(now == before) << DescribeChanges(before, now).CStr();
	}
}

// The dispatcher records a completed migration. A fresh registry then feeds the Remap to the Model builder so the
// cooked model imports both migrated documents and validation finds no omitted remap.
TEST(MigrateModels, TheLedgerRecordsTheStepAndTheModelThenBuildsWithTheRemappedImportsAndValidatesClean)
{
	const CScopedDdc ddc("Журнал");
	CModelProject project("Журнал качки");
	CopyDuck(project);
	const std::filesystem::path uses[] = { DuckRecordings(project) };
	{
		static constexpr SMigrationStep table[] = { { "model-materials", "M9a", true, {}, &MigrateModelMaterials } };
		const CScopedMigrationSteps steps(table);
		CMigrateRig rig(project.Tree.Resolve(), project.Root(), true);
		ASSERT_TRUE(rig.bOpened);
		const SMigratePlan plan = PlanMigrations("model-materials", project.Root());
		ASSERT_TRUE(plan.Error.IsEmpty() && plan.InternalError.IsEmpty() && plan.UsageError.IsEmpty())
			<< plan.Error.CStr() << plan.InternalError.CStr() << plan.UsageError.CStr();
		ASSERT_EQ(plan.Steps.size(), 1u);
		std::vector<SMigrateResult> results;
		ASSERT_TRUE(RunMigrations(
			plan.Steps, rig.Context(uses),
			[&] (const SMigrationStep&, const SMigrateResult& Result, const SMigrationStep*)
		{
			results.push_back(Result);
		}));
		ASSERT_EQ(results.size(), 1u);
		EXPECT_TRUE(results.front().bComplete) << Describe(results.front()).CStr();
		EXPECT_TRUE(results.front().bRecorded);
		EXPECT_EQ(results.front().Changed, 3u);
		SMigrationsFile ledger;
		ASSERT_TRUE(ReadMigrations(project.Root(), ledger));
		EXPECT_NE(
			std::find(ledger.Applied.begin(), ledger.Applied.end(), FString("model-materials")), ledger.Applied.end());
	}

	CMigrateRig rig(project.Tree.Resolve(), project.Root(), false);
	ASSERT_TRUE(rig.bOpened);
	CTestBuilds builds(rig);
	const auto imports = builds.ModelImports(*SGuid::Parse(DuckModelGuid));
	for (const FStringView guid : { FStringView(DuckMat0Guid), FStringView(DuckMat1Guid) })
	{
		EXPECT_NE(std::find(imports.begin(), imports.end(), SAssetId { *SGuid::Parse(guid), {} }), imports.end())
			<< guid.ToStdString();
	}
	SValidateOptions options;
	options.Mounts = rig.Desc.Mounts.get();
	options.Rules = &rig.Registry->GetRules();
	std::vector<SDiagnostic> problems;
	RunValidation(rig.Registry->Live(), options, problems);
	EXPECT_EQ(test::rules::CountCode(problems, Mig002), 0u) << test::rules::DescribeDiagnostics(problems).CStr();
}

// Git sees exactly the planned Content changes. The same migration without a provider produces the same bytes so
// checkout policy cannot change the documents or Remap.
TEST(MigrateModels, GitsProviderAndNoneWriteTheSameFiles)
{
	const std::optional<std::filesystem::path> git = platform::FindOnPath("git");
	if (!git.has_value())
	{
		GTEST_SKIP() << "no git.exe on PATH";
	}
	const CScopedDdc ddc("Git качка");
	CModelProject project("Качка під Git");
	CopyDuck(project);
	const std::filesystem::path uses[] = { DuckRecordings(project) };
	const std::filesystem::path repository = project.Root();
	ASSERT_EQ(test::RunGit(*git, repository, { "init", "-q" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(*git, repository, { "add", "-A" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(*git, repository, { "commit", "-q", "-m", "model materials" }).ExitCode, 0);
	{
		CGitVcsProvider provider;
		ASSERT_TRUE(provider.Detect(FString::FromPath(project.Content())));
		CMigrateRig rig(project.Tree.Resolve(), repository, true, &provider);
		ASSERT_TRUE(rig.bOpened);
		const SMigrateResult result = rig.Run(uses);
		EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
		EXPECT_EQ(result.Changed, 3u);
	}
	const test::SProcessResult status = test::RunGit(*git, repository, { "status", "--porcelain", "--", "Content" });
	ASSERT_EQ(status.ExitCode, 0) << status.Errors.CStr();
	EXPECT_EQ(
		status.Output,
		" M Content/Models/Duck/Duck.gltf.meta\n M Content/Models/Duck/Duck_mat0.frt\n"
		" M Content/Models/Duck/Duck_mat1.frt\n")
		<< status.Output.CStr();

	CModelProject plain("Качка без VCS");
	CopyDuck(plain);
	const std::filesystem::path plainUses[] = { DuckRecordings(plain) };
	CMigrateRig rig(plain.Tree.Resolve(), plain.Root(), true, nullptr, true);
	ASSERT_TRUE(rig.bOpened);
	ASSERT_EQ(rig.Context().Provider, nullptr);
	const SMigrateResult result = rig.Run(plainUses);
	EXPECT_TRUE(result.bComplete) << Describe(result).CStr();
	EXPECT_EQ(result.Changed, 3u);
	for (const FStringView file : DuckWrites)
	{
		EXPECT_EQ(plain.Read(file), project.Read(file)) << file.ToStdString();
	}
}

#else

TEST(MigrateModels, IsADevTool)
{
	GTEST_SKIP()
		<< "the model-materials migration, the recording reader and the build service are dev tools (FRT_WITH_DEV_TOOLS)";
}

#endif
