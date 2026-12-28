#include "EditorSmokeTest.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <vector>

#include "EnginePaths.h"
#include "Timer.h"
#include "Window.h"
#include "GameInstance.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRefConst.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSet.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/MigrateTextures.h"
#include "Assets/Meta/ProblemList.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/Builders/TextureKernel.h"
#include "Assets/Registry/DataView.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Tools/BlenderTool.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Tools/ToolBridge.h"
#include "Assets/Types/MaterialType.h"
#include "Assets/Types/MeshContentsLine.h"
#include "Assets/Types/TextureType.h"
#include "Assets/Types/TextureTypes.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Config/Config.h"
#include "Containers/String.h"
#include "ECS/CoreComponents.h"
#include "ECS/World.h"
#include "Engine/AssetStage.h"
#include "Engine/Automation.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "Entity.h"
#include "Functional/FunctionRef.h"
#include "Hash/StableHash.h"
#include "WorldScene.h"
#include "Graphics/Camera.h"
#include "Graphics/Mesh.h"
#include "Graphics/Model.h"
#include "Graphics/SceneExtraction.h"
#include "Graphics/Render/MaterialData.h"
#include "Graphics/Render/Renderer.h"
#include "Graphics/Render/Scene/GpuGeometryPool.h"
#include "Graphics/Render/Scene/GpuScene.h"
#include "Graphics/Render/Scene/GpuTexturePool.h"
#include "Graphics/Render/Scene/WorldExtraction.h"
#include "Graphics/Render/TextureAsset.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Timestamp.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTreeJson.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/DocumentIO.h"
#include "Reflect/ReflectedAccess.h"
#include "Reflect/TypeRegistry.h"
#include "UI/DebugTools.h"
#include "UI/LoadedAssetsPanel.h"

#include "imgui.h"

#include "Editor.h"
#include "ViewportCamera.h"


namespace frt::editor
{
// The inspector's line above a material document's fields when the document names a base: (asset-manager M9a decision 63),
// defined in InspectorPanel.cpp beside the header that draws it; empty for any other document.
FString DescribeMaterialBase (const assets::CDataDocument& Document, const assets::CRegistryView* View);
// The same over a document's tree, from its Root.
FString DescribeMaterialBaseOf (reflect::HDataNode Root, const assets::CRegistryView* View);
// The line the inspector's header last drew above Document's fields (InspectorPanel.cpp records it as it draws it); empty when it
// drew none for Document, or drew another document last.
FString GetDrawnMaterialBase (const assets::CDataDocument& Document);


namespace
{
// Everything a play session could plausibly change: entities, camera, environment, clock.
uint64 HashWorld (const CWorldScene& World)
{
	uint64 hash = 14695981039346656037ull;   // FNV-1a
	const auto mix = [&hash] (const void* Data, size_t Size)
	{
		for (size_t i = 0u; i < Size; ++i)
		{
			hash = (hash ^ static_cast<const uint8*>(Data)[i]) * 1099511628211ull;
		}
	};
	const auto mixTransform = [&mix] (const math::STransform& Transform)
	{
		mix(&Transform.GetTranslation(), sizeof(Vector3f));
		mix(&Transform.GetRotation(), sizeof(Vector3f));
		mix(&Transform.GetScale(), sizeof(Vector3f));
	};
	for (const memory::TRefShared<CEntity>& entity : World.GetEntities())
	{
		mix(&entity->Id, sizeof(entity->Id));
		mix(entity->Name.GetData(), entity->Name.Len());
		mixTransform(entity->Transform);
	}
	mixTransform(World.Camera.Transform);
	mix(&World.Environment.TimeOfDay, sizeof(World.Environment.TimeOfDay));
	mix(&World.Clock.TotalSeconds, sizeof(World.Clock.TotalSeconds));
	mix(&World.Clock.SimulatedFrames, sizeof(World.Clock.SimulatedFrames));
	return hash;
}

// A key press or release through the window's message queue, as Windows would deliver it: both
// the engine's input and ImGui see it.
void PostKey (CEngine& Engine, uint32 VirtualKey, uint32 ScanCode, bool bExtended, bool bDown)
{
	LPARAM lParam = 1 | (static_cast<LPARAM>(ScanCode) << 16) | (bExtended ? (LPARAM(1) << 24) : 0);
	if (!bDown)
	{
		lParam |= (LPARAM(1) << 30) | (LPARAM(1) << 31);
	}
	::PostMessageW(Engine.GetWindow()->GetHandle(), bDown ? WM_KEYDOWN : WM_KEYUP, VirtualKey, lParam);
}

void PostCtrlP (CEngine& Engine, bool bDown)
{
	if (bDown)
	{
		PostKey(Engine, VK_CONTROL, 0x1D, false, true);
		PostKey(Engine, 'P', 0x19, false, true);
	}
	else
	{
		PostKey(Engine, 'P', 0x19, false, false);
		PostKey(Engine, VK_CONTROL, 0x1D, false, false);
	}
}

float Distance (const Vector3f& A, const Vector3f& B)
{
	const Vector3f d = A - B;
	return std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
}

bool Near (float A, float B, float Tolerance = 1e-4f)
{
	return std::abs(A - B) <= Tolerance;
}

// A 1x1 RGBA PNG: a texture the Demo's rules import, small enough to hash at once.
constexpr uint8 TinyPng[] = {
	0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00,
	0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4, 0x89, 0x00, 0x00, 0x00, 0x0A, 0x49,
	0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0x00, 0x01, 0x00, 0x00, 0x05, 0x00, 0x01, 0x0D, 0x0A, 0x2D, 0xB4, 0x00, 0x00,
	0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
};

// How long the lifecycle may take to create the meta: its creation delay and VCS settle time, and a slow machine.
constexpr double MetaCreationTimeoutSeconds = 30.0;

// What the smoke test opens in the Data Browser in place ("[smoke] ok the Data Browser shows <n> of <m> record(s) of
// type:frt.Texture with a Width column"), and the table it writes on a scratch copy and lists there (M5, §12.2).
constexpr FStringLiteral DataBrowserQuery = "type:frt.Texture";
constexpr FStringLiteral SmokeTableName = "SmokeTable.frt";
constexpr FStringLiteral SmokeTableQuery = "rows table:SmokeTable";
// A table whose $rowType no module registers: TYPE001, and its rows gathered schema-free (§5.5 step 4).
constexpr FStringLiteral SmokeTableText =
	"$type: frt.DataTable\n"
	"$rowType: Smoke.UnregisteredRow\n"
	"Rows:\n"
	"  Alpha: { Damage: 10 }\n"
	"  Beta: { Damage: 20 }\n";
constexpr uint32 SmokeTableRows = 2u;

// Path is Directory or below it, as the disk resolves both (spelling, case and links do not matter).
bool IsInside (const std::filesystem::path& Path, const std::filesystem::path& Directory)
{
	return platform::IsAtOrBelowResolved(Path, Directory);
}

// ---- Blank's data (M6 piece L6: decision 42, V19, V20 and V22's smoke halves) ----

// Blank's scene and shapes table by the GUIDs of their committed metas (Templates/Blank/Content/Data), which a project made
// from Blank keeps (FRT.bat new never rewrites a meta, only the file names: its scene is <Name>Scene.frt). Their ids need no
// lookup (GetIdOf), so a renamed copy's stale path hints are never checked.
constexpr assets::SAssetRefConst BlankSceneAsset =
	FRT_ASSET("7c425d2180ca46f7a016c462d46a7e47", "/Project/Data/BlankScene.frt");
constexpr assets::SAssetRefConst BlankShapesAsset =
	FRT_ASSET("f76cdedce397466ea378aca646519fc1", "/Project/Data/BlankShapes.frt");

// The field the scratch copy's inspector edits, the two values it toggles between (the template's is the first) and the
// line the canonical emitter writes for each: a copy edited and saved by an earlier run holds the second.
constexpr FStringLiteral EditedField = "CameraTranslation";
constexpr float CameraYs[] = { 1.5f, 2.5f };
constexpr FStringLiteral CameraValues[] = { "[ 0, 1.5, -6 ]", "[ 0, 2.5, -6 ]" };
constexpr FStringLiteral CameraLines[] = { "CameraTranslation: [ 0, 1.5, -6 ]", "CameraTranslation: [ 0, 2.5, -6 ]" };

// How long a scratch-copy edit step waits for its check-out, its transient build, a module reload or a save.
constexpr double DataEditTimeoutSeconds = 30.0;

// ---- the inspector over materials (asset-manager M7 decision 26, piece V7) ----

// Blank's Floor material by the GUID of its committed meta (Templates/Blank/Content/Materials), which M7's migrations keep
// (Floor.frtmat.yml became Floor.frt, its old spelling in the meta's FormerPaths) and a project made from Blank keeps too.
constexpr assets::SAssetRefConst BlankFloorMaterial =
	FRT_ASSET("55f7bd0fe90549b99f3a850eed11b1b9", "/Project/Materials/Floor.frt");
// The material field the scratch copy's inspector edits (the root key `roughness:` of a material document).
constexpr FStringLiteral InspectedField = "roughness";


/**
 * What the data steps keep between frames. File-scope, as the header's members are not L6's to change: one smoke test runs
 * in a process. Strings are FStrings, whose blocks come from the CRT heap, so a run that ends early destroys them safely.
 */
struct SDataSmoke
{
	bool bScene = false;        // the project has Blank's scene (a record of its GUID)
	FString ScenePath;          // its mount path
	assets::SAssetId SceneId;   // its main asset id (the document's)
	// V22: every live slot's counts and state before the first Play, and at the same point of the first Play.
	FString BeforePlay;
	FString DuringPlay;
	uint32 ShapesPublicBefore = 0u;

	// V19's smoke half, on a scratch copy: a state machine stepped every frame from its first step on.
	enum class EStep : uint8
	{
		Idle,
		AwaitDocument,
		AwaitEdit,
		AwaitReload,
		AwaitUndo,
		AwaitSave,
		Done
	};

	EStep Step = EStep::Idle;
	uint64 Deadline = 0u;         // platform::ReadTimestamp ticks
	std::filesystem::path File;   // the scene's file
	FString FileText;             // its bytes before the edits
	uint32 From = 0u;             // which of CameraLines the file holds; the edit sets the other
	uint64 Revision = 0u;         // the document's revision before the step's request
	uint32 GameReloads = 0u;
	// AwaitReload: the scene's slot and its ContentVersion before the reload. Its barrier releases the scene's payload (a
	// game type's) and the resume publishes one again, so the version rises (or the slot is another): an edited payload the
	// reload left untouched would show the edit without proving that it survived anything.
	assets::HAsset SceneSlot;
	uint32 SceneVersion = 0u;
};


SDataSmoke& GetDataSmoke ()
{
	static SDataSmoke state;
	return state;
}

// The row the Loaded assets window shows for Id (ui::CLoadedAssetsModel, which reads the slot table's counts and state);
// an empty row (invalid Slot) when no live slot has it.
ui::SLoadedAssetRow DescribeAsset (CEngine& Engine, assets::SAssetId64 Id)
{
	ui::CLoadedAssetsModel model;
	model.Refresh(Engine.GetAssets().GetStreamableManager());
	for (uint32 i = 0u; i < model.GetRowCount(); ++i)
	{
		if (model.GetRowSlot(i).IsValid())
		{
			ui::SLoadedAssetRow row = model.DescribeRow(i);
			if (row.Id == Id)
			{
				return row;
			}
		}
	}
	return {};
}


// A material document of the project the manager has loaded (M9a decision 4: found among its frt.Material slots, as the
// Loaded assets window lists them): its id and its file.
struct SLoadedMaterial
{
	assets::SAssetId64 Id;
	std::filesystem::path File;
};


// Every Ready frt.Material slot whose record is a file inside the project's Content/, sorted by file path (so every run picks
// the same ones): the materials the smoke edits.
std::vector<SLoadedMaterial> FindLoadedProjectMaterials (CEngine& Engine)
{
	const std::filesystem::path content = paths::GetProjectContentDir();
	ui::CLoadedAssetsModel model;
	model.Refresh(Engine.GetAssets().GetStreamableManager());
	std::vector<SLoadedMaterial> found;
	for (uint32 i = 0u; i < model.GetRowCount(); ++i)
	{
		if (!model.GetRowSlot(i).IsValid())
		{
			continue;
		}
		const ui::SLoadedAssetRow row = model.DescribeRow(i);
		if (row.AssetType != FStringView("frt.Material") || row.State != assets::EAssetState::Ready
			|| !row.Name.StartsWith('/'))
		{
			continue;
		}
		const std::optional<std::filesystem::path> file = paths::FromMountPath(row.Name.View());
		std::error_code ec;
		if (file.has_value() && IsInside(*file, content) && std::filesystem::is_regular_file(*file, ec))
		{
			found.push_back(SLoadedMaterial { row.Id, *file });
		}
	}
	std::sort(
		found.begin(), found.end(),
		[] (const SLoadedMaterial& A, const SLoadedMaterial& B) { return A.File < B.File; });
	return found;
}

/**
 * V22's snapshot: every live slot's id, debug name, state and public, private and pin counts, one line each, sorted by id,
 * as the Loaded assets window reads them; and the load sets that hold slots ("set <name>: <n> slot(s)").
 */
FString SnapshotSlots (CEngine& Engine)
{
	ui::CLoadedAssetsModel model;
	model.Refresh(Engine.GetAssets().GetStreamableManager());
	std::vector<FString> lines;
	for (uint32 i = 0u; i < model.GetRowCount(); ++i)
	{
		const ui::SLoadedAssetRow row = model.DescribeRow(i);
		lines.push_back(FString::Format(
			"{:016x} {} state {} public {} private {} pins {}", row.Id.Value, row.Name, static_cast<uint32>(row.State),
			row.PublicRefs, row.PrivateRefs, row.Pins));
	}
	std::sort(lines.begin(), lines.end(), [] (const FString& A, const FString& B) { return A.View() < B.View(); });
	for (const ui::SLoadedAssetSet& set : model.GetSets())
	{
		lines.push_back(FString::Format("set {}: {} slot(s)", set.Name, set.Slots));
	}
	FString text;
	for (const FString& line : lines)
	{
		text += line;
		text += '\n';
	}
	return text;
}

// "identical" or the first line in which two snapshots differ.
FString CompareSnapshots (FStringView Expected, FStringView Actual)
{
	std::vector<FStringView> a;
	std::vector<FStringView> b;
	for (const FStringView line : Expected.Lines())
	{
		a.push_back(line);
	}
	for (const FStringView line : Actual.Lines())
	{
		b.push_back(line);
	}
	for (size_t i = 0u; i < a.size() || i < b.size(); ++i)
	{
		const FStringView left = i < a.size() ? a[i] : FStringView("(none)");
		const FStringView right = i < b.size() ? b[i] : FStringView("(none)");
		if (left != right)
		{
			return FString::Format("line {}: '{}', now '{}'", i + 1u, left, right);
		}
	}
	return FString("identical");
}


/**
 * What a Stop left of the slots, against the snapshot before the first Play: every slot and set of Before with the counts and
 * state it had, and beside them only the AddedData data slots the game loaded while it played, which nothing holds any more (no
 * ref, no pin: the soft cache keeps them until it needs the room). Text is "identical" where the game loaded nothing.
 */
struct SAfterStop
{
	bool bOk = false;
	FString Text;
};


SAfterStop CompareAfterStop (FStringView Before, FStringView After, uint32 AddedData)
{
	std::vector<FStringView> before;
	for (const FStringView line : Before.Lines())
	{
		before.push_back(line);
	}
	// Both are sorted the same way, so what is left of After once Before's lines are taken out is what the game added.
	FString kept;
	uint32 added = 0u;
	size_t next = 0u;
	for (const FStringView line : After.Lines())
	{
		if (next < before.size() && line == before[next])
		{
			++next;
		}
		else if (!line.StartsWith("set ") && line.EndsWith(" public 0 private 0 pins 0"))
		{
			++added;
			continue;
		}
		kept += line;
		kept += '\n';
	}
	if (kept != Before)
	{
		return { false, CompareSnapshots(Before, kept) };
	}
	if (added != AddedData)
	{
		return { false, FString::Format("{} slot(s) more that nothing holds, {} of them data", added, AddedData) };
	}
	return {
		true,
		added == 0u
			? FString("identical")
			: FString::Format("identical, and {} slot(s) the game loaded, held by nothing", added)
	};
}

// A load set holds slots under that name now.
bool HasSet (CEngine& Engine, FStringView Name)
{
	ui::CLoadedAssetsModel model;
	model.Refresh(Engine.GetAssets().GetStreamableManager());
	return std::any_of(
		model.GetSets().begin(), model.GetSets().end(),
		[&] (const ui::SLoadedAssetSet& Set) { return Set.Name == Name; });
}

// A [x, y, z] value's y; nullopt for anything else.
std::optional<float> ReadVectorY (reflect::HDataNode Value)
{
	if (!Value.IsSequence() || Value.GetCount() != 3u)
	{
		return std::nullopt;
	}
	const std::optional<double> y = Value.GetValue(1u).AsDouble();
	return y.has_value() ? std::optional<float>(static_cast<float>(*y)) : std::nullopt;
}

// The y of Field in the payload of Id's slot, read as the Loaded assets window's payload view reads it (the typed instance
// through reflection: the editor cannot name the game's types); nullopt when it has none.
std::optional<float> ReadPayloadY (CEngine& Engine, assets::SAssetId64 Id, FStringView Field)
{
	ui::CLoadedAssetsModel model;
	assets::CStreamableManager& manager = Engine.GetAssets().GetStreamableManager();
	model.Refresh(manager);
	model.Select(assets::detail::FindLoaded(Id));
	model.Refresh(manager);
	const reflect::IReflectedAccess* access = model.GetPayloadAccess();
	return access != nullptr ? ReadVectorY(access->Read(Field)) : std::nullopt;
}

// A file's bytes as text; empty when it cannot be read.
FString ReadFileText (const std::filesystem::path& File)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(File);
	return bytes.has_value()
		? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
		: FString();
}

// A [r, g, b, a] value as a colour; nullopt for anything else.
std::optional<SColor> ReadColor (reflect::HDataNode Value)
{
	if (!Value.IsSequence() || Value.GetCount() != 4u)
	{
		return std::nullopt;
	}
	float channels[4] = {};
	for (uint32 i = 0u; i < 4u; ++i)
	{
		const std::optional<double> channel = Value.GetValue(i).AsDouble();
		if (!channel.has_value())
		{
			return std::nullopt;
		}
		channels[i] = static_cast<float>(*channel);
	}
	return SColor(channels[0], channels[1], channels[2], channels[3]);
}

// The last segment of a mount path ("Floor.frt").
FStringView MountPathName (FStringView MountPath) noexcept
{
	const uint32 slash = MountPath.FindLastOf("/");
	return slash != FStringView::NotFound ? MountPath.RightChop(slash + 1u) : MountPath;
}

/**
 * Why Saved is not Original saved canonically with one root key changed, or empty when it is: Saved is what EmitDocument
 * writes for its own tree as a Type document (canonical: emitting it again changes no byte), and apart from its lines that
 * start with `<Key>:` it is Original line for line, with exactly one such line, Line, where Original had at most one -
 * what git diff shows of the scratch copy (everything is staged by FRT.bat new): that one key.
 */
FString CompareSavedDocument (
	FStringView Original,
	FStringView Saved,
	reflect::TypeId Type,
	FStringView Key,
	FStringView Line)
{
	reflect::CDataTree tree;
	SDiagnostic error;
	if (!reflect::ParseYaml(Saved, tree, &error))
	{
		return FString::Format("it does not parse: {}", error.Message);
	}
	FString emitted;
	if (!reflect::EmitDocument(tree, Type, emitted, &error))
	{
		return FString::Format("the canonical emitter refuses it: {}", error.Message);
	}
	if (emitted.View() != Saved)
	{
		return FString("it is not canonical: emitting it again changes it");
	}
	const FString prefix = FString::Format("{}:", Key);
	std::vector<FStringView> before;
	std::vector<FStringView> after;
	std::vector<FStringView> keyBefore;
	std::vector<FStringView> keyAfter;
	for (const FStringView line : Original.Lines())
	{
		(line.StartsWith(prefix.View()) ? keyBefore : before).push_back(line);
	}
	for (const FStringView line : Saved.Lines())
	{
		(line.StartsWith(prefix.View()) ? keyAfter : after).push_back(line);
	}
	if (before != after)
	{
		return FString::Format("it differs from what it was in a line that is not {}'s", Key);
	}
	if (keyAfter.size() != 1u || keyAfter[0] != Line || keyBefore.size() > 1u)
	{
		return FString::Format("its {} line(s) are {}, before {}", Key, keyAfter.size(), keyBefore.size());
	}
	return FString();
}

/**
 * The smoke's material edit (M7 piece R7a), format-agnostic: the material file's top-level `roughness:` line - a line that
 * starts with it, at column 0 - replaced by `roughness: <Roughness>` (LF), or that line appended when there is none, every
 * other byte kept; a legacy `.frtmat.yml` (v2, v3, the v4 body under its header) and a `.frt` document both spell the root
 * key so, so the edit works before and after the migrations. Written through the scratch copy's asset writer (a journalled
 * WriteFile whose precondition is the bytes read), as the editor saves. Empty when it was written; else why not.
 */
/**
 * Bytes written over File through the scratch copy's asset writer, as the editor saves: one journalled WriteFile (Verb names
 * the op) whose precondition is Prior, the bytes read before. Empty when it was written; else why not.
 */
FString WriteThroughAssetWriter (
	CEngine& Engine,
	const std::filesystem::path& File,
	std::span<const uint8> Prior,
	std::span<const uint8> Bytes,
	FStringView Verb)
{
	assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	assets::CAssetRepairs* repairs = registry != nullptr ? registry->GetRepairs() : nullptr;
	if (repairs == nullptr || !registry->IsWriter())
	{
		return "this run is not the project's asset writer";
	}
	const assets::CMountTable& mounts = registry->GetMounts();
	const assets::SMount* mount = mounts.FindContaining(File);
	const std::optional<FString> mountPath = paths::ToMountPath(File);
	assets::CAssetWriter* writer = mount != nullptr ? repairs->GetWriterOf(mount->Id) : nullptr;
	if (writer == nullptr || !mountPath.has_value())
	{
		return "no asset writer writes it";
	}
	assets::SAssetOp op;
	op.Id = assets::SGuid::NewRandom();
	op.Verb = FString(Verb);
	assets::SAssetOpStep& step = op.Steps.emplace_back();
	step.Kind = assets::EAssetOpStep::WriteFile;
	step.Path = *mountPath;
	step.Bytes.assign(Bytes.begin(), Bytes.end());
	step.Prior = assets::EAssetOpPrior::Holds;
	step.PriorHash = hash::HashContent(Prior);
	const assets::SAssetCommandResult result = assets::RunAssetOp(*writer, std::move(op));
	if (!result.IsOk() || result.Report.bStale)
	{
		return result.Report.bStale ? FString("it changed on disk since it was read")
			: !result.Problems.empty() ? result.Problems.front().Message
			: FString("the write failed");
	}
	return FString();
}

FString WriteMaterialRoughness (CEngine& Engine, const std::filesystem::path& File, float Roughness)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(File);
	if (!bytes.has_value())
	{
		return "it cannot be read";
	}
	const FStringView text(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size()));
	const FString line = FString::Format("roughness: {}\n", Roughness);
	FString edited;
	bool bReplaced = false;
	uint32 start = 0u;
	while (start < text.Len())
	{
		const uint32 newline = text.Find('\n', start);
		const uint32 end = newline != FStringView::NotFound ? newline + 1u : text.Len();
		const FStringView current = text.Mid(start, end - start);
		if (!bReplaced && current.StartsWith("roughness:"))
		{
			edited += line;
			bReplaced = true;
		}
		else
		{
			edited += current;
		}
		start = end;
	}
	if (!bReplaced)
	{
		if (!edited.IsEmpty() && !edited.EndsWith('\n'))
		{
			edited += "\n";
		}
		edited += line;
	}
	return WriteThroughAssetWriter(Engine, File, *bytes, edited.View().AsBytes(), "smoke-edit-material");
}

/**
 * V19's smoke half on a scratch copy, one step per call (every frame while it runs; Check is the smoke test's): an unsaved
 * inspector edit of the scene's CameraTranslation shows in its payload (a transient build) while the file is unchanged;
 * it survives a module reload (TouchGameBuild: the barrier releases the payload, the resume publishes it again - the
 * slot's ContentVersion rises - and the dirty-documents hook builds the edit again); Undo restores the file's value
 * in the payload and leaves the document clean; Redo and Save write the canonical file, which differs from what it was
 * in exactly that field's line. A step not done within DataEditTimeoutSeconds fails and ends the sequence.
 */
void UpdateDataEdits (
	CEditor& Editor,
	CEngine& Engine,
	TFunctionRef<void(bool, FStringView)> Check,
	TFunctionRef<void()> TouchGameBuild)
{
	using EStep = SDataSmoke::EStep;
	SDataSmoke& data = GetDataSmoke();
	const bool bLate = platform::ReadTimestamp() >= data.Deadline;
	CInspectorPanel& inspector = Editor.GetInspector();
	assets::CDocumentAccess* access = inspector.GetAccess();
	assets::CDataDocument* document =
		access != nullptr && inspector.GetTarget().Id == data.SceneId ? access->GetDocument() : nullptr;
	assets::CDocumentSet& documents = Editor.GetDocuments();
	const assets::SAssetId64 scene = assets::GetIdOf(BlankSceneAsset);
	const uint32 to = 1u - data.From;
	const std::optional<float> payloadY = ReadPayloadY(Engine, scene, EditedField);
	const FString payloadText = payloadY.has_value() ? FString::Format("{}", *payloadY) : FString("none");
	const auto next = [&] (EStep Step)
	{
		data.Step = Step;
		data.Deadline = platform::MakeDeadline(DataEditTimeoutSeconds);
	};
	const auto late = [&] (FStringView What)
	{
		Check(false, What);
		data.Step = EStep::Done;
	};

	switch (data.Step)
	{
		case EStep::AwaitDocument:
		{
			if (document == nullptr || document->IsReadOnly())
			{
				if (bLate)
				{
					late(FString::Format(
						"the inspector opened {} for writing ({})", data.ScenePath,
						document == nullptr ? FStringView("no document") : document->GetReadOnlyReason().View()));
				}
				return;
			}
			reflect::SReflectedEdit edit;
			edit.Op = reflect::EReflectedEditOp::Set;
			edit.FieldPath = FString(EditedField);
			const bool bParsed = reflect::ParseYaml(FStringView(CameraValues[to]), edit.Value);
			data.Revision = document->GetRevision();
			Check(
				bParsed && access->RequestEdit(edit),
				FString::Format(
					"the inspector asks to set {} of {} to {}", EditedField, data.ScenePath, CameraValues[to]));
			next(EStep::AwaitEdit);
			return;
		}
		case EStep::AwaitEdit:
		{
			// The first edit checks the file out on a worker (J6), then the transient build swaps into the slot in a full Pump.
			const bool bApplied = document != nullptr && document->GetRevision() != data.Revision && document->IsDirty()
				&& !documents.HasPending();
			if (!bApplied || payloadY != CameraYs[to])
			{
				if (bLate)
				{
					late(FString::Format(
						"an unsaved edit of {}'s {} shows in its payload (applied: {}; the payload's y: {})",
						data.ScenePath, EditedField, bApplied, payloadText));
				}
				return;
			}
			Check(
				ReadFileText(data.File) == data.FileText,
				FString::Format(
					"an unsaved edit of {}'s {} shows in its payload (y {}, a transient "
					"build), and the file is unchanged",
					data.ScenePath, EditedField, payloadText));
			data.GameReloads = Editor.GetGameReloads();
			data.SceneSlot = assets::detail::FindLoaded(scene);
			data.SceneVersion = assets::detail::GetContentVersion(data.SceneSlot);
			TouchGameBuild();
			next(EStep::AwaitReload);
			return;
		}
		case EStep::AwaitReload:
		{
			// The reload (at the next frame): its barrier released the scene's payload and the resume published one again (the
			// slot's ContentVersion rose, or another slot has it), then the dirty-documents hook's transient build put the edit
			// back once the new module loaded.
			const assets::HAsset slot = assets::detail::FindLoaded(scene);
			const uint32 version = assets::detail::GetContentVersion(slot);
			const bool bRemade = slot.IsValid() && (slot != data.SceneSlot || version > data.SceneVersion);
			if (Editor.GetGameReloads() == data.GameReloads || !bRemade || payloadY != CameraYs[to])
			{
				if (bLate)
				{
					late(FString::Format(
						"the unsaved edit survives a module reload (reloads {} -> {}; the scene's content version {} -> {}{}; "
						"the payload's y: {})",
						data.GameReloads, Editor.GetGameReloads(), data.SceneVersion, version,
						slot != data.SceneSlot ? FStringView(", another slot") : FStringView(), payloadText));
				}
				return;
			}
			Check(
				document != nullptr && document->IsDirty(),
				FString::Format(
					"the unsaved edit survives a module reload: the scene's payload was "
					"made again (content version {} -> {}{}) and its y is {} again, the document still unsaved",
					data.SceneVersion, version, slot != data.SceneSlot ? FStringView(", another slot") : FStringView(),
					payloadText));
			data.Revision = document != nullptr ? document->GetRevision() : 0u;
			documents.RequestUndo(data.SceneId);
			next(EStep::AwaitUndo);
			return;
		}
		case EStep::AwaitUndo:
		{
			const bool bUndone = document != nullptr && document->GetRevision() != data.Revision && !document->IsDirty()
				&& !documents.HasPending();
			if (!bUndone || payloadY != CameraYs[data.From])
			{
				if (bLate)
				{
					late(FString::Format(
						"Undo restores {} (undone: {}; the payload's y: {})", data.ScenePath, bUndone, payloadText));
				}
				return;
			}
			Check(
				ReadFileText(data.File) == data.FileText,
				FString::Format(
					"Undo restores the file's {} in the payload (y {}) and leaves {} clean", EditedField, payloadText,
					data.ScenePath));
			documents.RequestRedo(data.SceneId);
			documents.RequestSave(data.SceneId);
			next(EStep::AwaitSave);
			return;
		}
		case EStep::AwaitSave:
		{
			// Saved, and the redone edit's transient build (the document clean again, its revision moved) swapped into the slot.
			const FString text = ReadFileText(data.File);
			if (document == nullptr || documents.HasPending() || document->IsDirty() || text == data.FileText
				|| payloadY != CameraYs[to])
			{
				if (bLate)
				{
					late(FString::Format(
						"Redo and Save write {} ({}; the payload's y: {})", data.ScenePath,
						document != nullptr ? document->GetStatus().View() : FStringView("no document"), payloadText));
				}
				return;
			}
			// What git diff shows of the copy (everything is staged by FRT.bat new): that one line, and nothing else.
			const FString expected = data.FileText.Replace(CameraLines[data.From], CameraLines[to]);
			Check(
				expected != data.FileText && text == expected,
				FString::Format(
					"Redo and Save wrote {} canonically: it differs from what it was "
					"only in the line '{}' (the payload's y: {})",
					data.ScenePath, CameraLines[to], payloadText));
			data.Step = EStep::Done;
			return;
		}
		case EStep::Idle:
		case EStep::Done: return;
	}
}

// ---- textures (asset-manager M8: decisions 12, 19, 25, 31, 33, 46; piece V8) ----

// Demo's assets the texture edits use on a scratch copy, by the GUIDs of their committed metas (FRT.bat new keeps them): the
// texture the reload overwrites (cube_mat0's albedo, 512x512) and the two committed images of its size it is overwritten with
// in turn (an earlier run of the same copy wrote the first); the material document whose albedo the leak edits switch, its
// texture A and the texture B no drawn material uses (both sRGB, as the albedo slot is: no MIG002). A project without them
// (Blank) skips those steps.
constexpr assets::SAssetRefConst DemoReloadedTexture =
	FRT_ASSET("8bacbb9bdb4f4d09a3284600b93ec76e", "/Project/Models/Cube/Cube_BaseColor.png");
constexpr assets::SAssetRefConst DemoReloadSources[] = {
	FRT_ASSET("bdea1accf9c44191bd8a86d8977c20a1", "/Project/Models/Cube/Cube_MetallicRoughness.png"),
	FRT_ASSET("66d6cc786ffc48999852aeab007e9eee", "/Project/Models/Duck/DuckCM.png"),
};
constexpr assets::SAssetRefConst DemoLeakMaterial =
	FRT_ASSET("a5737728d59f41aa91114cc08654f84b", "/Project/Models/Duck/Duck_mat0.frt");
constexpr assets::SAssetRefConst DemoLeakTextures[] = {
	FRT_ASSET("66d6cc786ffc48999852aeab007e9eee", "/Project/Models/Duck/DuckCM.png"),
	FRT_ASSET("a507c485b41f45fa9e90757c82bfdd97", "/Project/Models/Fox/Texture.png"),
};
// How the leak edits spell each texture in the material document (its albedo's texture reference, as M7's migration wrote it).
constexpr FStringLiteral DemoLeakTextureRefs[] = {
	"{ $asset: 66d6cc786ffc48999852aeab007e9eee, path: /Project/Models/Duck/DuckCM.png }",
	"{ $asset: a507c485b41f45fa9e90757c82bfdd97, path: /Project/Models/Fox/Texture.png }",
};
// The leak step's edits (§16.2): alternating A and B, ending on A.
constexpr uint32 LeakEdits = 10u;

// ---- models (asset-manager M9a decisions 25, 33, 44, 45, 47, 63; piece V9) ----

// The model the scratch copy's model reload edits (decision 33), by its meta's GUID, its buffer (a companion of the .gltf, no
// asset of its own) and where the buffer's first POSITION float is (Duck.gltf: accessor 2, buffer view 1 at byte 0, its offset
// 28788; WatchedReloadTest's edit). A project without it (Blank) skips the step.
constexpr assets::SAssetRefConst DemoReloadedModel =
	FRT_ASSET("38cc1301eff24814951eedafd5800f8d", "/Project/Models/Duck/Duck.gltf");
constexpr FStringLiteral DemoReloadedBuffer = "Duck0.bin";
constexpr size_t DuckFirstPositionByte = 28788u;
// The material document whose base: line the inspector shows in place (decision 63): C9's Duck_mat1.frt, whose base is the
// material Assimp appends to Duck.gltf ("material:#default"). A project without it (Blank) skips the step.
constexpr assets::SAssetRefConst DemoBaseMaterial =
	FRT_ASSET("835eb0dbdb1045eb90a47e76cbc6a92f", "/Project/Models/Duck/Duck_mat1.frt");
// Decision 44: a module reload's line closes at the end of the rebuilt world's fourth rendered frame (its first CGpuScene Update
// is frame 1; a compaction requested there runs at frame 4): the smoke test reads the reload's figures from then on.
constexpr uint64 ModuleReloadFrames = 4u;
// A drawn mesh's GPU buffers (CGpuGeometryPool's ops, S1-57: RT vertices, raster vertices, indices), for the first idle's line.
constexpr uint32 BuffersPerMesh = 3u;
// The entity the budget-pressure step destroys and brings back (decision 33 (b)): Demo's game code spawns it.
constexpr FStringLiteral BudgetEntity = "Sponza";
// Decision 12 (b): a material entry not drawn for 600 Updates releases its claims; the step waits one Update more.
constexpr uint64 UndrawnReleaseUpdates = 601u;
// The undrawn window's BLAS figures are taken this many Updates after the destroy (a compaction asked for before it runs within
// MaxFramesInFlight + 1), and the mesh and BLAS must be seen held within BudgetHeldSlack Updates of the window's last one.
constexpr uint64 BudgetBlasFrom = 10u;
constexpr uint64 BudgetHeldSlack = 10u;
// Readbacks per frame (decision 46): each holds a staging texture until its frame's fence, so a few at a time.
constexpr uint32 ReadBacksPerFrame = 8u;
// How long the first idle may take (Debug from an empty DDC builds every texture first), and each texture step's wait.
constexpr double TextureIdleTimeoutSeconds = 180.0;
constexpr double TextureStepTimeoutSeconds = 60.0;
constexpr double MiB = 1024.0 * 1024.0;


// One live texture slot as the Loaded assets window lists it (a reload's hidden slot left out).
struct STextureSlot
{
	assets::HAsset Slot;
	assets::SAssetId64 Id;
	FString Name;   // the catalog's debug name: the mount path, with "#<label>" for a sub-asset
	assets::EAssetState State = assets::EAssetState::Registered;
	uint32 PublicRefs = 0u;
};


// Every live frt.Texture slot, sorted by name.
std::vector<STextureSlot> ListTextureSlots (CEngine& Engine)
{
	ui::CLoadedAssetsModel model;
	model.Refresh(Engine.GetAssets().GetStreamableManager());
	std::vector<STextureSlot> slots;
	for (uint32 i = 0u; i < model.GetRowCount(); ++i)
	{
		const ui::SLoadedAssetRow row = model.DescribeRow(i);
		if (row.Slot.IsValid() && !row.bReload && row.AssetType == "frt.Texture")
		{
			slots.push_back(STextureSlot { row.Slot, row.Id, row.Name, row.State, row.PublicRefs });
		}
	}
	std::sort(
		slots.begin(), slots.end(),
		[] (const STextureSlot& A, const STextureSlot& B) { return A.Name.View() < B.Name.View(); });
	return slots;
}

bool IsResidentState (assets::EAssetState State)
{
	return State == assets::EAssetState::Ready || State == assets::EAssetState::Cached;
}

graphics::CGpuTexturePool& GetTexturePool (CEngine& Engine)
{
	return Engine.GetRenderer()->GetScene().GetTextures();
}

// The number after Prefix in Text (", public 3, ..." gives 3 for ", public "); nullopt without one.
std::optional<uint32> ReadCountAfter (FStringView Text, FStringView Prefix)
{
	const uint32 at = Text.Find(Prefix);
	if (at == FStringView::NotFound)
	{
		return std::nullopt;
	}
	const uint32 start = at + Prefix.Len();
	uint32 end = start;
	while (end < Text.Len() && Text.GetData()[end] >= '0' && Text.GetData()[end] <= '9')
	{
		++end;
	}
	return Text.Mid(start, end - start).ToUInt32();
}

// Whether ExplainResidency's text (Explained) names the load set Set as one holding the slot: a ref of the set's own ("  set
// <Set>: holds it") or a request the set holds ("  request <n> (<where>, set <Set>), ...: holds it": a Preload).
bool IsHeldBySet (FStringView Explained, FStringView Set)
{
	const FString own = FString::Format("  set {}: holds it", Set);
	const FString request = FString::Format(", set {})", Set);
	for (const FStringView line : Explained.Lines())
	{
		if (line.StartsWith(own.View())
			|| (line.StartsWith("  request ") && line.Contains(request.View()) && line.Contains(": holds it")))
		{
			return true;
		}
	}
	return false;
}

/**
 * The leak step's dev read of the streamable manager (CStreamableManager::ExplainResidency): every live texture slot's public
 * ref count against the requests the GPU scene's claims hold on it (one request per claiming entry's slot, decision 10; a
 * request's debug name is its requester's "GpuScene.cpp:<line>"). Returns the slots compared; Mismatch names the first that
 * differs (empty when none).
 */
uint32 CompareTextureRefsWithClaims (CEngine& Engine, FString& Mismatch)
{
	const assets::CStreamableManager& manager = Engine.GetAssets().GetStreamableManager();
	uint32 compared = 0u;
	for (const STextureSlot& slot : ListTextureSlots(Engine))
	{
		FString explained;
		manager.ExplainResidency(slot.Id, explained);
		const std::optional<uint32> publicRefs = ReadCountAfter(explained.View(), ", public ");
		uint32 claims = 0u;
		uint32 others = 0u;
		for (const FStringView line : explained.View().Lines())
		{
			if (line.StartsWith("  request ") && line.Contains(": holds it"))
			{
				++(line.Contains("GpuScene.cpp:") ? claims : others);
			}
		}
		++compared;
		if (Mismatch.IsEmpty() && (!publicRefs.has_value() || *publicRefs != claims || others != 0u))
		{
			Mismatch = FString::Format(
				"{}: public {}, {} request(s) of the GPU scene's claims, {} other request(s)", slot.Name,
				publicRefs.has_value() ? FString::Format("{}", *publicRefs) : FString("unknown"), claims, others);
		}
	}
	return compared;
}

/**
 * The material payload Id names now and its slot's ContentVersion (M9a decisions 4, 33: the payload is the material and a
 * reload swaps it, the ContentVersion one up), or null while it is not resident.
 */
const graphics::SMaterial* FindMaterialPayload (assets::SAssetId64 Id, uint32* OutVersion = nullptr)
{
	const assets::HAsset slot = assets::detail::FindResident(Id);
	if (!slot.IsValid())
	{
		return nullptr;
	}
	if (OutVersion != nullptr)
	{
		*OutVersion = assets::detail::GetContentVersion(slot);
	}
	return static_cast<const graphics::SMaterial*>(assets::detail::GetPayload(slot));
}

/**
 * Decision 10's rule for texture slot TextureSlot (assets::MaterialTextureSlots' order) of Material: the id the GPU scene claims
 * for it (CGpuScene::ResolveClaim, to which CheckTextureClaims holds every drawn entry) - from M9a the id the payload holds
 * (decision 32). Null: no claim. The budget step works out from it which textures only one entity's materials claim, before
 * anything is released.
 */
assets::SAssetId64 ExpectedTextureClaim (const graphics::SMaterial& Material, uint32 TextureSlot)
{
	switch (TextureSlot)
	{
		case 0u: return Material.BaseColorTexture.Id;
		case 1u: return Material.NormalTexture.Id;
		case 2u: return Material.MetallicRoughnessTexture.Id;
		default: return Material.EmissiveTexture.Id;
	}
}

// The ids every material of Model claims (ExpectedTextureClaim; the GPU scene ensures each of a drawn model's materials), into Out.
void AddExpectedClaims (const graphics::SRenderModel& Model, std::unordered_set<uint64>& Out)
{
	for (const assets::TAssetHandle<graphics::SMaterial>& handle : Model.Materials)
	{
		if (const assets::TAssetPtr<graphics::SMaterial> material = handle.Resolve())
		{
			for (uint32 slot = 0u; slot < std::size(assets::MaterialTextureSlots); ++slot)
			{
				if (const assets::SAssetId64 id = ExpectedTextureClaim(*material, slot); id.IsValid())
				{
					Out.insert(id.Value);
				}
			}
		}
	}
}

/**
 * The textures the edit world's drawn models claim, as the renderer draws them (ExtractRenderScene: every entity
 * graphics::IsLegacyInstance accepts with the default options - a smoke never shows portal meshes, M9b decision 24 - then
 * the ECS world's mesh instances): those of the entity at Index into OutEntity, all the others' into OutOthers. A material
 * another drawn model also uses counts among the others' (its entry stays drawn).
 */
void CollectExpectedClaims (
	CWorldScene& World,
	int64 Index,
	std::unordered_set<uint64>& OutEntity,
	std::unordered_set<uint64>& OutOthers)
{
	const TArray<memory::TRefShared<CEntity>>& entities = World.GetEntities();
	for (uint32 i = 0u; i < entities.Count(); ++i)
	{
		const CEntity* entity = entities[i].GetRawIgnoringLifetime();
		if (entity != nullptr && graphics::IsLegacyInstance(*entity, graphics::SRenderExtractOptions {}))
		{
			AddExpectedClaims(*entity->RenderModel->Model, static_cast<int64>(i) == Index ? OutEntity : OutOthers);
		}
	}
	TArray<graphics::SMeshInstance> instances;
	graphics::ExtractMeshInstances(World.GetEcsWorld(), Vector3r::ZeroVector, instances);
	for (uint32 i = 0u; i < instances.Count(); ++i)
	{
		if (instances[i].Model != nullptr)
		{
			AddExpectedClaims(*instances[i].Model, OutOthers);
		}
	}
	for (const uint64 id : OutOthers)
	{
		OutEntity.erase(id);
	}
}


/**
 * What the texture steps keep between frames. File-scope, as SDataSmoke is: one smoke test runs in a process.
 *
 * Every run with a renderer, after the first idle (the asset manager idle two frames running, so the last Update saw every
 * claim settled): the GPU scene's claims check (CGpuScene::CheckTextureClaims, decision 10: "texture claims: <n> checked, 0
 * stale", n a count FRT.bat verify records per template), one published texture through the Loaded assets window's model (its
 * payload note's "GpuTextures: published; SRV ..." line), and - read-only runs only, in place - every published texture read
 * back from the GPU (CGpuTexturePool::ReadBackTight, decision 46): "texture contents: <mount path> <space> <BLAKE3-160 of its
 * mips' tight bytes>", which verify compares with Core-Test/Assets/Golden/TextureKernel-Demo.txt.
 *
 * With [Editor] SmokeTestEdits on a scratch copy, once every other awaited step is done (decisions 19, 12, 33): the texture
 * reload, the leak edits and the budget pressure, in that order, one state a frame.
 */
struct STextureSmoke
{
	enum class ECheck : uint8
	{
		AwaitIdle,
		ReadBack,
		Done
	};

	ECheck Check = ECheck::AwaitIdle;
	uint32 IdleFrames = 0u;
	uint64 Deadline = 0u;
	bool bContents = false;             // read back too (a read-only run)
	std::vector<STextureSlot> ToRead;   // the published textures, read back a few a frame
	size_t NextRead = 0u;
	uint32 ReadBack = 0u;
	uint32 ReadFailed = 0u;

	enum class EEdit : uint8
	{
		Idle, AwaitOthers,
		Reload,
		LeakEdit, LeakSettle, LeakTrim, LeakTrimmed,
		KeptUndrawn, KeptRestoring, KeptReused,
		BudgetUndrawn, BudgetEvicting, BudgetLruReleasing, BudgetRestoring, BudgetReloading, BudgetReadBack,
		Done,
	};

	EEdit Edit = EEdit::Idle;
	uint64 EditDeadline = 0u;
	uint64 EditFrame = 0u;   // the engine frame the step's change went out in
	// The reload (decision 19).
	assets::HAsset ReloadSlot;
	FString ReloadPath;
	uint32 ReloadVersion = 0u;
	DirectX::XMFLOAT4 ReloadMean = {};
	uint32 ReloadSrv = ~0u;
	uint32 ReloadWidth = 0u;
	uint32 ReloadHeight = 0u;
	assets::STexturePoolStats ReloadStats;
	// The leak edits (§16.2, decision 12).
	std::filesystem::path LeakFile;
	FString LeakText;          // the material document's bytes before the edits (it holds A)
	uint32 LeakEdit = 0u;      // edits made
	uint32 LeakVersion = 0u;   // the live material's Version before the edit
	uint64 LeakUpdates = 0u;   // the GPU scene's Update count when the reload was seen
	bool bLeakReloaded = false;
	uint32 LeakHandles = 0u;               // the manager's open requests before the edits
	assets::STexturePoolStats LeakStats;   // the pool before the edits
	uint64 LeakBudget = 0u;
	// The budget pressure (decision 33 (b)).
	memory::TRefShared<CEntity> BudgetKept;   // the destroyed entity, its Comp_RenderModel with it
	int64 BudgetIndex = -1;
	uint64 BudgetUpdates = 0u;   // the GPU scene's Update count when it was destroyed or brought back
	// Before the destroy, by decision 10's rule over what the scene draws (CollectExpectedClaims): the textures only its
	// materials claim (BudgetOnly, which decision 12 (b) must drop to the soft cache, every one) and the ones the other drawn
	// materials claim (BudgetDrawn, which must stay held).
	std::unordered_set<uint64> BudgetOnly;
	std::unordered_set<uint64> BudgetDrawn;
	std::vector<STextureSlot> BudgetEvicted;   // BudgetOnly's slots once they are Cached, which the lowered budget must evict
	uint64 BudgetBytes = 0u;
	uint64 BudgetResident = 0u;   // the pool's charge once the eviction is done
	uint64 BudgetDecoded = 0u;
	uint32 BudgetFailed = 0u;
	// M9a (decisions 2, 25, 33 (b) with models as assets; piece V9): the destroyed entity's model by its id and slot, its component
	// keeping no handle (a kept one would hold the model Ready), its mesh and that mesh's GPU state before the destroy, the
	// counters its return must leave as they were (no load, no Translate, no import; M9b decision 14 (a): no upload either) or
	// move by one (its buffers written again after the LRU released them, (b)), and the request that brings the model back by
	// its id. Recorded again at each of the step's two destroys.
	assets::SAssetId64 BudgetModelId;
	assets::HAsset BudgetModelSlot;
	assets::HAsset BudgetMeshSlot;
	uint32 BudgetModelPublic = 0u;               // the model slot's public refs before the destroy
	FString BudgetModelAfter;                    // its state and public refs once the component let it go
	assets::SGeometryPoolSlotState BudgetMesh;   // the mesh's pool state before the destroy (published, its bytes)
	assets::SGeometryPoolStats BudgetGeometry;   // the pool's figures before the destroy
	uint64 BudgetGeometryResident = 0u;          // the pool's published bytes once the undrawn model's use went (its buffers kept)
	uint64 BudgetTranslated = 0u;
	uint64 BudgetImports = 0u;
	uint32 BudgetModelVersion = 0u;   // the model's and the mesh's slots' ContentVersions before the destroy: the return must
	uint32 BudgetMeshVersion = 0u;    // leave both (no load into either slot)
	bool bBudgetModelHeld = false;    // a load set still holds the model once its entity let it go (Demo's World set)
	// The undrawn window (decision 25's 600 Updates): the pool's BLAS figures once nothing could still be compacting (BudgetBlasFrom
	// Updates after the destroy), which must hold through the window's last Update and drop by the model's BLAS after it.
	bool bBudgetBlasBase = false;
	uint64 BudgetBlasBytes = 0u;
	uint32 BudgetBlasBuilt = 0u;
	uint32 BudgetBlasCompacted = 0u;
	uint64 BudgetHeldUpdates = 0u;   // the last Update count after the destroy at which the mesh and BLAS were seen held
	// M9b decision 14: the kept mesh's kept tick, the pool's figures before the geometry budget was lowered (one byte below its
	// charge), that budget, the published bytes once the LRU released the kept buffers, and the Update count when the mesh was
	// seen written again (its readback waits for that frame to run).
	uint64 BudgetKeptTick = 0u;
	assets::SGeometryPoolStats BudgetLruBefore;
	uint64 BudgetGeometryBytes = 0u;
	assets::SGeometryPoolStats BudgetLruAfter;
	uint64 BudgetReloadedUpdates = 0u;
	assets::CStreamableHandle BudgetRequest;
	bool bWatching = false;   // the steps turned the copy's file watcher on (off again at Done)
};


STextureSmoke& GetTextureSmoke ()
{
	static STextureSmoke state;
	return state;
}

// The live slots of the manager, as the Loaded assets window counts them.
uint32 CountLiveSlots (CEngine& Engine)
{
	ui::CLoadedAssetsModel model;
	model.Refresh(Engine.GetAssets().GetStreamableManager());
	return model.GetLiveCount();
}

// The live slots of data assets, input maps and actions among them, and tables: what a game loads for itself, and no copy of a
// world ever makes.
uint32 CountLiveDataSlots (CEngine& Engine)
{
	ui::CLoadedAssetsModel model;
	model.Refresh(Engine.GetAssets().GetStreamableManager());
	uint32 count = 0u;
	for (uint32 i = 0u; i < model.GetRowCount(); ++i)
	{
		const std::optional<assets::EAssetTypeIndex> type =
			assets::CAssetTypeRegistry::Get().FindExact(model.DescribeRow(i).AssetType);
		count += type.has_value() && (assets::IsDataAssetKind(*type) || *type == assets::EAssetTypeIndex::DataTable)
			? 1u
			: 0u;
	}
	return count;
}


/**
 * What the play step keeps (M9a decision 45; piece V9): a world clone shares handles. The live slots at the edit world's first
 * idle (the texture checks' first idle) and just before the first Play, how many of the latter are data, and the edit world's
 * model handles there - its legacy entities' (by index and name) and its ECS world's (the extraction's view, sorted) - and
 * each model slot's public refs; the play step compares the play world after its first rendered frame with them.
 */
struct SPlaySmoke
{
	bool bIdleSeen = false;
	uint32 IdleSlots = 0u;
	uint64 IdleFrame = 0u;
	bool bArmed = false;   // the edit world was read before the first Play
	uint64 PlayFrame = 0u;
	uint64 PlayUpdates = 0u;   // the GPU scene's Update count then (the play world's first frame is the second after)
	uint32 PlaySlots = 0u;
	uint32 PlayDataSlots = 0u;   // of them, the data assets and tables
	std::vector<std::pair<FString, assets::HAsset>> Legacy;
	std::vector<assets::HAsset> Ecs;
	std::vector<std::pair<assets::HAsset, uint32>> PublicRefs;
};


SPlaySmoke& GetPlaySmoke ()
{
	static SPlaySmoke state;
	return state;
}


/**
 * What a module reload's check keeps (M9a decision 44; piece V9): armed by the step that makes the game module look rebuilt,
 * with the asset stage's figures then (what the editor's reload block reads as its own Before a frame later); the reload seen
 * (the editor's reload count rose) with the GPU scene's Update count at that frame, which the rebuilt world's rendered frames
 * are counted from - as the stage counts them for its "[module] reload:" line, which it prints once the rebuilt world's fourth
 * frame is done.
 */
struct SReloadSmoke
{
	bool bArmed = false;
	bool bReloaded = false;
	bool bBuildsAllowed = false;   // an unsaved edit rides the reload (V19's): its document builds again in memory
	uint32 Reloads = 0u;           // the editor's reload count when armed
	SAssetStageFigures Before;
	uint64 BaseUpdates = 0u;
	uint64 Deadline = 0u;   // platform::ReadTimestamp ticks
};


SReloadSmoke& GetReloadSmoke ()
{
	static SReloadSmoke state;
	return state;
}

// World's model handles: its legacy entities' Comp_RenderModel (name, slot) in entity order, and its ECS world's, sorted.
void CollectModelHandles (
	CWorldScene& World,
	std::vector<std::pair<FString, assets::HAsset>>& OutLegacy,
	std::vector<assets::HAsset>& OutEcs)
{
	OutLegacy.clear();
	OutEcs.clear();
	for (const memory::TRefShared<CEntity>& entity : World.GetEntities())
	{
		if (entity && entity->RenderModel && entity->RenderModel->Model)
		{
			OutLegacy.emplace_back(entity->Name, entity->RenderModel->Model.GetSlot());
		}
	}
	for (auto [id, transform, source] :
		World.GetEcsWorld().View<const Comp_WorldTransform, const graphics::Comp_RenderModel>())
	{
		(void)id;
		(void)transform;
		if (source.Model)
		{
			OutEcs.push_back(source.Model.GetSlot());
		}
	}
	std::sort(OutEcs.begin(), OutEcs.end());
}

// The texture claims, the Loaded assets window's view of one published texture and (read-only runs) the readback, once the
// manager is idle; one call a frame until done (STextureSmoke).
void UpdateTextureChecks (
	CEngine& Engine,
	TFunctionRef<void(bool, FStringView)> Check,
	TFunctionRef<void(FStringView)> Log)
{
	using ECheck = STextureSmoke::ECheck;
	STextureSmoke& state = GetTextureSmoke();
	if (state.Check == ECheck::Done)
	{
		return;
	}
	graphics::CGpuScene& scene = Engine.GetRenderer()->GetScene();
	graphics::CGpuTexturePool& pool = GetTexturePool(Engine);
	if (state.Deadline == 0u)
	{
		state.Deadline = platform::MakeDeadline(TextureIdleTimeoutSeconds);
		const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
		state.bContents = registry == nullptr || !registry->IsWriter();
	}
	if (state.Check == ECheck::AwaitIdle)
	{
		// Idle at this frame's Pump and at the last one: the last Update drew with every claim's request settled (a request
		// decision 8's budget holds keeps the manager busy), so CheckTextureClaims is exact between frames.
		state.IdleFrames = scene.IsStreamingIdle() && scene.GetUpdateCount() > 0u ? state.IdleFrames + 1u : 0u;
		if (state.IdleFrames < 2u)
		{
			if (platform::ReadTimestamp() >= state.Deadline)
			{
				Check(
					false,
					FString::Format(
						"the asset manager is idle for the texture checks within {} s", TextureIdleTimeoutSeconds));
				state.Check = ECheck::Done;
			}
			return;
		}
		const graphics::CGpuScene::STextureClaimsCheck claims = scene.CheckTextureClaims();
		Check(
			claims.Stale == 0u,
			FString::Format(
				"texture claims: {} checked, {} stale{}{}", claims.Checked, claims.Stale,
				claims.Stale != 0u ? "; first: " : "", claims.FirstStale));
		// M9a decision 45: the edit world's first idle, against which the play step counts the play world's slots.
		SPlaySmoke& play = GetPlaySmoke();
		if (!play.bIdleSeen)
		{
			play.bIdleSeen = true;
			play.IdleSlots = CountLiveSlots(Engine);
			play.IdleFrame = Engine.GetFrameIndex();
		}
		// The Loaded assets window's texture view (V8's panel part) over a real pool: the first published texture's note.
		std::vector<STextureSlot> published;
		for (const STextureSlot& slot : ListTextureSlots(Engine))
		{
			if (IsResidentState(slot.State) && pool.GetSlotState(slot.Slot).bPublished)
			{
				published.push_back(slot);
			}
		}
		if (!published.empty())
		{
			ui::CLoadedAssetsModel model;
			assets::CStreamableManager& manager = Engine.GetAssets().GetStreamableManager();
			model.Refresh(manager);
			model.Select(published.front().Slot);
			model.Refresh(manager);
			const FStringView note = model.GetPayloadNote();
			const uint32 newline = note.Find('\n');
			const FStringView poolLine =
				newline != FStringView::NotFound ? note.RightChop(newline + 1u) : FStringView();
			Check(
				note.StartsWith("frt.Texture: ") && poolLine.StartsWith("GpuTextures: published; SRV "),
				FString::Format(
					"the Loaded assets window shows {} as the pool has it: {}", published.front().Name,
					newline != FStringView::NotFound ? poolLine : note));
		}
		if (!state.bContents)
		{
			state.Check = ECheck::Done;
			return;
		}
		state.ToRead = std::move(published);
		state.Check = ECheck::ReadBack;
		return;
	}
	// Between frames (no frame list open), a few a frame: each readback has its own list on the direct queue and keeps its
	// staging texture until this frame's fence (CGpuTexturePool::ReadBackTight).
	for (uint32 i = 0u; i < ReadBacksPerFrame && state.NextRead < state.ToRead.size(); ++i)
	{
		const STextureSlot& slot = state.ToRead[state.NextRead++];
		std::vector<uint8> bytes;
		const auto* texture = static_cast<const graphics::STexture*>(assets::detail::GetPayload(slot.Slot));
		if (texture == nullptr || !pool.ReadBackTight(slot.Slot, bytes))
		{
			++state.ReadFailed;
			Log(FString::Format("  FAIL  texture contents: {} could not be read back", slot.Name));
			continue;
		}
		// The golden names the file: a variant sub-asset's "#variant:<Space>" label goes, its space follows.
		const uint32 label = slot.Name.View().Find('#');
		FString line = FString::Format(
			"texture contents: {} {} ",
			label != FStringView::NotFound ? slot.Name.View().Left(label) : slot.Name.View(),
			assets::GetTextureColorSpaceName(texture->ColorSpace));
		hash::CContentHasher hasher;
		hasher.Update(std::span<const uint8>(bytes));
		hasher.Finalize().AppendText(line);
		Log(line);
		++state.ReadBack;
	}
	if (state.NextRead < state.ToRead.size())
	{
		return;
	}
	Check(
		state.ReadFailed == 0u && state.ReadBack == state.ToRead.size(),
		FString::Format(
			"texture contents: {} of {} published texture(s) "
			"read back from the GPU",
			state.ReadBack, state.ToRead.size()));
	state.ToRead.clear();
	state.Check = ECheck::Done;
}

bool AreTextureChecksPending ()
{
	return GetTextureSmoke().Check != STextureSmoke::ECheck::Done;
}


/**
 * What the mesh contents step keeps between frames (M9a decision 47; piece R9b). File-scope, as STextureSmoke is.
 *
 * Read-only runs only, in place, once the texture checks are done (they waited for the first idle and read their textures
 * back between frames): every mesh the GpuGeometry pool published is read back from the GPU (CGpuGeometryPool::ReadBack, its
 * three streams' logical bytes), two meshes a frame, and printed as "mesh contents: <model mount path> vb <h> ib <h> rt <h>
 * sec <h> stats <h>" - vb, ib and rt over the read-back bytes, sec and stats over the live payload's sections and bounds, all
 * through assets::FormatMeshContentsLine, so the runtime decode is checked too - which verify (V9) compares with
 * Core-Test/Assets/Golden/MeshKernel-Demo.txt. A transient mesh (FromMesh's; its slot names no generator call) prints
 * "transient" in the path's place, and verify matches it with the golden's "transient <call> ..." lines by its hashes. A mesh
 * admitted but never drawn (the hidden portal quad) has nothing published and no line.
 */
struct SMeshSmoke
{
	struct SSlot
	{
		assets::HAsset Slot;
		FString Name;
	};


	enum class ECheck : uint8
	{
		AwaitTextures,
		ReadBack,
		Done
	};

	ECheck Check = ECheck::AwaitTextures;
	bool bContents = false;
	std::vector<SSlot> ToRead;
	size_t NextRead = 0u;
	uint32 Cooked = 0u;
	uint32 ReadBack = 0u;
	uint32 ReadFailed = 0u;
	// The drawn models at the first idle: the GPU scene's model entries, one per drawn model slot (each with a mesh on both
	// templates; nothing is undrawn yet), printed beside the counts. M9b's deduplication (C2, decision 22) gives two of them one
	// mesh (Demo's Sphere and Light 1), and shared BLAS records (C4, decision 15) give them one BLAS, so the BLAS count follows
	// the distinct records - on the templates the used meshes, one opacity each - and not these.
	uint32 DrawnModels = 0u;
};


SMeshSmoke& GetMeshSmoke ()
{
	static SMeshSmoke state;
	return state;
}

bool AreMeshChecksPending ()
{
	return GetMeshSmoke().Check != SMeshSmoke::ECheck::Done;
}

void UpdateMeshChecks (
	CEngine& Engine,
	TFunctionRef<void(bool, FStringView)> Check,
	TFunctionRef<void(FStringView)> Log)
{
	using ECheck = SMeshSmoke::ECheck;
	SMeshSmoke& state = GetMeshSmoke();
	if (state.Check == ECheck::Done || AreTextureChecksPending())
	{
		return;
	}
	graphics::CGpuGeometryPool& pool = Engine.GetRenderer()->GetScene().GetGeometry();
	if (state.Check == ECheck::AwaitTextures)
	{
		const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
		state.bContents = registry == nullptr || !registry->IsWriter();
		// The texture checks already report a failure if the first idle times out.
		if (GetTextureSmoke().IdleFrames < 2u)
		{
			state.Check = ECheck::Done;
			return;
		}
		// Every run, once the world's first loads settled (V9; decisions 24, 25, 30): every mesh the world draws used, published
		// and written into today's three buffers, once per distinct mesh (M9b decision 19: identical FromMesh meshes share one
		// slot, Demo's Sphere and Light 1), and one BLAS per distinct record (M9b decision 15: the models over one mesh with
		// equal opacity share it - Sphere and Light 1 again - and every mesh of the templates is drawn with one opacity, so the
		// records are the used meshes) - what verify holds to the template's counts; the hidden portal quad, admitted and
		// never drawn, has none. SMeshSmoke::DrawnModels is printed beside them.
		const assets::SGeometryPoolStats stats = pool.GetStats();
		state.DrawnModels = Engine.GetRenderer()->GetScene().GetStats().Models;
		Check(
			stats.BuffersCreated == BuffersPerMesh * stats.Used && stats.Published == stats.Used
				&& stats.BlasBuilt == stats.Used && stats.Failed == 0u && stats.PendingCount == 0u,
			FString::Format(
				"geometry at the first idle: used {} (cooked {}, transient {}), {} buffers, "
				"published {}, blas built {} (cooked {}); compacted {}, failed {}, pending {}, {:.1f} MiB uploaded, {} heap(s) ({:.1f} MiB placed); drawn "
				"models {}",
				stats.Used, stats.UsedCooked, stats.UsedTransient, stats.BuffersCreated, stats.Published,
				stats.BlasBuilt, stats.BlasBuiltCooked, stats.Compacted, stats.Failed, stats.PendingCount,
				static_cast<double>(stats.UploadedBytes) / MiB, stats.Heaps,
				static_cast<double>(stats.PlacedBytes) / MiB, state.DrawnModels));
		if (!state.bContents)
		{
			state.Check = ECheck::Done;
			return;
		}
		// The Loaded assets window lists admitted meshes too. Only the slots the pool published have streams to read.
		ui::CLoadedAssetsModel model;
		model.Refresh(Engine.GetAssets().GetStreamableManager());
		for (uint32 i = 0u; i < model.GetRowCount(); ++i)
		{
			const ui::SLoadedAssetRow row = model.DescribeRow(i);
			if (!row.Slot.IsValid() || row.bReload || row.AssetType != "frt.Mesh"
				|| !pool.GetSlotState(row.Slot).bPublished)
			{
				continue;
			}
			const FStringView name = row.Name.View();
			if (name.StartsWith("/"))
			{
				const uint32 label = name.Find('#');
				state.ToRead.push_back({ row.Slot, FString(label != FStringView::NotFound ? name.Left(label) : name) });
				++state.Cooked;
			}
			else
			{
				// The slot cannot tell us the generator call. V9 matches MeshKernel-Demo.txt's "transient <call> ..."
				// lines by hashes.
				state.ToRead.push_back({ row.Slot, FString("transient") });
			}
		}
		// Mount paths sort before "transient"; the stable sort keeps transients in listing order.
		std::stable_sort(
			state.ToRead.begin(), state.ToRead.end(),
			[] (const SMeshSmoke::SSlot& A, const SMeshSmoke::SSlot& B) { return A.Name.View() < B.Name.View(); });
		state.Check = ECheck::ReadBack;
		return;
	}
	// Each mesh needs up to three readbacks. Between frames, read at most two meshes per call.
	constexpr uint32 MeshesPerFrame = 2u;
	for (uint32 i = 0u; i < MeshesPerFrame && state.NextRead < state.ToRead.size(); ++i)
	{
		const SMeshSmoke::SSlot& slot = state.ToRead[state.NextRead++];
		const auto* mesh = static_cast<const graphics::SMesh*>(assets::detail::GetPayload(slot.Slot));
		std::vector<uint8> vertices;
		std::vector<uint8> indices;
		std::vector<uint8> rtVertices;
		if (mesh == nullptr || !pool.ReadBack(slot.Slot, graphics::EGeometryStream::Vertices, vertices)
			|| !pool.ReadBack(slot.Slot, graphics::EGeometryStream::Indices, indices)
			|| !pool.ReadBack(slot.Slot, graphics::EGeometryStream::RtVertices, rtVertices))
		{
			++state.ReadFailed;
			Log(FString::Format("  FAIL  mesh contents: {} could not be read back", slot.Name));
			continue;
		}
		const assets::SMeshContents contents {
			vertices, indices, rtVertices, mesh->Sections.AsSpan(), mesh->BoundsMin, mesh->BoundsMax
		};
		Log(FString::Format("mesh contents: {} {}", slot.Name, assets::FormatMeshContentsLine(contents)));
		++state.ReadBack;
	}
	if (state.NextRead < state.ToRead.size())
	{
		return;
	}
	Check(
		state.ReadFailed == 0u && state.ReadBack == state.ToRead.size(),
		FString::Format(
			"mesh contents: {} of {} published mesh(es) "
			"read back from the GPU ({} cooked, {} transient)",
			state.ReadBack, state.ToRead.size(), state.Cooked, state.ToRead.size() - state.Cooked));
	state.ToRead.clear();
	state.Check = ECheck::Done;
}

// Which of DemoReloadSources to write over the reloaded texture: the first whose bytes differ from the file's (an earlier run
// of the same copy wrote the first already). Empty Out when none can be read.
std::filesystem::path PickReloadSource (CEngine& Engine, const std::vector<uint8>& Current, std::vector<uint8>& Out)
{
	const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	for (const assets::SAssetRefConst& source : DemoReloadSources)
	{
		const std::optional<assets::SRecordId> record = registry->Live().Find(assets::GetIdOf(source));
		assets::SAssetData data;
		if (!record.has_value() || !registry->Live().GetRecord(*record, data))
		{
			continue;
		}
		const std::optional<std::filesystem::path> file = registry->GetMounts().FromMountPath(data.MountPath);
		std::optional<std::vector<uint8>> bytes =
			file.has_value() ? platform::ReadFileBytesUncached(*file) : std::nullopt;
		if (bytes.has_value() && *bytes != Current)
		{
			Out = std::move(*bytes);
			return *file;
		}
	}
	Out.clear();
	return {};
}

// The disk file of a record of Ref's GUID, and its mount path; nullopt without one.
std::optional<std::filesystem::path> FindAssetFile (
	CEngine& Engine,
	const assets::SAssetRefConst& Ref,
	FString& OutMountPath)
{
	const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	const std::optional<assets::SRecordId> record =
		registry != nullptr ? registry->Live().Find(assets::GetIdOf(Ref)) : std::nullopt;
	assets::SAssetData data;
	if (!record.has_value() || !registry->Live().GetRecord(*record, data))
	{
		return std::nullopt;
	}
	OutMountPath = data.MountPath;
	return registry->GetMounts().FromMountPath(data.MountPath);
}

/**
 * The scratch copy's texture edits, one state a frame (STextureSmoke): 1. the reload (decision 19): the texture a drawn
 * material uses overwritten with another committed image of its size through the copy's asset writer, polled until the pool
 * published the new version for that slot ("texture reloaded: <path> version <a> -> <b>, after <n> frames"); 2. the leak
 * edits (§16.2, decision 12): a drawn material document's albedo switched between textures A and B LeakEdits times, ending
 * on A, each reloaded and settled; then no stale claim, every texture slot's public refs those of its claims' requests, the
 * manager's open requests as before, B freed by the manager's eviction walk and the pool's residency as before ("texture
 * leak: ..."); 3. the budget pressure (decision 33 (b); M9b decision 14), BudgetEntity destroyed through the edit world (kept)
 * twice: (a) its model undrawn for UndrawnReleaseUpdates Updates releases its BLAS and its mesh's GPU use, and the mesh's
 * buffers stay published and charged (kept); brought back, they are re-used with no upload, its BLAS built again ("geometry
 * kept: ..."); (b) destroyed again, its materials undrawn for UndrawnReleaseUpdates Updates, so the textures only they claimed
 * drop to the soft cache - exactly those, as decision 10's rule over what the scene drew gives them before the destroy
 * (CollectExpectedClaims), while every texture a drawn material claims stays held; the texture pool's budget lowered below
 * its charge by exactly those textures' bytes, so the manager's eviction walk, which stops as soon as the pool is within its
 * budget, must evict every one of them whatever decision 8's order puts last, and nothing else; then, its mesh the one kept
 * (the step's premise), the geometry pool's budget one byte below its charge, so the next Pump's LRU releases exactly its
 * buffers; the budgets restored and the entity brought back, its textures load again from the DDC ("texture budget: ...")
 * and its mesh is written again from its CPU blocks and read back ("geometry budget: ..."). A step not done within
 * TextureStepTimeoutSeconds fails and ends the sequence.
 */
void UpdateTextureEdits (
	CEditor& Editor,
	CEngine& Engine,
	bool bOthersPending,
	TFunctionRef<void(bool, FStringView)> Check,
	TFunctionRef<void(FStringView)> Log,
	TFunctionRef<void(const std::filesystem::path&, FStringView)> Flush,
	TFunctionRef<void(bool)> Watch)
{
	using EEdit = STextureSmoke::EEdit;
	STextureSmoke& state = GetTextureSmoke();
	if (state.Edit == EEdit::Idle || state.Edit == EEdit::Done)
	{
		if (state.bWatching)
		{
			// The copy's watcher goes off again with the last step, as the other file edits leave it.
			state.bWatching = false;
			Watch(false);
		}
		return;
	}
	graphics::CGpuScene& scene = Engine.GetRenderer()->GetScene();
	graphics::CGpuTexturePool& pool = GetTexturePool(Engine);
	graphics::CGpuGeometryPool& geometry = scene.GetGeometry();
	assets::CStreamableManager& manager = Engine.GetAssets().GetStreamableManager();
	const bool bLate = platform::ReadTimestamp() >= state.EditDeadline;
	const uint64 frames = Engine.GetFrameIndex() - state.EditFrame;
	const auto next = [&] (EEdit Edit)
	{
		state.Edit = Edit;
		state.EditDeadline = platform::MakeDeadline(TextureStepTimeoutSeconds);
		state.EditFrame = Engine.GetFrameIndex();
	};
	const auto fail = [&] (FStringView What)
	{
		Check(false, What);
		pool.SetBudgetBytesForTest(0u);
		geometry.SetBudgetBytesForTest(0u);
		// The destroyed entity goes back where it was (its component holds engine memory, which must not outlive the engine in
		// this file-scope state), with its model handle again when the step had let it go (M9a), and the request that was
		// bringing the model back is dropped (a handle of this file-scope state must not outlive the manager either).
		if (state.BudgetKept)
		{
			if (state.BudgetKept->RenderModel && !state.BudgetKept->RenderModel->Model && state.BudgetModelId.IsValid())
			{
				state.BudgetKept->RenderModel->Model = assets::TAssetPtr<graphics::SRenderModel>::FromSlot(
					assets::detail::FindResident(state.BudgetModelId));
			}
			Editor.GetEditWorld().GetEntities().Insert(std::move(state.BudgetKept), state.BudgetIndex);
		}
		state.BudgetRequest.Release();
		state.BudgetEvicted.clear();
		state.Edit = EEdit::Done;
	};
	const auto translated = [&Engine] () -> uint64
	{
		const assets::CBuildService* const service =
			Engine.GetAssetStage() != nullptr ? Engine.GetAssetStage()->GetBuildService() : nullptr;
		return service != nullptr ? service->GetCounters().Translated : 0u;
	};
	// Decision 14's destroy (the step destroys the entity twice): BudgetEntity found in the edit world - a project without one
	// skips the step and ends it (false) - its model's id and slot, its mesh and that mesh's GPU state and the pool's figures
	// recorded, then the entity removed from the edit world and kept for the undo, its component holding no handle (a kept one
	// would hold the model Ready: only what else holds it, the world's load set its BuildWorld preloads it into, keeps the slot).
	// bTextures (the second destroy, whose textures the lowered texture budget evicts): first, by decision 10's rule over what the
	// scene draws (CollectExpectedClaims), the textures only its materials claim and those the others claim, worked out from what
	// the scene draws, not from what the pool holds afterwards - a release of only some of the entity's claims, or of a drawn
	// material's, then fails the step; the rule must account for every texture the pool holds now (none is cached), or the
	// expectation itself is wrong and the step ends.
	const auto destroyBudgetEntity = [&] (bool bTextures) -> bool
	{
		TArray<memory::TRefShared<CEntity>>& entities = Editor.GetEditWorld().GetEntities();
		state.BudgetIndex = -1;
		for (uint32 i = 0u; i < entities.Count(); ++i)
		{
			if (entities[i]->Name == BudgetEntity && entities[i]->RenderModel)
			{
				state.BudgetIndex = static_cast<int64>(i);
				break;
			}
		}
		if (state.BudgetIndex < 0)
		{
			Log(FString::Format("  skip  texture budget: this project has no {} entity", BudgetEntity));
			state.Edit = EEdit::Done;
			return false;
		}
		const FStringView what = bTextures ? FStringView("geometry budget") : FStringView("geometry kept");
		if (bTextures)
		{
			state.BudgetOnly.clear();
			state.BudgetDrawn.clear();
			CollectExpectedClaims(Editor.GetEditWorld(), state.BudgetIndex, state.BudgetOnly, state.BudgetDrawn);
			uint32 heldBefore = 0u;
			FString unexpected;
			for (const STextureSlot& slot : ListTextureSlots(Engine))
			{
				const bool bClaimed =
					state.BudgetOnly.contains(slot.Id.Value) || state.BudgetDrawn.contains(slot.Id.Value);
				heldBefore += slot.State == assets::EAssetState::Ready && bClaimed ? 1u : 0u;
				if (unexpected.IsEmpty() && IsResidentState(slot.State)
					&& (slot.State != assets::EAssetState::Ready || !bClaimed))
				{
					unexpected = FString::Format(
						"; first apart: {} ({}, {})", slot.Name,
						slot.State == assets::EAssetState::Ready ? "Ready" : "Cached",
						bClaimed ? "claimed" : "claimed by no drawn material");
				}
			}
			const size_t claimedBefore = state.BudgetOnly.size() + state.BudgetDrawn.size();
			Check(
				!state.BudgetOnly.empty() && heldBefore == claimedBefore && unexpected.IsEmpty(),
				FString::Format(
					"texture budget: by decision 10's "
					"rule {} texture(s) only {}'s materials claim and {} the other drawn materials claim, {} of those {} held by the pool and nothing else "
					"resident{}",
					state.BudgetOnly.size(), BudgetEntity, state.BudgetDrawn.size(), heldBefore, claimedBefore,
					unexpected));
			if (state.BudgetOnly.empty() || heldBefore != claimedBefore || !unexpected.IsEmpty())
			{
				state.Edit = EEdit::Done;
				return false;
			}
		}
		state.BudgetKept = entities[state.BudgetIndex];
		// M9a (decisions 2, 25; piece V9): models are assets. The model's id and slot, its mesh and that mesh's GPU state.
		const assets::TAssetPtr<graphics::SRenderModel>& model = state.BudgetKept->RenderModel->Model;   // no copy: no ref of its own
		state.BudgetModelId = model.GetId();
		state.BudgetModelSlot = model.GetSlot();
		state.BudgetMeshSlot = model.IsReady() ? model->Mesh.Handle : assets::HAsset {};
		state.BudgetModelPublic = DescribeAsset(Engine, state.BudgetModelId).PublicRefs;
		state.BudgetMesh = geometry.GetSlotState(state.BudgetMeshSlot);
		state.BudgetGeometry = geometry.GetStats();
		state.BudgetTranslated = translated();
		state.BudgetImports = assets::GetModelImportsCount();
		state.BudgetModelVersion = assets::detail::GetContentVersion(state.BudgetModelSlot);
		state.BudgetMeshVersion = assets::detail::GetContentVersion(state.BudgetMeshSlot);
		state.bBudgetBlasBase = false;
		state.BudgetHeldUpdates = 0u;
		Check(
			state.BudgetModelSlot.IsValid() && state.BudgetMesh.bPublished && state.BudgetMesh.Bytes > 0u
				&& state.BudgetMesh.Uses == 1u && !state.BudgetMesh.bKept,
			FString::Format(
				"{}: {}'s model (slot {}) draws its mesh (slot {}) from published buffers, {:.1f} MiB charged, {} "
				"GPU use(s)",
				what, BudgetEntity, state.BudgetModelSlot.Index, state.BudgetMeshSlot.Index,
				state.BudgetMesh.Bytes / MiB, state.BudgetMesh.Uses));
		entities.RemoveAt(state.BudgetIndex);
		state.BudgetKept->RenderModel->Model.Reset();
		state.BudgetUpdates = scene.GetUpdateCount();
		Log(FString::Format(
			"  {}: {} destroyed through the edit world (kept with a Comp_RenderModel that holds no handle; model {:016x} slot {} "
			"recorded); waiting {} Updates",
			what, BudgetEntity, state.BudgetModelId.Value, state.BudgetModelSlot.Index, UndrawnReleaseUpdates));
		return true;
	};
	// Decision 25 (piece V9's refix): through the window's last Update (UndrawnReleaseUpdates - 1 after the destroy: the model was
	// last drawn in the Update the destroy followed, and the rule releases in the 601st Update after it) the undrawn model keeps
	// its mesh's GPU use and its BLAS - nothing released early - and nothing builds or compacts a BLAS meanwhile; checked every
	// frame of the window, its figures taken once a compaction requested before the destroy has run. False once it failed.
	const auto holdUndrawn = [&] (FStringView What) -> bool
	{
		const uint64 updates = scene.GetUpdateCount() - state.BudgetUpdates;
		const assets::SGeometryPoolStats stats = geometry.GetStats();
		if (!state.bBudgetBlasBase && updates >= BudgetBlasFrom && updates < UndrawnReleaseUpdates)
		{
			state.bBudgetBlasBase = true;
			state.BudgetBlasBytes = stats.BlasBytes;
			state.BudgetBlasBuilt = stats.BlasBuilt;
			state.BudgetBlasCompacted = stats.Compacted;
		}
		if (state.bBudgetBlasBase && updates < UndrawnReleaseUpdates)
		{
			const assets::SGeometryPoolSlotState mesh = geometry.GetSlotState(state.BudgetMeshSlot);
			if (!mesh.bPublished || mesh.Uses != 1u || stats.BlasBytes != state.BudgetBlasBytes
				|| stats.BlasBuilt != state.BudgetBlasBuilt || stats.Compacted != state.BudgetBlasCompacted)
			{
				fail(FString::Format(
					"{}: {} Updates without {} (fewer than {}): its mesh {} with {} GPU use(s), the pool's BLASes {} -> {} bytes, built {} -> "
					"{}, compacted {} -> {}: released or rebuilt before the 600-Update rule",
					What, updates, BudgetEntity, UndrawnReleaseUpdates, mesh.bPublished ? "published" : "not published",
					mesh.Uses, state.BudgetBlasBytes, stats.BlasBytes, state.BudgetBlasBuilt, stats.BlasBuilt,
					state.BudgetBlasCompacted, stats.Compacted));
				return false;
			}
			state.BudgetHeldUpdates = updates;
		}
		return true;
	};

	switch (state.Edit)
	{
		case EEdit::AwaitOthers:
		{
			// After the material reload, the inspector's material edit and the meta creation: nothing else writes the copy then.
			// The last of them turned the copy's file watcher off: these edits reload through it too.
			if (bOthersPending || !scene.IsStreamingIdle())
			{
				if (bLate)
				{
					fail("the texture edits start once the other file edits are done and the asset manager is idle");
				}
				return;
			}
			if (!state.bWatching)
			{
				state.bWatching = true;
				Watch(true);
			}
			FString path;
			const std::optional<std::filesystem::path> file = FindAssetFile(Engine, DemoReloadedTexture, path);
			const assets::HAsset slot = assets::detail::FindResident(assets::GetIdOf(DemoReloadedTexture));
			const auto* texture = static_cast<const graphics::STexture*>(assets::detail::GetPayload(slot));
			const std::optional<std::vector<uint8>> current =
				file.has_value() ? platform::ReadFileBytesUncached(*file) : std::nullopt;
			if (!file.has_value() || !slot.IsValid() || texture == nullptr)
			{
				Log("  skip  texture edits: this project has no resident Cube_BaseColor.png (Demo's) to reload");
				state.Edit = EEdit::Done;
				return;
			}
			std::vector<uint8> bytes;
			const std::filesystem::path source =
				current.has_value() ? PickReloadSource(Engine, *current, bytes) : std::filesystem::path();
			Check(
				pool.GetSlotState(slot).bPublished && !bytes.empty(),
				FString::Format(
					"texture reload: {} is published and {} has other bytes "
					"for it",
					path, source.empty() ? FString("no committed image") : FString::FromPath(source.filename())));
			if (bytes.empty() || !pool.GetSlotState(slot).bPublished)
			{
				state.Edit = EEdit::Done;
				return;
			}
			state.ReloadSlot = slot;
			state.ReloadPath = path;
			state.ReloadVersion = assets::detail::GetContentVersion(slot);
			state.ReloadMean = pool.GetAverageColor(slot);
			state.ReloadSrv = pool.GetSlotState(slot).Srv;
			state.ReloadWidth = texture->Width;
			state.ReloadHeight = texture->Height;
			state.ReloadStats = pool.GetStats();
			const FString why = WriteThroughAssetWriter(Engine, *file, *current, bytes, "smoke-reload-texture");
			Check(
				why.IsEmpty(),
				FString::Format(
					"{} overwritten with {}'s bytes through the copy's asset writer{}{}", path,
					FString::FromPath(source.filename()), why.IsEmpty() ? "" : ": ", why));
			if (!why.IsEmpty())
			{
				state.Edit = EEdit::Done;
				return;
			}
			Flush(file->parent_path(), "the texture's change");
			next(EEdit::Reload);
			return;
		}
		case EEdit::Reload:
		{
			// The shadow swaps into the owner slot (its ContentVersion rises), and the pool keeps the old texture published until
			// the new one is (decision 19): polled until both happened.
			const assets::HAsset slot = assets::detail::FindResident(assets::GetIdOf(DemoReloadedTexture));
			const uint32 version = assets::detail::GetContentVersion(slot);
			const assets::STexturePoolStats stats = pool.GetStats();
			const assets::STexturePoolSlotState slotState = pool.GetSlotState(slot);
			const bool bDone = slot == state.ReloadSlot && version > state.ReloadVersion
				&& stats.Replaced > state.ReloadStats.Replaced && slotState.bPublished && !slotState.bQueued
				&& !slotState.bWritten;
			if (!bDone)
			{
				if (bLate)
				{
					fail(FString::Format(
						"texture reloaded: {} within {} s (version {} -> {}, replaced {} -> {}, the same slot: {})",
						state.ReloadPath, TextureStepTimeoutSeconds, state.ReloadVersion, version,
						state.ReloadStats.Replaced, stats.Replaced, slot == state.ReloadSlot));
				}
				return;
			}
			const DirectX::XMFLOAT4 mean = pool.GetAverageColor(slot);
			const auto* texture = static_cast<const graphics::STexture*>(assets::detail::GetPayload(slot));
			const bool bMeanMoved = mean.x != state.ReloadMean.x || mean.y != state.ReloadMean.y
				|| mean.z != state.ReloadMean.z || mean.w != state.ReloadMean.w;
			const bool bSameSize =
				texture != nullptr && texture->Width == state.ReloadWidth && texture->Height == state.ReloadHeight;
			// The old resource went (released after its fence: CGpuTexturePool's PublishJob, decision 19): one replacement, a new
			// SRV, and the published textures' count and bytes as before (the same size).
			const bool bResidentSame = stats.ResidentCount == state.ReloadStats.ResidentCount
				&& stats.ResidentBytes == state.ReloadStats.ResidentBytes;
			Check(
				bMeanMoved && bSameSize && bResidentSame && stats.Replaced == state.ReloadStats.Replaced + 1u
					&& slotState.Srv != state.ReloadSrv && stats.Failed == state.ReloadStats.Failed,
				FString::Format(
					"texture reloaded: {} version {} -> {}, after {} frames; mean colour ({:.3f}, {:.3f}, {:.3f}) -> ({:.3f}, {:.3f}, "
					"{:.3f}), {}x{}, resident {} ({:.1f} MiB) -> {} ({:.1f} MiB), replaced {} -> {}, SRV {} -> {}",
					state.ReloadPath, state.ReloadVersion, version, frames, state.ReloadMean.x, state.ReloadMean.y,
					state.ReloadMean.z, mean.x, mean.y, mean.z, texture != nullptr ? texture->Width : 0u,
					texture != nullptr ? texture->Height : 0u, state.ReloadStats.ResidentCount,
					state.ReloadStats.ResidentBytes / MiB, stats.ResidentCount, stats.ResidentBytes / MiB,
					state.ReloadStats.Replaced, stats.Replaced, state.ReloadSrv, slotState.Srv));

			// 2. The leak edits begin from here.
			FString path;
			const std::optional<std::filesystem::path> file = FindAssetFile(Engine, DemoLeakMaterial, path);
			const graphics::SMaterial* material = FindMaterialPayload(assets::GetIdOf(DemoLeakMaterial));
			state.LeakText = file.has_value() ? ReadFileText(*file) : FString();
			const bool bHoldsA =
				state.LeakText.Contains(DemoLeakTextureRefs[0]) && !state.LeakText.Contains(DemoLeakTextureRefs[1]);
			const bool bBAway = !assets::detail::FindResident(assets::GetIdOf(DemoLeakTextures[1])).IsValid();
			Check(
				file.has_value() && material != nullptr && bHoldsA && bBAway,
				FString::Format(
					"texture leak: {} is a live material whose albedo is "
					"{}, and {} is not resident",
					path, DemoLeakTextures[0].Path, DemoLeakTextures[1].Path));
			if (!file.has_value() || material == nullptr || !bHoldsA || !bBAway)
			{
				state.Edit = EEdit::Done;
				return;
			}
			state.LeakFile = *file;
			state.LeakEdit = 0u;
			state.LeakHandles = manager.GetStats().Requests;
			state.LeakStats = stats;
			next(EEdit::LeakEdit);
			return;
		}
		case EEdit::LeakEdit:
		{
			uint32 materialVersion = 0u;
			const graphics::SMaterial* material =
				FindMaterialPayload(assets::GetIdOf(DemoLeakMaterial), &materialVersion);
			const std::optional<std::vector<uint8>> current = platform::ReadFileBytesUncached(state.LeakFile);
			if (material == nullptr || !current.has_value())
			{
				fail(FString::Format(
					"texture leak: edit {} of {}: its live material and file are there", state.LeakEdit + 1u,
					DemoLeakMaterial.Path));
				return;
			}
			// Odd edits name B, even ones A again: the last (LeakEdits, even) leaves the file as it was.
			const uint32 to = (state.LeakEdit + 1u) % 2u;
			const FString text = state.LeakText.Replace(DemoLeakTextureRefs[0], DemoLeakTextureRefs[to]);
			state.LeakVersion = materialVersion;
			const FString why = WriteThroughAssetWriter(
				Engine, state.LeakFile, *current, text.View().AsBytes(), "smoke-edit-material-texture");
			if (!why.IsEmpty())
			{
				fail(FString::Format(
					"texture leak: edit {} of {} written through the copy's asset writer: {}", state.LeakEdit + 1u,
					DemoLeakMaterial.Path, why));
				return;
			}
			++state.LeakEdit;
			state.bLeakReloaded = false;
			Flush(state.LeakFile.parent_path(), "the material's texture edit");
			next(EEdit::LeakSettle);
			return;
		}
		case EEdit::LeakSettle:
		{
			// Reloaded (the material slot's ContentVersion rose: its payload swapped), claimed again by a later Update, and the
			// manager idle: the texture the edit names resident and held.
			uint32 materialVersion = 0u;
			const graphics::SMaterial* material =
				FindMaterialPayload(assets::GetIdOf(DemoLeakMaterial), &materialVersion);
			if (!state.bLeakReloaded && material != nullptr && materialVersion > state.LeakVersion)
			{
				state.bLeakReloaded = true;
				state.LeakUpdates = scene.GetUpdateCount();
			}
			const assets::SAssetRefConst& named = DemoLeakTextures[state.LeakEdit % 2u];
			const assets::HAsset slot = assets::detail::FindResident(assets::GetIdOf(named));
			const ui::SLoadedAssetRow row = DescribeAsset(Engine, assets::GetIdOf(named));
			const bool bSettled = state.bLeakReloaded && scene.GetUpdateCount() > state.LeakUpdates + 1u
				&& scene.IsStreamingIdle() && slot.IsValid() && row.PublicRefs >= 1u
				&& pool.GetSlotState(slot).bPublished;
			if (!bSettled)
			{
				if (bLate)
				{
					fail(FString::Format(
						"texture leak: edit {} ({} names {}) reloaded and settled within {} s (reloaded: {}; {} public refs)",
						state.LeakEdit, DemoLeakMaterial.Path, named.Path, TextureStepTimeoutSeconds,
						state.bLeakReloaded, row.PublicRefs));
				}
				return;
			}
			if (state.LeakEdit < LeakEdits)
			{
				next(EEdit::LeakEdit);
				return;
			}
			next(EEdit::LeakTrim);
			return;
		}
		case EEdit::LeakTrim:
		{
			// Every claim as decision 10 gives it, every texture slot held exactly by its claims' requests, as many open requests
			// as before the edits; B is the one texture in the soft cache.
			const graphics::CGpuScene::STextureClaimsCheck claims = scene.CheckTextureClaims();
			FString mismatch;
			const uint32 compared = CompareTextureRefsWithClaims(Engine, mismatch);
			const uint32 handles = manager.GetStats().Requests;
			const assets::HAsset b = assets::detail::FindResident(assets::GetIdOf(DemoLeakTextures[1]));
			std::vector<FString> cached;
			for (const STextureSlot& slot : ListTextureSlots(Engine))
			{
				if (slot.State == assets::EAssetState::Cached)
				{
					cached.push_back(slot.Name);
				}
			}
			const bool bOnlyB =
				b.IsValid() && assets::detail::GetState(b) == assets::EAssetState::Cached && cached.size() == 1u;
			Check(
				claims.Stale == 0u && mismatch.IsEmpty() && handles == state.LeakHandles && bOnlyB
					&& ReadFileText(state.LeakFile) == state.LeakText,
				FString::Format(
					"after {} texture edits of {}: claims {} checked, {} stale{}{}; public refs = the claims' requests for {} texture slot(s){}{}; "
					"open requests {} -> {}; {} cached texture(s), {} among them; the file as it was",
					state.LeakEdit, DemoLeakMaterial.Path, claims.Checked, claims.Stale,
					claims.Stale != 0u ? ", first: " : "", claims.FirstStale, compared,
					mismatch.IsEmpty() ? "" : "; first: ", mismatch, state.LeakHandles, handles, cached.size(),
					DemoLeakTextures[1].Path));
			if (!bOnlyB)
			{
				state.Edit = EEdit::Done;
				return;
			}
			// The manager's eviction walk over the pool's Cached textures (decision 49), through the budget: the pool's charge less
			// B's is the budget for one Pump, so step 8 evicts B, the one Cached texture, and nothing waits for admission.
			const uint64 charge = pool.GetResidentBytes();
			const uint64 bBytes = pool.GetSlotState(b).Bytes;
			state.LeakBudget = charge > bBytes ? charge - bBytes : 1u;
			pool.SetBudgetBytesForTest(state.LeakBudget);
			next(EEdit::LeakTrimmed);
			return;
		}
		case EEdit::LeakTrimmed:
		{
			const bool bGone = !assets::detail::FindResident(assets::GetIdOf(DemoLeakTextures[1])).IsValid();
			if (!bGone || frames < 2u || !scene.IsStreamingIdle())
			{
				if (bLate)
				{
					fail(FString::Format(
						"texture leak: {} evicted by the manager's eviction walk within {} s", DemoLeakTextures[1].Path,
						TextureStepTimeoutSeconds));
				}
				return;
			}
			pool.SetBudgetBytesForTest(0u);
			const assets::STexturePoolStats stats = pool.GetStats();
			const uint32 handles = manager.GetStats().Requests;
			Check(
				stats.ResidentCount == state.LeakStats.ResidentCount
					&& stats.ResidentBytes == state.LeakStats.ResidentBytes && handles == state.LeakHandles
					&& stats.Failed == state.LeakStats.Failed,
				FString::Format(
					"texture leak: {} edits, handles {} -> {}, resident {} ({:.1f} MiB) -> {} ({:.1f} MiB); {} freed by the manager's "
					"eviction walk",
					state.LeakEdit, state.LeakHandles, handles, state.LeakStats.ResidentCount,
					state.LeakStats.ResidentBytes / MiB, stats.ResidentCount, stats.ResidentBytes / MiB,
					DemoLeakTextures[1].Path));

			// 3. The budget pressure (M9b decision 14), the entity destroyed through the edit world twice, kept for the undo each
			// time. (a) Kept: its model entry undrawn for 600 Updates releases its BLAS and its use; the mesh's buffers stay
			// published and charged, and on its return they are re-used with no upload, its BLAS built again. (b) Released under
			// pressure: destroyed again, the textures only its materials claim evicted under a lowered texture budget (M8 decision
			// 33 (b)), then a geometry budget one byte below the pool's charge, whose next Pump's LRU releases its kept buffers and
			// nothing else; the budgets restored and the entity back, its mesh is written again and read back.
			if (!destroyBudgetEntity(false))
			{
				return;
			}
			next(EEdit::KeptUndrawn);
			state.EditDeadline = platform::MakeDeadline(TextureStepTimeoutSeconds * 3.0);
			return;
		}
		case EEdit::KeptUndrawn:
		case EEdit::BudgetUndrawn:
		{
			const bool bKeptStep = state.Edit == EEdit::KeptUndrawn;
			const FStringView what = bKeptStep ? FStringView("geometry kept") : FStringView("geometry budget");
			if (!holdUndrawn(what))
			{
				return;
			}
			if (scene.GetUpdateCount() < state.BudgetUpdates + UndrawnReleaseUpdates + 1u || !scene.IsStreamingIdle())
			{
				if (bLate)
				{
					fail(FString::Format(
						"{}: {} Updates without {} within {} s", what, UndrawnReleaseUpdates, BudgetEntity,
						TextureStepTimeoutSeconds * 3.0));
				}
				return;
			}
			// M9b decision 4: the model entry undrawn for 600 Updates released its BLAS and removed its mesh's GPU use, the last one,
			// and the mesh's buffers stay published and charged ("kept"): the pool's published bytes and its released count as before
			// the destroy, the mesh's bytes all of KeptBytes, while its CPU payload stays (the slot is still the model's).
			const assets::SGeometryPoolSlotState mesh = geometry.GetSlotState(state.BudgetMeshSlot);
			const assets::SGeometryPoolStats stats = geometry.GetStats();
			const bool bKept = mesh.bPublished && mesh.bKept && mesh.Uses == 0u && mesh.Bytes == state.BudgetMesh.Bytes
				&& stats.ResidentBytes == state.BudgetGeometry.ResidentBytes
				&& stats.Released == state.BudgetGeometry.Released && stats.KeptBytes == state.BudgetMesh.Bytes
				&& IsResidentState(assets::detail::GetState(state.BudgetMeshSlot));
			// Its BLAS went with the rule (the pool's BLAS bytes down, nothing built or compacted since the window's figures), seen held
			// up to the window's last Update or within a few Updates of it.
			const bool bBlasReleased = state.bBudgetBlasBase && stats.BlasBytes < state.BudgetBlasBytes
				&& stats.BlasBuilt == state.BudgetBlasBuilt && stats.Compacted == state.BudgetBlasCompacted
				&& state.BudgetHeldUpdates + BudgetHeldSlack >= UndrawnReleaseUpdates - 1u;
			Check(
				bBlasReleased,
				FString::Format(
					"{}: {}'s BLAS and mesh held through {} Updates without it (seen up to Update {}), then its BLAS released by "
					"the 600-Update rule (the pool's BLASes {} -> {} bytes, built {} -> {}, compacted {} -> {})",
					what, BudgetEntity, UndrawnReleaseUpdates - 1u, state.BudgetHeldUpdates, state.BudgetBlasBytes,
					stats.BlasBytes, state.BudgetBlasBuilt, stats.BlasBuilt, state.BudgetBlasCompacted,
					stats.Compacted));
			// The model's slot once its entity let it go: Ready while a load set still holds it - Demo's World set, which its BuildWorld
			// preloads it into (DemoGame.cpp), so on Demo the Cached revive of decision 2 is not reached - else Cached, which the return
			// then revives in its slot.
			FString residency;
			Engine.GetAssets().ExplainResidency(state.BudgetModelId, residency);
			state.bBudgetModelHeld = IsHeldBySet(residency.View(), "World");
			const assets::EAssetState expected =
				state.bBudgetModelHeld ? assets::EAssetState::Ready : assets::EAssetState::Cached;
			const ui::SLoadedAssetRow row = DescribeAsset(Engine, state.BudgetModelId);
			state.BudgetModelAfter = FString::Format(
				"{} with {} public ref(s), {} before{}", ui::GetAssetStateName(row.State), row.PublicRefs,
				state.BudgetModelPublic, state.bBudgetModelHeld ? ", held by the World set" : "");
			if (!bKept || !bBlasReleased || row.Slot != state.BudgetModelSlot
				|| row.PublicRefs + 1u != state.BudgetModelPublic || row.State != expected)
			{
				fail(FString::Format(
					"{}: {} Updates without {}: its mesh {}{} ({} use(s), {} bytes charged), the pool's published bytes {} -> {}, kept {} "
					"(its {}), released {} -> {}, the mesh slot {}; its model's slot {} ({}): not the mesh's buffers kept, its BLAS released and the model's "
					"slot the same with one public ref less, {}",
					what, UndrawnReleaseUpdates, BudgetEntity, mesh.bPublished ? "published" : "not published",
					mesh.bKept ? ", kept" : "", mesh.Uses, mesh.Bytes, state.BudgetGeometry.ResidentBytes,
					stats.ResidentBytes, stats.KeptBytes, state.BudgetMesh.Bytes, state.BudgetGeometry.Released,
					stats.Released, ui::GetAssetStateName(assets::detail::GetState(state.BudgetMeshSlot)),
					row.Slot == state.BudgetModelSlot ? "the same" : "another", state.BudgetModelAfter,
					state.bBudgetModelHeld ? "Ready (a load set holds it)" : "Cached (nothing holds it)"));
				return;
			}
			state.BudgetKeptTick = mesh.KeptTick;
			if (bKeptStep)
			{
				// (a): the model requested again by the id the step recorded, the entity back once it completes (KeptRestoring).
				Log(FString::Format(
					"  geometry kept: {}'s mesh buffers kept at zero uses after {} Updates ({:.1f} MiB, kept tick {}); its model's slot {}: {}",
					BudgetEntity, UndrawnReleaseUpdates, state.BudgetMesh.Bytes / MiB, mesh.KeptTick,
					state.BudgetModelSlot.Index, state.BudgetModelAfter));
				state.BudgetRequest = manager.Request(
					std::span<const assets::SAssetId64>(&state.BudgetModelId, 1u), assets::ELoadPriority::High);
				next(EEdit::KeptRestoring);
				return;
			}
			// (b): its materials released their claims (decision 12 (b)): exactly the textures only they claimed (BudgetOnly) are in the
			// soft cache, and every texture a drawn material claims (BudgetDrawn) stays held.
			state.BudgetEvicted.clear();
			uint64 cachedBytes = 0u;
			uint32 held = 0u;
			uint32 apart = 0u;
			FString firstApart;
			for (const STextureSlot& slot : ListTextureSlots(Engine))
			{
				const bool bOnly = state.BudgetOnly.contains(slot.Id.Value);
				const bool bDrawn = state.BudgetDrawn.contains(slot.Id.Value);
				if (slot.State == assets::EAssetState::Cached && bOnly)
				{
					state.BudgetEvicted.push_back(slot);
					cachedBytes += pool.GetSlotState(slot.Slot).Bytes;
				}
				else if (slot.State == assets::EAssetState::Ready && bDrawn)
				{
					++held;
				}
				else if (IsResidentState(slot.State))
				{
					// Still held though only the destroyed entity claims it (a claim not released), or cached though a drawn material
					// claims it, or resident and claimed by nothing drawn.
					++apart;
					if (firstApart.IsEmpty())
					{
						firstApart = FString::Format(
							"; first apart: {} {}", slot.Name,
							slot.State == assets::EAssetState::Ready
								? (bOnly
									? FString::Format("still held, though only {}'s materials claim it", BudgetEntity)
									: FString("held, claimed by no drawn material"))
								: FString("cached, though a drawn material claims it"));
					}
				}
			}
			if (state.BudgetEvicted.size() != state.BudgetOnly.size() || held != state.BudgetDrawn.size()
				|| apart != 0u)
			{
				fail(FString::Format(
					"texture budget: {} Updates without {}: {} of the {} texture(s) only its materials claim in the soft cache "
					"(decision 12 (b)), {} of the drawn materials' {} held, {} apart{}",
					UndrawnReleaseUpdates, BudgetEntity, state.BudgetEvicted.size(), state.BudgetOnly.size(), held,
					state.BudgetDrawn.size(), apart, firstApart));
				return;
			}
			state.BudgetGeometryResident = stats.ResidentBytes;
			Log(FString::Format(
				"  geometry budget: {}'s mesh buffers kept at zero uses after {} Updates ({:.1f} MiB, kept tick {}); its model's slot {}: {}",
				BudgetEntity, UndrawnReleaseUpdates, state.BudgetMesh.Bytes / MiB, mesh.KeptTick,
				state.BudgetModelSlot.Index, state.BudgetModelAfter));
			state.BudgetDecoded = assets::GetImagesDecodedCount();
			state.BudgetFailed = pool.GetStats().Failed;
			// No slack: EvictCachedOf stops once the pool's charge is within its budget, so a budget above the held textures' bytes
			// would leave the cached textures decision 8's order puts last (the most recently used, the dearest to load again) in
			// the soft cache. At least 1 byte: SetBudgetBytesForTest(0) gives the configured budget back.
			const uint64 charge = pool.GetResidentBytes();
			state.BudgetBytes = std::max<uint64>(charge > cachedBytes ? charge - cachedBytes : 0u, 1u);
			pool.SetBudgetBytesForTest(state.BudgetBytes);
			Log(FString::Format(
				"  texture budget: the {} texture(s) only {}'s materials claim cached ({:.1f} MiB), the drawn materials' {} held; the "
				"budget lowered to {:.1f} MiB from a charge of {:.1f} MiB",
				state.BudgetEvicted.size(), BudgetEntity, cachedBytes / MiB, held, state.BudgetBytes / MiB,
				charge / MiB));
			next(EEdit::BudgetEvicting);
			return;
		}
		case EEdit::KeptRestoring:
		case EEdit::BudgetRestoring:
		{
			const bool bKeptStep = state.Edit == EEdit::KeptRestoring;
			const FStringView what = bKeptStep ? FStringView("geometry kept") : FStringView("geometry budget");
			if (!state.BudgetRequest.IsComplete())
			{
				if (bLate)
				{
					fail(FString::Format(
						"{}: the request of {}'s model by its id completed within {} s", what, BudgetEntity,
						TextureStepTimeoutSeconds));
				}
				return;
			}
			// The model requested again by the id the step recorded - its slot, Cached or still held by the world's load set, revives
			// under the same HAsset with no load (decision 2's revive rule loads it again in its slot only when a dependency went, which
			// a pool-only release never causes) - and the entity back where it was, its component holding the model again.
			const assets::HAsset slot = state.BudgetRequest.GetSlot();
			assets::TAssetPtr<graphics::SRenderModel> model = state.BudgetRequest.Get<graphics::SRenderModel>();
			state.BudgetRequest.Release();
			const bool bSame = slot == state.BudgetModelSlot && model.IsReady()
				&& model->Mesh.Handle == state.BudgetMeshSlot && !state.BudgetRequest.IsValid();
			Check(
				bSame,
				FString::Format(
					"{}: {}'s model requested by its id {:016x} is Ready in its slot (slot {}, {} before; its mesh slot {}, {} before)",
					what, BudgetEntity, state.BudgetModelId.Value, slot.Index, state.BudgetModelSlot.Index,
					model.IsReady() ? model->Mesh.Handle.Index : ~0u, state.BudgetMeshSlot.Index));
			if (!bSame)
			{
				fail(FString::Format("{}: {}'s model came back in another slot or not at all", what, BudgetEntity));
				return;
			}
			state.BudgetKept->RenderModel->Model = std::move(model);
			TArray<memory::TRefShared<CEntity>>& entities = Editor.GetEditWorld().GetEntities();
			entities.Insert(std::move(state.BudgetKept), state.BudgetIndex);
			state.BudgetUpdates = scene.GetUpdateCount();
			next(bKeptStep ? EEdit::KeptReused : EEdit::BudgetReloading);
			return;
		}
		case EEdit::KeptReused:
		{
			// (a) on the return: the model entry adds a GPU use of its mesh again, which re-uses the kept buffers - no write, no upload -
			// and its BLAS is built again over them; the textures its materials claim are taken again. No load: the model's and the
			// mesh's slots and ContentVersions the destroy's, nothing translated or imported.
			const assets::SGeometryPoolSlotState mesh = geometry.GetSlotState(state.BudgetMeshSlot);
			const assets::SGeometryPoolStats stats = geometry.GetStats();
			const bool bDrawn =
				mesh.bPublished && mesh.Uses == 1u && stats.BlasBuiltCooked > state.BudgetGeometry.BlasBuiltCooked;
			if (!bDrawn || scene.GetUpdateCount() < state.BudgetUpdates + 2u || !scene.IsStreamingIdle())
			{
				if (bLate)
				{
					fail(FString::Format(
						"geometry kept: {} drawn again within {} s of its return (its mesh {}, {} use(s), cooked blas builds +{})",
						BudgetEntity, TextureStepTimeoutSeconds, mesh.bPublished ? "published" : "not published",
						mesh.Uses, stats.BlasBuiltCooked - state.BudgetGeometry.BlasBuiltCooked));
				}
				return;
			}
			const uint32 modelVersion = assets::detail::GetContentVersion(state.BudgetModelSlot);
			const uint32 meshVersion = assets::detail::GetContentVersion(state.BudgetMeshSlot);
			const bool bReused = !mesh.bKept && mesh.Bytes == state.BudgetMesh.Bytes
				&& stats.UploadsCooked == state.BudgetGeometry.UploadsCooked
				&& stats.BlasBuiltCooked == state.BudgetGeometry.BlasBuiltCooked + 1u
				&& stats.Released == state.BudgetGeometry.Released
				&& stats.ResidentBytes == state.BudgetGeometry.ResidentBytes && stats.KeptBytes == 0u
				&& translated() == state.BudgetTranslated && assets::GetModelImportsCount() == state.BudgetImports
				&& modelVersion == state.BudgetModelVersion && meshVersion == state.BudgetMeshVersion
				&& assets::detail::FindResident(state.BudgetModelId) == state.BudgetModelSlot;
			Check(
				bReused,
				FString::Format(
					"geometry kept: {:.1f} MiB kept at zero use after 600 Updates, re-used on respawn with {} uploads, its BLAS rebuilt "
					"({}'s model slot {}: {} once its entity let it go; kept tick {}; cooked mesh uploads +{}, cooked blas builds +{}, released +{}, translated +{}, "
					"imports +{}; content versions: model {} -> {}, mesh {} -> {}; the pool's published bytes {:.1f} -> {:.1f} MiB)",
					state.BudgetMesh.Bytes / MiB, stats.UploadsCooked - state.BudgetGeometry.UploadsCooked,
					BudgetEntity, state.BudgetModelSlot.Index, state.BudgetModelAfter, state.BudgetKeptTick,
					stats.UploadsCooked - state.BudgetGeometry.UploadsCooked,
					stats.BlasBuiltCooked - state.BudgetGeometry.BlasBuiltCooked,
					stats.Released - state.BudgetGeometry.Released, translated() - state.BudgetTranslated,
					assets::GetModelImportsCount() - state.BudgetImports, state.BudgetModelVersion, modelVersion,
					state.BudgetMeshVersion, meshVersion, state.BudgetGeometry.ResidentBytes / MiB,
					stats.ResidentBytes / MiB));
			if (!bReused)
			{
				state.Edit = EEdit::Done;
				return;
			}
			// (b): destroyed again, the textures' expectations worked out first (decision 10's rule over what the scene draws).
			if (!destroyBudgetEntity(true))
			{
				return;
			}
			next(EEdit::BudgetUndrawn);
			state.EditDeadline = platform::MakeDeadline(TextureStepTimeoutSeconds * 3.0);
			return;
		}
		case EEdit::BudgetEvicting:
		{
			uint32 evicted = 0u;
			for (const STextureSlot& slot : state.BudgetEvicted)
			{
				evicted += assets::detail::FindResident(slot.Id).IsValid() ? 0u : 1u;
			}
			if (evicted != state.BudgetEvicted.size() || frames < 2u || !scene.IsStreamingIdle())
			{
				if (bLate)
				{
					fail(FString::Format(
						"texture budget: the manager evicted {} of the {} cached texture(s) within {} s", evicted,
						state.BudgetEvicted.size(), TextureStepTimeoutSeconds));
				}
				return;
			}
			uint32 held = 0u;
			for (const STextureSlot& slot : ListTextureSlots(Engine))
			{
				held += slot.State == assets::EAssetState::Ready && state.BudgetDrawn.contains(slot.Id.Value)
						&& pool.GetSlotState(slot.Slot).bPublished
					? 1u
					: 0u;
			}
			state.BudgetResident = pool.GetResidentBytes();
			Check(
				state.BudgetResident <= state.BudgetBytes && held == state.BudgetDrawn.size(),
				FString::Format(
					"texture budget: the manager evicted the {} "
					"texture(s) only {}'s materials claimed; the pool's charge {:.1f} MiB <= its budget {:.1f} MiB; {} of the drawn materials' {} texture(s) "
					"still published",
					evicted, BudgetEntity, state.BudgetResident / MiB, state.BudgetBytes / MiB, held,
					state.BudgetDrawn.size()));
			// M9b decision 14 (b), [46]: the premise first - the kept mesh is the budget entity's alone: the pool's KeptBytes are its
			// bytes and its slot state says kept. Any other kept mesh fails the step, named with its kept tick.
			const assets::SGeometryPoolSlotState mesh = geometry.GetSlotState(state.BudgetMeshSlot);
			const assets::SGeometryPoolStats stats = geometry.GetStats();
			FString others;
			ui::CLoadedAssetsModel loaded;
			loaded.Refresh(manager);
			for (uint32 i = 0u; i < loaded.GetRowCount(); ++i)
			{
				const ui::SLoadedAssetRow row = loaded.DescribeRow(i);
				const assets::SGeometryPoolSlotState other = row.Slot.IsValid() && row.AssetType == "frt.Mesh"
					? geometry.GetSlotState(row.Slot)
					: assets::SGeometryPoolSlotState {};
				if (other.bKept && row.Slot != state.BudgetMeshSlot)
				{
					others.AppendFormat(
						"{}{} (kept tick {}, {:.1f} MiB)", others.IsEmpty() ? "" : ", ", row.Name, other.KeptTick,
						other.Bytes / MiB);
				}
			}
			if (!mesh.bKept || stats.KeptBytes != mesh.Bytes || !others.IsEmpty())
			{
				fail(FString::Format(
					"geometry budget: the kept mesh is {}'s alone ({}: {}kept, {:.1f} MiB; the pool keeps {:.1f} MiB{}{})",
					BudgetEntity, BudgetEntity, mesh.bKept ? "" : "not ", mesh.Bytes / MiB, stats.KeptBytes / MiB,
					others.IsEmpty() ? "" : "; also kept: ", others));
				return;
			}
			// Then the geometry budget one byte below the pool's charge: the next Pump's TickCpu runs the LRU, which must release exactly
			// the kept mesh's buffers - lowest rank first, and it is the one kept - and stop within the budget.
			state.BudgetLruBefore = stats;
			state.BudgetGeometryBytes = geometry.GetResidentBytes() - 1u;
			geometry.SetBudgetBytesForTest(state.BudgetGeometryBytes);
			Log(FString::Format(
				"  geometry budget: {}'s {:.1f} MiB the only kept buffers (kept tick {}); the budget lowered to {:.1f} MiB, one byte below "
				"the pool's charge of {:.1f} MiB",
				BudgetEntity, mesh.Bytes / MiB, mesh.KeptTick, state.BudgetGeometryBytes / MiB,
				stats.ResidentBytes / MiB));
			next(EEdit::BudgetLruReleasing);
			return;
		}
		case EEdit::BudgetLruReleasing:
		{
			const assets::SGeometryPoolSlotState mesh = geometry.GetSlotState(state.BudgetMeshSlot);
			const assets::SGeometryPoolStats stats = geometry.GetStats();
			if (mesh.bPublished || frames < 2u)
			{
				if (bLate)
				{
					fail(FString::Format(
						"geometry budget: the LRU released {}'s kept buffers under a {:.1f} MiB budget within {} s (lru {} -> {})",
						BudgetEntity, state.BudgetGeometryBytes / MiB, TextureStepTimeoutSeconds,
						state.BudgetLruBefore.LruReleases, stats.LruReleases));
				}
				return;
			}
			// Exactly its buffers: one buffer set released, by the LRU; nothing kept any more; every other published mesh still published.
			const bool bExactly = stats.Released == state.BudgetLruBefore.Released + 1u
				&& stats.LruReleases == state.BudgetLruBefore.LruReleases + 1u && stats.KeptBytes == 0u
				&& stats.ResidentCount + 1u == state.BudgetLruBefore.ResidentCount
				&& stats.ResidentBytes + state.BudgetMesh.Bytes == state.BudgetLruBefore.ResidentBytes && !mesh.bKept
				&& IsResidentState(assets::detail::GetState(state.BudgetMeshSlot));
			state.BudgetLruAfter = stats;
			if (!bExactly)
			{
				fail(FString::Format(
					"geometry budget: under a {:.1f} MiB budget the LRU released {} -> {} buffer set(s) (lru {} -> {}), {} -> {} meshes "
					"published ({:.1f} -> {:.1f} MiB), kept {:.1f} MiB: not {}'s alone",
					state.BudgetGeometryBytes / MiB, state.BudgetLruBefore.Released, stats.Released,
					state.BudgetLruBefore.LruReleases, stats.LruReleases, state.BudgetLruBefore.ResidentCount,
					stats.ResidentCount, state.BudgetLruBefore.ResidentBytes / MiB, stats.ResidentBytes / MiB,
					stats.KeptBytes / MiB, BudgetEntity));
				return;
			}
			Log(FString::Format(
				"  geometry budget: the LRU released {}'s {:.1f} MiB (released +1, lru +1, kept 0.0 MiB); the budgets restored",
				BudgetEntity, state.BudgetMesh.Bytes / MiB));
			// The budgets restored first, then the undo: the model requested again by its id (BudgetRestoring).
			pool.SetBudgetBytesForTest(0u);
			geometry.SetBudgetBytesForTest(0u);
			state.BudgetRequest = manager.Request(
				std::span<const assets::SAssetId64>(&state.BudgetModelId, 1u), assets::ELoadPriority::High);
			next(EEdit::BudgetRestoring);
			return;
		}
		case EEdit::BudgetReloading:
		{
			uint32 reloaded = 0u;
			for (const STextureSlot& slot : state.BudgetEvicted)
			{
				const assets::HAsset resident = assets::detail::FindResident(slot.Id);
				reloaded += resident.IsValid() && pool.GetSlotState(resident).bPublished ? 1u : 0u;
			}
			// Drawn again, the model entry adds a GPU use of its mesh, which the pool writes again from its CPU blocks (the LRU released
			// its buffers) and publishes; then the model's BLAS is built again.
			const assets::SGeometryPoolSlotState mesh = geometry.GetSlotState(state.BudgetMeshSlot);
			const assets::SGeometryPoolStats stats = geometry.GetStats();
			const bool bRewritten = mesh.bPublished && stats.UploadsCooked > state.BudgetGeometry.UploadsCooked
				&& stats.BlasBuiltCooked > state.BudgetGeometry.BlasBuiltCooked;
			if (reloaded != state.BudgetEvicted.size() || !bRewritten
				|| scene.GetUpdateCount() < state.BudgetUpdates + 2u || !scene.IsStreamingIdle())
			{
				if (bLate)
				{
					fail(FString::Format(
						"texture budget: {} of the {} evicted texture(s) published again, its mesh {} within {} s of {}'s return",
						reloaded, state.BudgetEvicted.size(), bRewritten ? "written again" : "not written again",
						TextureStepTimeoutSeconds, BudgetEntity));
				}
				return;
			}
			const uint64 decoded = assets::GetImagesDecodedCount();
			const assets::STexturePoolStats textures = pool.GetStats();
			Check(
				textures.Failed == state.BudgetFailed && decoded == state.BudgetDecoded
					&& pool.GetResidentBytes() <= pool.GetBudgetBytes(),
				FString::Format(
					"texture budget: evicted {}, resident {:.1f} MiB <= budget {:.1f} MiB, reloaded {}; then {:.1f} MiB <= {:.1f} MiB, "
					"failed {} -> {}, images decoded {} -> {} (the evicted textures came back from the DDC)",
					state.BudgetEvicted.size(), state.BudgetResident / MiB, state.BudgetBytes / MiB, reloaded,
					pool.GetResidentBytes() / MiB, pool.GetBudgetBytes() / MiB, state.BudgetFailed, textures.Failed,
					state.BudgetDecoded, decoded));
			// Its readback once the frame that carried the publication's transitions has run (CGpuGeometryPool::ReadBack's rule): a
			// frame later.
			state.BudgetReloadedUpdates = scene.GetUpdateCount();
			next(EEdit::BudgetReadBack);
			return;
		}
		case EEdit::BudgetReadBack:
		{
			if (scene.GetUpdateCount() < state.BudgetReloadedUpdates + 2u)
			{
				return;
			}
			// M9b decision 14 (b): the mesh's buffers released by the LRU and written again from its CPU blocks on the model's return -
			// one cooked upload and one cooked BLAS build more than before the second destroy, its bytes the same - with no load: the
			// model's and the mesh's slots the same, nothing translated or imported. Its readback, printed as the mesh contents step
			// prints one, is what verify compares with MeshKernel-Demo.txt's line for its model.
			const assets::SGeometryPoolSlotState mesh = geometry.GetSlotState(state.BudgetMeshSlot);
			const assets::SGeometryPoolStats stats = geometry.GetStats();
			const auto* payload = static_cast<const graphics::SMesh*>(assets::detail::GetPayload(state.BudgetMeshSlot));
			std::vector<uint8> vertices;
			std::vector<uint8> indices;
			std::vector<uint8> rtVertices;
			const bool bRead = payload != nullptr
				&& geometry.ReadBack(state.BudgetMeshSlot, graphics::EGeometryStream::Vertices, vertices)
				&& geometry.ReadBack(state.BudgetMeshSlot, graphics::EGeometryStream::Indices, indices)
				&& geometry.ReadBack(state.BudgetMeshSlot, graphics::EGeometryStream::RtVertices, rtVertices);
			const ui::SLoadedAssetRow meshRow = DescribeAsset(Engine, assets::detail::GetSlotId(state.BudgetMeshSlot));
			const FStringView meshName = meshRow.Name.View();   // the row outlives the view
			const uint32 label = meshName.Find('#');
			const FString mountPath(label != FStringView::NotFound ? meshName.Left(label) : meshName);
			if (bRead)
			{
				const assets::SMeshContents contents {
					vertices, indices, rtVertices, payload->Sections.AsSpan(), payload->BoundsMin, payload->BoundsMax
				};
				Log(FString::Format(
					"geometry budget contents: {} {}", mountPath, assets::FormatMeshContentsLine(contents)));
			}
			const uint64 translatedNow = translated();
			const uint64 importsNow = assets::GetModelImportsCount();
			const uint32 modelVersion = assets::detail::GetContentVersion(state.BudgetModelSlot);
			const uint32 meshVersion = assets::detail::GetContentVersion(state.BudgetMeshSlot);
			const bool bKept = bRead && assets::detail::FindResident(state.BudgetModelId) == state.BudgetModelSlot
				&& mesh.Bytes == state.BudgetMesh.Bytes
				&& stats.UploadsCooked == state.BudgetGeometry.UploadsCooked + 1u
				&& stats.BlasBuiltCooked == state.BudgetGeometry.BlasBuiltCooked + 1u
				&& translatedNow == state.BudgetTranslated && importsNow == state.BudgetImports
				&& stats.ResidentBytes == state.BudgetGeometry.ResidentBytes && modelVersion == state.BudgetModelVersion
				&& meshVersion == state.BudgetMeshVersion;
			Check(
				bKept,
				FString::Format(
					"geometry budget: {:.1f} MiB released by the LRU under a {:.1f} MiB budget, nothing else released, re-uploaded on "
					"respawn, model handle kept (the pool's charge {} bytes, its budget {} bytes; released +{}, lru +{}, kept {:.1f} MiB after the release; "
					"resident {:.1f} -> {:.1f} -> {:.1f} MiB; cooked mesh uploads +{}, cooked blas builds +{}, translated +{}, imports +{}; {}'s model slot {}: {} "
					"once its entity let it go{}; content versions: model {} -> {}, mesh {} -> {}; {})",
					state.BudgetMesh.Bytes / MiB, state.BudgetGeometryBytes / MiB, state.BudgetLruBefore.ResidentBytes,
					state.BudgetGeometryBytes, state.BudgetLruAfter.Released - state.BudgetLruBefore.Released,
					state.BudgetLruAfter.LruReleases - state.BudgetLruBefore.LruReleases,
					state.BudgetLruAfter.KeptBytes / MiB, state.BudgetLruBefore.ResidentBytes / MiB,
					state.BudgetLruAfter.ResidentBytes / MiB, stats.ResidentBytes / MiB,
					stats.UploadsCooked - state.BudgetGeometry.UploadsCooked,
					stats.BlasBuiltCooked - state.BudgetGeometry.BlasBuiltCooked,
					translatedNow - state.BudgetTranslated, importsNow - state.BudgetImports, BudgetEntity,
					state.BudgetModelSlot.Index, state.BudgetModelAfter,
					state.bBudgetModelHeld
						? " (Ready throughout: no Cached revive here)"
						: " (Cached, revived in its slot)",
					state.BudgetModelVersion, modelVersion, state.BudgetMeshVersion, meshVersion,
					bRead
						? FString::Format("{} read back", mountPath)
						: FString::Format("{} could not be read back", mountPath)));
			state.BudgetEvicted.clear();
			state.Edit = EEdit::Done;
			return;
		}
		case EEdit::Idle:
		case EEdit::Done: return;
	}
}


/**
 * The scratch copy's model reload (M9a decision 33; piece V9), one state a frame, after the other file edits and before the
 * texture edits (nothing else writes the copy meanwhile): Duck's buffer (Duck0.bin, a companion of Duck.gltf) rewritten through
 * the copy's asset writer with the same bytes but one vertex moved (the first POSITION float scaled by a factor of the copy's
 * provider, so the Git and None runs of one verify each move it to a value no earlier run over that DDC built); polled until
 * the mesh's ContentVersion moved and the pool published the replacement, the manager idle (at most DataEditTimeoutSeconds):
 * Translate and Assimp ran once more, the mesh was replaced once and written once more, Duck's BLAS built once more, every
 * other published mesh's buffers untouched and the model's slot kept ("model reloaded: Duck version <a> -> <b>, after <n>
 * frames; ..."). The model's and its materials' ContentVersions are reported, not required: WatchedReloadTest's Duck, with no
 * Remap, reloads neither, but Demo's Duck, whose materials are Remap targets, was seen reloading its model. Then the bytes are
 * written back and that reload awaited too, so the copy's later runs and its owner restart start from the template's bytes
 * (which the DDC holds: no build of the restore).
 */
struct SModelSmoke
{
	enum class EStep : uint8
	{
		Idle,
		AwaitOthers,
		AwaitReload,
		AwaitRestore,
		Done
	};

	EStep Step = EStep::Idle;
	uint64 Deadline = 0u;
	uint64 EditFrame = 0u;
	std::filesystem::path File;    // the buffer
	std::vector<uint8> Original;   // its bytes before the edit
	std::vector<uint8> Edited;
	assets::HAsset ModelSlot;
	assets::HAsset MeshSlot;
	uint32 ModelVersion = 0u;
	uint32 MeshVersion = 0u;            // the mesh slot's ContentVersion before the step's write
	assets::SGeometryPoolStats Stats;   // the pool's figures before the edit
	uint64 Translated = 0u;
	uint64 Imports = 0u;
	std::vector<std::pair<assets::HAsset, uint32>> Others;      // every other published mesh and the ContentVersion it was written from
	std::vector<std::pair<assets::HAsset, uint32>> Materials;   // the model's materials and their slots' ContentVersions
	bool bWatching = false;
};


SModelSmoke& GetModelSmoke ()
{
	static SModelSmoke state;
	return state;
}

bool AreModelEditsPending ()
{
	const SModelSmoke& state = GetModelSmoke();
	return state.Step != SModelSmoke::EStep::Idle && state.Step != SModelSmoke::EStep::Done;
}

void UpdateModelEdits (
	CEngine& Engine,
	bool bOthersPending,
	TFunctionRef<void(bool, FStringView)> Check,
	TFunctionRef<void(FStringView)> Log,
	TFunctionRef<void(const std::filesystem::path&, FStringView)> Flush,
	TFunctionRef<void(bool)> Watch)
{
	using EStep = SModelSmoke::EStep;
	SModelSmoke& state = GetModelSmoke();
	if (state.Step == EStep::Idle || state.Step == EStep::Done)
	{
		return;
	}
	graphics::CGpuScene& scene = Engine.GetRenderer()->GetScene();
	graphics::CGpuGeometryPool& pool = scene.GetGeometry();
	const bool bLate = platform::ReadTimestamp() >= state.Deadline;
	const uint64 frames = Engine.GetFrameIndex() - state.EditFrame;
	const auto translated = [&Engine] () -> uint64
	{
		const assets::CBuildService* const service =
			Engine.GetAssetStage() != nullptr ? Engine.GetAssetStage()->GetBuildService() : nullptr;
		return service != nullptr ? service->GetCounters().Translated : 0u;
	};
	const auto done = [&] ()
	{
		if (state.bWatching)
		{
			state.bWatching = false;
			Watch(false);
		}
		state.Step = EStep::Done;
	};
	const auto fail = [&] (FStringView What)
	{
		Check(false, What);
		done();
	};

	switch (state.Step)
	{
		case EStep::AwaitOthers:
		{
			if (bOthersPending || !scene.IsStreamingIdle())
			{
				if (bLate)
				{
					fail("the model reload starts once the other file edits are done and the asset manager is idle");
				}
				return;
			}
			FString path;
			const std::optional<std::filesystem::path> gltf = FindAssetFile(Engine, DemoReloadedModel, path);
			state.ModelSlot = assets::detail::FindResident(assets::GetIdOf(DemoReloadedModel));
			const auto* const model =
				static_cast<const graphics::SRenderModel*>(assets::detail::GetPayload(state.ModelSlot));
			if (!gltf.has_value() || !state.ModelSlot.IsValid() || model == nullptr || !model->Mesh.Handle.IsValid())
			{
				Log("  skip  model reload: this project has no resident Duck.gltf (Demo's) to reload");
				done();
				return;
			}
			state.File = gltf->parent_path() / DemoReloadedBuffer.ToPath();
			const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(state.File);
			state.MeshSlot = model->Mesh.Handle;
			state.ModelVersion = assets::detail::GetContentVersion(state.ModelSlot);
			state.Materials.clear();
			for (const assets::TAssetHandle<graphics::SMaterial>& material : model->Materials)
			{
				state.Materials.emplace_back(material.Handle, assets::detail::GetContentVersion(material.Handle));
			}
			state.MeshVersion = assets::detail::GetContentVersion(state.MeshSlot);
			state.Stats = pool.GetStats();
			state.Translated = translated();
			state.Imports = assets::GetModelImportsCount();
			state.Others.clear();
			ui::CLoadedAssetsModel loaded;
			loaded.Refresh(Engine.GetAssets().GetStreamableManager());
			for (uint32 i = 0u; i < loaded.GetRowCount(); ++i)
			{
				const ui::SLoadedAssetRow row = loaded.DescribeRow(i);
				const assets::SGeometryPoolSlotState slot =
					row.Slot.IsValid() && !row.bReload && row.AssetType == "frt.Mesh" && row.Slot != state.MeshSlot
						? pool.GetSlotState(row.Slot)
						: assets::SGeometryPoolSlotState {};
				if (slot.bPublished)
				{
					state.Others.emplace_back(row.Slot, slot.PublishedContentVersion);
				}
			}
			const bool bPublished = pool.GetSlotState(state.MeshSlot).bPublished;
			Check(
				bytes.has_value() && bytes->size() >= DuckFirstPositionByte + sizeof(float) && bPublished,
				FString::Format(
					"model reload: {}'s mesh "
					"(slot {}) is published and its buffer {} holds {} byte(s)",
					path, state.MeshSlot.Index, DemoReloadedBuffer, bytes.has_value() ? bytes->size() : 0u));
			if (!bytes.has_value() || bytes->size() < DuckFirstPositionByte + sizeof(float) || !bPublished)
			{
				done();
				return;
			}
			// The first vertex moved: its POSITION.x scaled, by a factor of the copy's provider.
			assets::CAssetRegistry* const registry = Engine.GetAssetRegistry();
			const assets::IVcsProvider* const provider = registry != nullptr && registry->GetRepairs() != nullptr
				? registry->GetRepairs()->GetProvider(assets::ProjectMountId)
				: nullptr;
			const float factor = provider != nullptr && provider->GetName() == FStringView("Git") ? 0.5f : 0.25f;
			state.Original = *bytes;
			state.Edited = *bytes;
			float x = 0.0f;
			std::memcpy(&x, state.Edited.data() + DuckFirstPositionByte, sizeof(float));
			const float moved = x * factor;
			std::memcpy(state.Edited.data() + DuckFirstPositionByte, &moved, sizeof(float));
			state.bWatching = true;
			Watch(true);
			const FString why =
				WriteThroughAssetWriter(Engine, state.File, state.Original, state.Edited, "smoke-reload-model-buffer");
			Check(
				why.IsEmpty(),
				FString::Format(
					"{}'s first vertex moved (x {} -> {}) through the copy's asset writer{}{}", DemoReloadedBuffer, x,
					moved, why.IsEmpty() ? "" : ": ", why));
			if (!why.IsEmpty())
			{
				done();
				return;
			}
			Flush(state.File.parent_path(), "the model buffer's change");
			state.Step = EStep::AwaitReload;
			state.Deadline = platform::MakeDeadline(DataEditTimeoutSeconds);
			state.EditFrame = Engine.GetFrameIndex();
			return;
		}
		case EStep::AwaitReload:
		{
			// The mesh's shadow swaps into its slot (ContentVersion + 1) and the pool publishes the replacement it admitted from it in a
			// later tick (S1-53); the scene's model entry then builds Duck's BLAS again. Polled until both happened and nothing loads.
			const uint32 version = assets::detail::GetContentVersion(state.MeshSlot);
			const assets::SGeometryPoolSlotState mesh = pool.GetSlotState(state.MeshSlot);
			const assets::SGeometryPoolStats stats = pool.GetStats();
			const bool bDone = version > state.MeshVersion && mesh.bPublished && mesh.PublishedContentVersion == version
				&& stats.Replaced > state.Stats.Replaced && stats.BlasBuilt > state.Stats.BlasBuilt
				&& scene.IsStreamingIdle() && Engine.GetAssets().GetStreamableManager().IsIdle();
			if (!bDone)
			{
				if (bLate)
				{
					fail(FString::Format(
						"model reloaded: Duck's mesh within {} s (version {} -> {}, published from {}, replaced {} -> {}, blas built {} -> {})",
						DataEditTimeoutSeconds, state.MeshVersion, version, mesh.PublishedContentVersion,
						state.Stats.Replaced, stats.Replaced, state.Stats.BlasBuilt, stats.BlasBuilt));
				}
				return;
			}
			uint32 untouched = 0u;
			for (const auto& [slot, published] : state.Others)
			{
				const assets::SGeometryPoolSlotState other = pool.GetSlotState(slot);
				untouched += other.bPublished && other.PublishedContentVersion == published ? 1u : 0u;
			}
			const uint64 translatedNow = translated();
			const uint64 importsNow = assets::GetModelImportsCount();
			// The model keeps its slot (its mesh handle names the same slot, whose payload the reload swapped); whether its own payload
			// and its materials' were swapped too (equal bytes are cut off by G4's rule, AssetType.h) is reported, not required: the
			// brief's requirement is the mesh's, and no other mesh's buffers touched.
			const bool bModelKept = assets::detail::FindResident(assets::GetIdOf(DemoReloadedModel)) == state.ModelSlot;
			const uint32 modelVersion = assets::detail::GetContentVersion(state.ModelSlot);
			uint32 materialsReloaded = 0u;
			for (const auto& [slot, before] : state.Materials)
			{
				materialsReloaded += assets::detail::GetContentVersion(slot) != before ? 1u : 0u;
			}
			Check(
				translatedNow == state.Translated + 1u && importsNow == state.Imports + 1u
					&& stats.Replaced == state.Stats.Replaced + 1u && stats.BlasBuilt == state.Stats.BlasBuilt + 1u
					&& stats.BlasBuiltCooked == state.Stats.BlasBuiltCooked + 1u
					&& stats.UploadsCooked == state.Stats.UploadsCooked + 1u && untouched == state.Others.size()
					&& bModelKept,
				FString::Format(
					"model reloaded: Duck version {} -> {}, after {} frames; translated +{}, imports +{}, replaced +{}, blas built +{}, cooked mesh "
					"uploads +{}, the other {} published meshes untouched ({} of them); the model's slot {} (its version {} -> {}), {} of its {} materials reloaded",
					state.MeshVersion, version, frames, translatedNow - state.Translated, importsNow - state.Imports,
					stats.Replaced - state.Stats.Replaced, stats.BlasBuilt - state.Stats.BlasBuilt,
					stats.UploadsCooked - state.Stats.UploadsCooked, state.Others.size(), untouched,
					bModelKept ? "kept" : "not kept", state.ModelVersion, modelVersion, materialsReloaded,
					state.Materials.size()));
			// The buffer's bytes back, so the copy's later runs start from the template's (which the DDC holds).
			state.MeshVersion = version;
			const FString why =
				WriteThroughAssetWriter(Engine, state.File, state.Edited, state.Original, "smoke-restore-model-buffer");
			if (!why.IsEmpty())
			{
				fail(FString::Format(
					"model reload: {}'s bytes written back through the copy's asset writer: {}", DemoReloadedBuffer,
					why));
				return;
			}
			Flush(state.File.parent_path(), "the model buffer's restore");
			state.Step = EStep::AwaitRestore;
			state.Deadline = platform::MakeDeadline(DataEditTimeoutSeconds);
			state.EditFrame = Engine.GetFrameIndex();
			return;
		}
		case EStep::AwaitRestore:
		{
			const uint32 version = assets::detail::GetContentVersion(state.MeshSlot);
			const assets::SGeometryPoolSlotState mesh = pool.GetSlotState(state.MeshSlot);
			if (version <= state.MeshVersion || !mesh.bPublished || mesh.PublishedContentVersion != version
				|| !scene.IsStreamingIdle() || !Engine.GetAssets().GetStreamableManager().IsIdle())
			{
				if (bLate)
				{
					fail(FString::Format(
						"model reload: Duck's mesh back to the template's bytes within {} s (version {} -> {}, published from {})",
						DataEditTimeoutSeconds, state.MeshVersion, version, mesh.PublishedContentVersion));
				}
				return;
			}
			Log(FString::Format(
				"  model reload: {}'s bytes written back, its mesh published again at version {} after {} frames",
				DemoReloadedBuffer, version, frames));
			done();
			return;
		}
		case EStep::Idle:
		case EStep::Done: return;
	}
}

// ---- the DCC sources on a scratch copy (asset-manager M9c, piece V; the brief's V section, verification V1, V2, V4, V5) ----

// How long a step that waits on Blender may take: more than the bridge's 60 s connect wait and one export ([101]).
constexpr double DccBlenderStepTimeoutSeconds = 180.0;
// The folder below Content/ the DCC files are saved into, and the name of the stage's manifest (Tools/Verify/DccFixtures.py).
constexpr FStringLiteral DccFolderName = "DccSmoke";
constexpr FStringLiteral DccManifestName = "dcc.json";
// How far a read-back vertex position may be from where dcc.json says a save moved it, and the rounding a position's identity
// takes (a vertex Blender exported at the same place in two exports is the same float bits; 1e-4 only folds the -0 / 0 kind).
constexpr float DccMoveTolerance = 1e-3f;
constexpr float DccPositionGrid = 1e-4f;
// The debug delay the restart step gives its request (the export waits that long in Blender before it starts), and how long
// after the request's send began (the bridge's OnBeforeSend, a few file operations before the write) the step's kill thread kills
// its process: inside the delay, so the kill meets an export in flight. The kill runs on a thread of its own, started by the hook,
// as BlenderBridgeTest's and BlenderEndToEndTest's real kills do (1 s into a 3-4 s delay): a stalled editor frame cannot move it.
constexpr uint32 DccRestartDelayMs = 3000u;
constexpr double DccRestartKillAfterSeconds = 1.0;
// The names each application's save sequence leaves beside a file, or makes on the way (§3.5.2's excludes): Photoshop's
// temporary, Krita's backup, Blender's save in progress and its numbered backup. The smoke leaves a stand-in at each name the
// sequence renames away (<name>.tmp, <name>@: an application that ended mid-save leaves one), so the excludes check meets every
// name on disk, not only the backups that stay.
constexpr const char* DccPsdNames[] = { ".tmp" };
constexpr const char* DccKritaNames[] = { "~" };
constexpr const char* DccBlendNames[] = { "@", "1" };


// One DCC file of the stage: a texture (Smoke.psd, Smoke.kra, Smoke.ora) or the .blend model, and its library.
struct SDccFile
{
	FString Name;       // "Smoke.psd"
	FString Importer;   // the importer dcc.json names ("Texture.Psd", "Model.Blender")
	bool bModel = false;
	float MeanA[4] = {};   // a texture's mean colour in A and in B (dcc.json)
	float MeanB[4] = {};
	std::vector<uint8> A;   // its bytes in A and in B
	std::vector<uint8> B;
	FString MountPath;            // /Project/DccSmoke/<Name>
	std::filesystem::path File;   // <project>/Content/DccSmoke/<Name>
	assets::SAssetId64 Id;        // its record's main asset, once registered
	assets::SGuid Guid;
	assets::HAsset Slot;   // the slot whose ContentVersion a save must raise: a texture's, the model's mesh's
	uint32 Version = 0u;
	bool bDone = false;   // the current wait is over for this file
};


// A mesh's vertex positions, each once (by its position rounded to DccPositionGrid): how the smoke tells where a save moved a
// vertex without knowing how the exporter split or ordered them.
using FPositions = std::vector<std::array<float, 3>>;

#if FRT_WITH_DEV_TOOLS
// Blender for the restart step (V5): a bridge of the step's own, whose first request waits DccRestartDelayMs in Blender before
// it exports (SToolRequest::DebugDelayMs, a dev-only field the bridge honours), installed through CExternalTools' dev seam. It
// counts the calls in it (Run, EnsureIdentity), which the seam's withdrawal reads: SetToolForTest wants no Run in flight.
class CDccDelayingBlender final : public assets::IExternalTool
{
public:
	explicit CDccDelayingBlender (const assets::SToolSettings& Settings)
	{
		assets::SBlenderLocateConfig config;
		config.ExplicitExe = Settings.BlenderExe;
		config.Processes = 1u;
		config.IdleExitSec = Settings.IdleExitSec;
		config.TimeoutSec = Settings.TimeoutSec;
		config.DdcRoot = Settings.DdcRoot;
		Inner.SetLocateConfig(std::move(config), false);
	}

	[[nodiscard]] virtual const assets::SExternalToolInfo& GetInfo () const override { return Inner.GetInfo(); }

	virtual bool Locate (assets::SToolIdentity& Out, FString& OutReason) override
	{
		return Inner.Locate(Out, OutReason);
	}

	virtual bool EnsureIdentity (assets::SToolIdentity& Out, FString& OutReason) override
	{
		const SInFlight scope(InFlight);
		return Inner.EnsureIdentity(Out, OutReason);
	}

	virtual assets::EBuildResult Run (const assets::SToolRequest& Request, assets::SToolResult& Out) override
	{
		const SInFlight scope(InFlight);
		assets::SToolRequest request = Request;
		if (bool bFirst = true; bDelayed.compare_exchange_strong(bFirst, false))
		{
			request.DebugDelayMs = DccRestartDelayMs;
		}
		return Inner.Run(request, Out);
	}

	virtual void Abort () override { Inner.Abort(); }
	virtual void Shutdown () override { Inner.Shutdown(); }
	// Calls inside this tool now (Run, EnsureIdentity).
	[[nodiscard]] uint32 GetInFlight () const { return InFlight.load(); }

	assets::CBlenderTool Inner;

private:
	struct SInFlight
	{
		explicit SInFlight (std::atomic<uint32>& InCount)
			: Count(InCount)
		{
			++Count;
		}

		~SInFlight () { --Count; }
		std::atomic<uint32>& Count;
	};


	std::atomic<bool> bDelayed { true };
	std::atomic<uint32> InFlight { 0u };
};
#endif


/**
 * What the DCC step keeps between frames ([Editor] SmokeTestDcc names the stage verify wrote: dcc.json, A/ and B/ with the
 * texture files, and Blend/ with make_fixtures.py's .blend files when Blender was found). File-scope, as the other steps'
 * state: one smoke test runs in a process. One state a frame, after the model reload and before the texture edits, with the
 * copy's watcher on (nothing else writes the copy meanwhile):
 *	1. Add: the A files written into Content/DccSmoke/ as a DCC's first save writes them (plain writes, no rename);
 *	2. Registered: each file a record of its importer with a meta (after META001's delay), the .blend Analyzed with its labels
 *	   (it went through LabelsPending: the host's resolver exported it);
 *	3. Loaded: each file's main asset requested by id through the manager (no world draws them), Ready, and read back - a
 *	   texture's mean colour against dcc.json's A, the model's mesh against dcc.json's blender.a (its distinct positions'
 *	   count, and its bounds within boundsTolerance: what make_fixtures.py's scene exports, DccFixtures.py says how), its
 *	   positions kept (every later read-back of the model has that count and those bounds too);
 *	4. Saved: each file's B through its application's sequence - .psd written to <name>.tmp and renamed over it (Photoshop's,
 *	   not measured), .kra and .ora Krita's (a copy to <name>~, the file deleted, the new bytes in two halves 50 ms apart),
 *	   .blend Blender's (<name>@ written, the file renamed to <name>1, <name>@ renamed over it);
 *	5. Updated: each file's slot's ContentVersion rose and its read-back is B's - a texture's mean colour dcc.json's B, the
 *	   model's mesh moved (a position moved from A's, by at most dcc.json's modelMove: the export's Subdivision spreads the
 *	   panel vertex's move) - its GUID unchanged ("dcc reloaded: ..."); then, the registry idle, no record and no RULE002 for
 *	   any name its save sequence makes (DccPsdNames, DccKritaNames, DccBlendNames), every one of them on disk ("dcc
 *	   excludes: ...": the backups stay, and a stand-in is left at each name the sequence renamed away);
 *	7. Library (V4): SmokeLib.blend saved as its B through Blender's sequence: the model's mesh updates, one position moved by
 *	   dcc.json's libraryMove ("dcc library: ...");
 *	6. Restart (V5, after 7 - see below): Blender installed through the dev seam (CExternalTools::SetToolForTest) as a bridge of
 *	   the step's own whose first request waits DccRestartDelayMs in Blender, Smoke.blend saved back as A; when that request's
 *	   send begins (the bridge's OnBeforeSend hook) a kill thread starts, which DccRestartKillAfterSeconds later kills the
 *	   bridge's processes - exactly 1 - and the request is retried once in a fresh process (retries exactly 1): the model's
 *	   mesh updates to A's read-back but for the library's moved vertex ("dcc restart: killed 1, started <a> -> <b>, retries
 *	   <c>"). The seam is withdrawn after it (WithdrawDccSeam). It runs after the library step because a save back to A alone
 *	   is a DDC hit of step 1's export (the same source and the same library), which exports nothing to kill; with the
 *	   library's B it is a new export;
 *	8. Unavailable (V2): CExternalTools::Reconfigure with BlenderExe=<copy>/Local/NoBlender/blender.exe (never created): the
 *	   stage's availability watch re-analyzes the .blend records (the registry's Analyzed counter rises by their count):
 *	   Smoke.blend ImporterUnavailable with IMP010, its GUID and meta kept; its model, held through the change (its reload
 *	   fails and keeps the old payload, so the slot is marked changed), let go until its slot is freed and requested again:
 *	   the Failed placeholder with that IMP010; the settings restored with Reconfigure, the .blend records analyzed again
 *	   (exactly their count) and the model Ready with exactly the read-back it had before the step ("dcc unavailable: ...");
 *	   then the .blend saves' names checked as in 5 ("dcc excludes of the .blend saves: ...": SmokeLib.blend's and the
 *	   restart's included);
 *	9. Clean-up: the folder deleted, its records and metas gone, the watcher off ("dcc clean-up: ...").
 * Without a .blend part in dcc.json (Blender not found) the .blend files and steps 6-8 are left out: "skip  dcc: the .blend
 * steps: Blender not found (I29)". A texture waits at most TextureStepTimeoutSeconds, also in a step that waits on Blender too
 * (which waits DccBlenderStepTimeoutSeconds for the model); a timeout names the files still waited for and the state of the
 * bridge that serves Blender then (DescribeDccBridge: the code list's, or the restart step's own). A refused rename is retried
 * three times, 100 ms apart, and the line says so. Every way out of the step - a failure, a close mid-step - withdraws the
 * seam (WithdrawDccSeam) and gives Blender's settings back when the Unavailable step changed them.
 */
struct SDccSmoke
{
	enum class EStep : uint8
	{
		Idle, AwaitOthers,
		AwaitRegistered, AwaitLoaded, AwaitUpdated, AwaitLibrary,
		AwaitRestartSent, AwaitRestart, AwaitUnavailable, AwaitFreed, AwaitFailed, AwaitAvailable, AwaitCleanUp,
		Done,
	};

	EStep Step = EStep::Idle;
	uint64 Deadline = 0u;
	uint64 StepFrame = 0u;
	std::filesystem::path Stage;
	std::filesystem::path Folder;
	std::vector<SDccFile> Files;
	bool bBlender = false;   // dcc.json has a .blend part
	FString Version;         // Blender's, as dcc.json names it
	float Tolerance = 0.02f;
	float ModelMove = 0.1f;
	float LibraryMove = 0.25f;
	std::vector<std::filesystem::path> Companions;   // the model's own PNGs: Blend/textures/... below the stage, copied with it
	SDccFile Library;                                // SmokeLib.blend (A and B), never requested itself
	FPositions PositionsA;                           // the model's mesh's positions at its A load, after its B save, after the library's
	FPositions PositionsB;
	FPositions PositionsLibrary;
	FPositions PositionsLast;          // before the Unavailable step: the restart's (the library's without the dev seams)
	uint32 Vertices[2] = { 0u, 0u };   // its vertex count at A and at B (printed, not asserted: the exporter's split)
	// The model's A export as dcc.json's blender.a says it (DccFixtures.py, from make_fixtures.py's scene and frt_export.py's
	// defaults): its distinct positions, and its bounds within BoundsTolerance. Every read-back of the model keeps them.
	uint32 ExpectedPositions = 0u;
	float BoundsMin[3] = {};
	float BoundsMax[3] = {};
	float BoundsTolerance = 0.0f;
	uint64 StepStart = 0u;   // platform::ReadTimestamp ticks at the step's start (a texture's own deadline)
	assets::CStreamableHandle Request;
	bool bWatching = false;
	uint32 RenameRetries = 0u;   // refused renames retried (the %TEMP% refusal's sequence)
	// The restart (V5).
#if FRT_WITH_DEV_TOOLS
	std::unique_ptr<CDccDelayingBlender> Delaying;
	assets::CBlenderTool* DelayingInner = nullptr;
#endif
	std::atomic<uint64> SentAt { 0u };   // platform::ReadTimestamp ticks when the request's send began (OnBeforeSend); 0: not yet
	std::mutex KillerMutex;              // Killer's and bKillerArmed's: the hook starts it on the bridge's thread, the step joins it
	std::thread Killer;                  // kills the seam bridge's processes DccRestartKillAfterSeconds after SentAt
	// The hook starts Killer only while set: from the seam's setup until WithdrawDccSeam, which clears it under KillerMutex, so
	// a worker that ran the hook up to its lock while the seam was withdrawn starts no thread on a withdrawn seam.
	bool bKillerArmed = false;
	std::atomic<bool> bKillDone { false };
	std::atomic<uint32> KilledByThread { 0u };
	std::atomic<uint64> StartsBeforeKill { 0u };
	uint32 Killed = 0u;
	uint64 StartsAtKill = 0u;
	// The GpuTextures pool before the step: its distinct claims and publications, which the step's textures raise (FRT.bat verify
	// adds the difference to what the copy's exit line must show), and its residency, which the clean-up waits to come back to.
	assets::STexturePoolStats PoolBefore;
	// The Unavailable step (V2).
	assets::SToolSettings Saved;
	bool bReconfigured = false;   // Blender's setting names the missing file: Saved is given back on every way out
	uint64 AnalyzedBefore = 0u;
	uint32 BlendRecords = 0u;
};


SDccSmoke& GetDccSmoke ()
{
	static SDccSmoke state;
	return state;
}

bool AreDccStepsPending ()
{
	const SDccSmoke& state = GetDccSmoke();
	return state.Step != SDccSmoke::EStep::Idle && state.Step != SDccSmoke::EStep::Done;
}

#if FRT_WITH_DEV_TOOLS
/**
 * The restart step's Blender out of the seam: its kill thread joined, the bridge hooks reset, the seam withdrawn (no request
 * picks it from then on). CExternalTools::SetToolForTest wants the tool to outlive the seam and no Run in flight: with bSettled
 * (the step passed: nothing loads and nothing builds) and nothing in it, it is shut down and deleted; otherwise - a failure or
 * a close mid-step, when a worker may be inside its Run, or between picking it and entering it, for up to the bridge's 600 s
 * timeout - it is aborted (every Run in it returns Cancelled at once, its serving process killed) and left alive, never
 * deleted, so no worker meets freed memory: a small leak, on a failing run only. Returns a note for the log when it was left.
 */
FString WithdrawDccSeam (SDccSmoke& State, bool bSettled)
{
	std::thread killer;
	{
		const std::lock_guard lock(State.KillerMutex);
		State.bKillerArmed = false;   // a hook past its send check starts nothing from now on
		killer = std::move(State.Killer);
	}
	if (killer.joinable())
	{
		killer.join();
	}
	if (!State.Delaying)
	{
		return FString();
	}
	assets::ResetToolBridgeTestHooks();
	assets::CExternalTools::Get().SetToolForTest(nullptr);
	State.DelayingInner = nullptr;
	if (bSettled && State.Delaying->GetInFlight() == 0u)
	{
		State.Delaying->Shutdown();
		State.Delaying.reset();
		return FString();
	}
	const uint32 inFlight = State.Delaying->GetInFlight();
	State.Delaying->Abort();
	(void)State.Delaying.release();   // left alive on purpose (see above)
	return FString::Format(
		"  dcc: the restart step's Blender withdrawn from the seam, aborted and left alive ({} call(s) in it then): a worker "
		"may still be in its Run",
		inFlight);
}
#endif

// Every way out of the DCC step: the seam withdrawn (WithdrawDccSeam, as on a failure) and Blender's setting given back when the
// Unavailable step changed it. Returns the log's lines (none when there was nothing to undo).
std::vector<FString> UndoDccChanges (SDccSmoke& State)
{
	std::vector<FString> notes;
#if FRT_WITH_DEV_TOOLS
	if (FString note = WithdrawDccSeam(State, false); !note.IsEmpty())
	{
		notes.push_back(std::move(note));
	}
#endif
	if (State.bReconfigured)
	{
		State.bReconfigured = false;
		assets::CExternalTools::Get().Reconfigure(State.Saved);
		notes.push_back(FString::Format(
			"  dcc: Blender's settings given back (the Unavailable step had named {})",
			FString::FromPath(paths::GetProjectDir() / "Local" / "NoBlender" / "blender.exe")));
	}
	return notes;
}

// The positions of Mesh's vertices, each once (rounded to DccPositionGrid), sorted.
FPositions CollectPositions (const graphics::SMesh& Mesh)
{
	std::vector<std::array<int64, 3>> keys;
	keys.reserve(Mesh.Vertices.size());
	for (const graphics::SVertex& vertex : Mesh.Vertices)
	{
		keys.push_back({
			static_cast<int64>(std::llround(vertex.Position.x / DccPositionGrid)),
			static_cast<int64>(std::llround(vertex.Position.y / DccPositionGrid)),
			static_cast<int64>(std::llround(vertex.Position.z / DccPositionGrid))
		});
	}
	std::sort(keys.begin(), keys.end());
	keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
	FPositions out;
	out.reserve(keys.size());
	for (const std::array<int64, 3>& key : keys)
	{
		out.push_back({
			static_cast<float>(key[0]) * DccPositionGrid, static_cast<float>(key[1]) * DccPositionGrid,
			static_cast<float>(key[2]) * DccPositionGrid
		});
	}
	return out;
}


// Where After's positions moved from Before's: how many of After's are not Before's, and the largest distance from one of them
// to the nearest of Before's that After no longer has (0 when none moved). Coordinates and axes do not matter, only distances.
struct SDccMove
{
	uint32 Moved = 0u;
	float Largest = 0.0f;
};


SDccMove ComparePositions (const FPositions& Before, const FPositions& After)
{
	const auto has = [] (const FPositions& Set, const std::array<float, 3>& Position)
	{
		return std::binary_search(Set.begin(), Set.end(), Position);
	};
	FPositions gone;
	for (const std::array<float, 3>& position : Before)
	{
		if (!has(After, position))
		{
			gone.push_back(position);
		}
	}
	SDccMove move;
	for (const std::array<float, 3>& position : After)
	{
		if (has(Before, position))
		{
			continue;
		}
		++move.Moved;
		float nearest = std::numeric_limits<float>::max();
		for (const std::array<float, 3>& old : gone)
		{
			const float dx = position[0] - old[0];
			const float dy = position[1] - old[1];
			const float dz = position[2] - old[2];
			nearest = (std::min)(nearest, std::sqrt(dx * dx + dy * dy + dz * dz));
		}
		move.Largest = (std::max)(move.Largest, gone.empty() ? 0.0f : nearest);
	}
	return move;
}

// Bytes written to File plainly (no temporary name, no rename), as a DCC's first save writes it; empty when written, else why not.
FString WriteDccBytes (const std::filesystem::path& File, std::span<const uint8> Bytes)
{
	std::error_code ec;
	std::filesystem::create_directories(File.parent_path(), ec);
	std::ofstream out(File, std::ios::binary | std::ios::trunc);
	out.write(reinterpret_cast<const char*>(Bytes.data()), static_cast<std::streamsize>(Bytes.size()));
	out.close();
	return out ? FString() : FString::Format("{} could not be written", FString::FromPath(File));
}

// From renamed over To, replacing it, as the applications' saves rename; a refused rename (the %TEMP% refusal: access denied,
// a sharing violation) is tried again three times, 100 ms apart, counted in Retries. Empty when renamed, else why not.
FString RenameDccFile (const std::filesystem::path& From, const std::filesystem::path& To, uint32& Retries)
{
	std::error_code ec;
	for (uint32 attempt = 0u; attempt < 4u; ++attempt)
	{
		ec.clear();
		std::filesystem::rename(From, To, ec);
		if (!ec)
		{
			return FString();
		}
		if (ec != std::errc::permission_denied || attempt == 3u)
		{
			break;
		}
		++Retries;
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	return FString::Format(
		"{} could not be renamed over {}: {}{}", FString::FromPath(From), FString::FromPath(To),
		FString::FromUtf8Lossy(ec.message()),
		ec == std::errc::permission_denied ? " (the %TEMP% refusal, four times)" : "");
}

// File saved as Bytes through its application's sequence (the brief's step 4): .psd Photoshop's (a temporary written and
// renamed over it), .kra and .ora Krita's (a backup copy, the file deleted, the bytes written in two halves 50 ms apart), .blend
// Blender's (<name>@ written, the file renamed to <name>1, <name>@ renamed over it). Empty when saved, else why not.
FString SaveDccFile (const std::filesystem::path& File, std::span<const uint8> Bytes, uint32& Retries)
{
	const FString extension = FString::FromPath(File.extension()).ToLower();
	const auto sibling = [&File] (const char* Suffix)
	{
		std::filesystem::path path = File;
		path += Suffix;
		return path;
	};
	std::error_code ec;
	if (extension == ".psd")
	{
		const std::filesystem::path temporary = sibling(".tmp");
		if (FString why = WriteDccBytes(temporary, Bytes); !why.IsEmpty())
		{
			return why;
		}
		return RenameDccFile(temporary, File, Retries);
	}
	if (extension == ".kra" || extension == ".ora")
	{
		std::filesystem::copy_file(File, sibling("~"), std::filesystem::copy_options::overwrite_existing, ec);
		if (ec)
		{
			return FString::Format(
				"its backup copy {}~ could not be made: {}", FString::FromPath(File.filename()),
				FString::FromUtf8Lossy(ec.message()));
		}
		std::filesystem::remove(File, ec);
		const size_t half = Bytes.size() / 2u;
		std::ofstream out(File, std::ios::binary | std::ios::trunc);
		out.write(reinterpret_cast<const char*>(Bytes.data()), static_cast<std::streamsize>(half));
		out.flush();
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		out.write(
			reinterpret_cast<const char*>(Bytes.data() + half), static_cast<std::streamsize>(Bytes.size() - half));
		out.close();
		return out ? FString() : FString::Format("{} could not be written", FString::FromPath(File));
	}
	const std::filesystem::path written = sibling("@");
	if (FString why = WriteDccBytes(written, Bytes); !why.IsEmpty())
	{
		return why;
	}
	if (FString why = RenameDccFile(File, sibling("1"), Retries); !why.IsEmpty())
	{
		return why;
	}
	return RenameDccFile(written, File, Retries);
}

std::optional<std::vector<uint8>> ReadDccFile (const std::filesystem::path& File)
{
	return platform::ReadFileBytesUncached(File);
}

// The stage's dcc.json into State (its texture files' A and B, the .blend part); empty when read, else why not.
FString ReadDccManifest (SDccSmoke& State)
{
	const std::optional<std::vector<uint8>> bytes = ReadDccFile(State.Stage / DccManifestName.ToPath());
	if (!bytes.has_value())
	{
		return FString::Format("{} cannot be read", FString::FromPath(State.Stage / DccManifestName.ToPath()));
	}
	reflect::CDataTree tree;
	SDiagnostic error;
	if (!reflect::ParseJson(
		FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())), tree, &error))
	{
		return FString::Format("{} does not parse: {}", DccManifestName, error.Message);
	}
	const reflect::HDataNode root = tree.GetRoot();
	State.Tolerance = static_cast<float>(root.FindChild("tolerance").AsDouble().value_or(0.02));
	const reflect::HDataNode textures = root.FindChild("textures");
	const auto readMean = [] (reflect::HDataNode Node, float (&Out)[4])
	{
		for (uint32 i = 0u; i < 4u; ++i)
		{
			Out[i] = static_cast<float>(Node.GetValue(i).AsDouble().value_or(-1.0));
		}
	};
	for (uint32 i = 0u; i < textures.GetCount(); ++i)
	{
		const reflect::HDataNode entry = textures.GetValue(i);
		SDccFile& file = State.Files.emplace_back();
		file.Name = FString(entry.FindChild("file").AsText().value_or(""));
		file.Importer = FString(entry.FindChild("importer").AsText().value_or(""));
		readMean(entry.FindChild("a"), file.MeanA);
		readMean(entry.FindChild("b"), file.MeanB);
		const std::optional<std::vector<uint8>> a = ReadDccFile(State.Stage / "A" / file.Name.ToPath());
		const std::optional<std::vector<uint8>> b = ReadDccFile(State.Stage / "B" / file.Name.ToPath());
		if (file.Name.IsEmpty() || !a.has_value() || !b.has_value())
		{
			return FString::Format("{}'s texture {} has no A and B below the stage", DccManifestName, i);
		}
		file.A = *a;
		file.B = *b;
	}
	const reflect::HDataNode blender = root.FindChild("blender");
	State.bBlender = blender.IsValid() && blender.IsMap();
	if (!State.bBlender)
	{
		return FString();
	}
	const std::filesystem::path dir =
		State.Stage / FString(blender.FindChild("dir").AsText().value_or("Blend")).ToPath();
	State.Version = FString(blender.FindChild("version").AsText().value_or(""));
	const reflect::HDataNode b = blender.FindChild("b");
	State.ModelMove = static_cast<float>(b.FindChild("modelMove").AsDouble().value_or(0.0));
	State.LibraryMove = static_cast<float>(b.FindChild("libraryMove").AsDouble().value_or(0.0));
	// The A export's shape (DccFixtures.blender_manifest's "a").
	const reflect::HDataNode a = blender.FindChild("a");
	State.ExpectedPositions = static_cast<uint32>(a.FindChild("positions").AsDouble().value_or(0.0));
	State.BoundsTolerance = static_cast<float>(a.FindChild("boundsTolerance").AsDouble().value_or(0.0));
	for (uint32 i = 0u; i < 3u; ++i)
	{
		State.BoundsMin[i] = static_cast<float>(a.FindChild("boundsMin").GetValue(i).AsDouble().value_or(0.0));
		State.BoundsMax[i] = static_cast<float>(a.FindChild("boundsMax").GetValue(i).AsDouble().value_or(0.0));
	}
	if (State.ExpectedPositions == 0u || State.BoundsTolerance <= 0.0f)
	{
		return FString::Format(
			"{}'s blender.a names no positions count and bounds tolerance for the model's A export", DccManifestName);
	}
	const auto read = [&] (SDccFile& Out, FStringView Name, FStringView BPath) -> bool
	{
		Out.Name = FString(Name);
		Out.Importer = "Model.Blender";
		Out.bModel = true;
		const std::optional<std::vector<uint8>> aBytes = ReadDccFile(dir / Name.ToPath());
		const std::optional<std::vector<uint8>> bBytes = ReadDccFile(dir / BPath.ToPath());
		if (!aBytes.has_value() || !bBytes.has_value())
		{
			return false;
		}
		Out.A = *aBytes;
		Out.B = *bBytes;
		return true;
	};
	SDccFile model;
	if (!read(model, blender.FindChild("model").AsText().value_or(""), b.FindChild("model").AsText().value_or(""))
		|| !read(
			State.Library, blender.FindChild("library").AsText().value_or(""),
			b.FindChild("library").AsText().value_or("")))
	{
		return FString::Format("{}'s .blend files are not all below {}", DccManifestName, FString::FromPath(dir));
	}
	State.Files.push_back(std::move(model));
	const reflect::HDataNode files = blender.FindChild("files");
	for (uint32 i = 0u; i < files.GetCount(); ++i)
	{
		const FStringView relative = files.GetValue(i).AsText().value_or("");
		if (!relative.EndsWith(".blend"))
		{
			State.Companions.push_back(dir / relative.ToPath());
		}
	}
	return FString();
}

// The record of File's mount path, when it has one.
std::optional<assets::SStoredFile> FindDccRecord (CEngine& Engine, FStringView MountPath)
{
	const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	return registry != nullptr ? assets::FindStoredFile(registry->Live(), MountPath) : std::nullopt;
}

// The state of the bridge that serves Blender now, as a timeout's line names it ([101]): Blender located (its status), then
// that bridge's starts, exports, retries and kills - the code list's, or while the restart step's seam is in, the step's own
// (CExternalTools' counters are the code list's alone), with its running processes and whether its request's send began.
FString DescribeDccBridge ()
{
	const assets::SToolStatus status = assets::CExternalTools::Get().GetStatus("Blender");
	assets::SExternalToolCounters counters = assets::CExternalTools::Get().GetCounters();
	FString which = "the code list's bridge";
#if FRT_WITH_DEV_TOOLS
	const SDccSmoke& state = GetDccSmoke();
	if (state.DelayingInner != nullptr)
	{
		const uint64 locates = counters.Locates;
		counters = state.DelayingInner->GetBridge().GetCounters();
		counters.Locates = locates;
		FString ids;
		for (const uint32 id : state.DelayingInner->GetBridge().GetProcessIds())
		{
			ids += FString::Format("{}{}", ids.IsEmpty() ? "" : " ", id);
		}
		which = FString::Format(
			"the restart step's own bridge (processes [{}], its request's send {})", ids,
			state.SentAt.load() != 0u ? "begun" : "not begun");
	}
#endif
	return FString::Format(
		"Blender {}{}; located {}; {}: started {}, start failures {}, exports {}, retries {}, kills {}, timeouts {}",
		status.bAvailable ? "available at " : "unavailable: ",
		status.bAvailable ? status.Exe : assets::DescribeToolUnavailable(status), counters.Locates, which,
		counters.Starts, counters.StartFailures, counters.Exports, counters.Retries, counters.Kills, counters.Timeouts);
}

// The mesh payload of Model's slot (a frt.Model): its mesh handle's payload, when both are Ready.
const graphics::SMesh* GetDccMesh (assets::HAsset Model, assets::HAsset* OutMeshSlot = nullptr)
{
	const auto* model = assets::detail::IsReady(Model)
		? static_cast<const graphics::SRenderModel*>(assets::detail::GetPayload(Model))
		: nullptr;
	const assets::HAsset mesh = model != nullptr ? model->Mesh.Handle : assets::HAsset {};
	if (OutMeshSlot != nullptr)
	{
		*OutMeshSlot = mesh;
	}
	return mesh.IsValid() && assets::detail::IsReady(mesh)
		? static_cast<const graphics::SMesh*>(assets::detail::GetPayload(mesh))
		: nullptr;
}

FString DescribeMesh (const graphics::SMesh& Mesh)
{
	return FString::Format(
		"{} vertices, bounds ({:.3f}, {:.3f}, {:.3f}) .. ({:.3f}, {:.3f}, {:.3f})", Mesh.Vertices.size(),
		Mesh.BoundsMin.x, Mesh.BoundsMin.y, Mesh.BoundsMin.z, Mesh.BoundsMax.x, Mesh.BoundsMax.y, Mesh.BoundsMax.z);
}

// Whether Mesh (its distinct Positions) has the model's A shape (dcc.json's blender.a): that many distinct positions, its
// bounds within the tolerance. Out: the words for the line.
bool HasDccShape (const SDccSmoke& State, const graphics::SMesh& Mesh, const FPositions& Positions, FString& Out)
{
	const float min[3] = { Mesh.BoundsMin.x, Mesh.BoundsMin.y, Mesh.BoundsMin.z };
	const float max[3] = { Mesh.BoundsMax.x, Mesh.BoundsMax.y, Mesh.BoundsMax.z };
	bool bBounds = true;
	for (uint32 i = 0u; i < 3u; ++i)
	{
		bBounds = bBounds && std::abs(min[i] - State.BoundsMin[i]) <= State.BoundsTolerance
			&& std::abs(max[i] - State.BoundsMax[i]) <= State.BoundsTolerance;
	}
	const bool bCount = Positions.size() == State.ExpectedPositions;
	Out = FString::Format(
		"{} distinct position(s) (dcc.json's {}), bounds {} dcc.json's ({:.3f}, {:.3f}, {:.3f}) .. ({:.3f}, {:.3f}, {:.3f}) within {}",
		Positions.size(), State.ExpectedPositions, bBounds ? "at" : "NOT at", State.BoundsMin[0], State.BoundsMin[1],
		State.BoundsMin[2], State.BoundsMax[0], State.BoundsMax[1], State.BoundsMax[2], State.BoundsTolerance);
	return bCount && bBounds;
}

// The names File's save sequence makes beside it (DccPsdNames, DccKritaNames, DccBlendNames).
std::span<const char* const> GetDccSaveNames (const std::filesystem::path& File)
{
	const FString extension = FString::FromPath(File.extension()).ToLower();
	if (extension == ".psd")
	{
		return DccPsdNames;
	}
	if (extension == ".kra" || extension == ".ora")
	{
		return DccKritaNames;
	}
	return DccBlendNames;
}

// A stand-in left at each name File's save sequence renamed away (Photoshop's <name>.tmp, Blender's <name>@), as an application
// that ended mid-save leaves one: Bytes written plainly. Empty when written, else why not.
FString LeaveDccStandIns (const std::filesystem::path& File, std::span<const uint8> Bytes)
{
	for (const char* suffix : GetDccSaveNames(File))
	{
		if (const FStringView name(suffix); !name.Equals(".tmp") && !name.Equals("@"))
		{
			continue;   // a backup the sequence leaves itself
		}
		std::filesystem::path standIn = File;
		standIn += suffix;
		if (FString why = WriteDccBytes(standIn, Bytes); !why.IsEmpty())
		{
			return why;
		}
	}
	return FString();
}


// The excludes (§3.5.2) over Files' save names: those with a record or an unclaimed file's RULE002 (Found), how many names were
// looked at and how many of them are on disk.
struct SDccExcludes
{
	FString Found;
	uint32 Names = 0u;
	uint32 OnDisk = 0u;
};


bool NearMean (const float (&Mean)[4], const float (&Expected)[4], float Tolerance)
{
	for (uint32 i = 0u; i < 4u; ++i)
	{
		if (std::abs(Mean[i] - Expected[i]) > Tolerance)
		{
			return false;
		}
	}
	return true;
}

void UpdateDccSmoke (
	CEngine& Engine,
	bool bOthersPending,
	TFunctionRef<void(bool, FStringView)> Check,
	TFunctionRef<void(FStringView)> Log,
	TFunctionRef<void(const std::filesystem::path&, FStringView)> Flush,
	TFunctionRef<void(bool)> Watch)
{
	using EStep = SDccSmoke::EStep;
	SDccSmoke& state = GetDccSmoke();
	if (state.Step == EStep::Idle || state.Step == EStep::Done)
	{
		return;
	}
	assets::CAssetRegistry* const registry = Engine.GetAssetRegistry();
	assets::CStreamableManager& manager = Engine.GetAssets().GetStreamableManager();
	const bool bLate = platform::ReadTimestamp() >= state.Deadline;
	const uint64 frames = Engine.GetFrameIndex() - state.StepFrame;
	const auto timeout = [&state] { return state.bBlender ? DccBlenderStepTimeoutSeconds : TextureStepTimeoutSeconds; };
	// Nothing loads and nothing builds: no export in flight (SmokeLib.blend's own export, which nothing waits for, included), as
	// the tool seam may change only then.
	const auto settled = [&] ()
	{
		const CAssetStage* stage = Engine.GetAssetStage();
		const assets::CBuildService* service = stage != nullptr ? stage->GetBuildService() : nullptr;
		return manager.IsIdle() && (service == nullptr || service->IsIdle());
	};
	const auto next = [&] (EStep Step, double Seconds)
	{
		state.Step = Step;
		state.Deadline = platform::MakeDeadline(Seconds);
		state.StepFrame = Engine.GetFrameIndex();
		state.StepStart = platform::ReadTimestamp();
		// The library's, the restart's and the second load's waits are the model's alone.
		const bool bModelOnly =
			Step == EStep::AwaitLibrary || Step == EStep::AwaitRestart || Step == EStep::AwaitAvailable;
		for (SDccFile& file : state.Files)
		{
			file.bDone = bModelOnly && !file.bModel;
		}
	};
	const auto done = [&] ()
	{
		state.Request.Release();
		// A failure's way out: the restart step's seam withdrawn, Blender's setting given back (UndoDccChanges).
		for (const FString& note : UndoDccChanges(state))
		{
			Log(note);
		}
		if (state.bWatching)
		{
			state.bWatching = false;
			Watch(false);
		}
		state.Step = EStep::Done;
	};
	const auto fail = [&] (FStringView What)
	{
		Check(false, What);
		// The folder goes, so the copy's later runs and its owner restart see the template's content alone.
		std::error_code ec;
		std::filesystem::remove_all(state.Folder, ec);
		done();
	};
	const auto pending = [&] (FStringView What, double Seconds)
	{
		FString names;
		for (const SDccFile& file : state.Files)
		{
			if (!file.bDone)
			{
				// Each file still waited for, with its slot's state and version against the one the step waits past.
				const assets::HAsset slot =
					file.Id.IsValid() ? assets::detail::FindResident(file.Id) : assets::HAsset {};
				const std::optional<assets::SStoredFile> stored = FindDccRecord(Engine, file.MountPath);
				assets::SAssetData data;
				const bool bRecord =
					stored.has_value() && stored->Record.IsValid() && registry->Live().GetRecord(stored->Record, data);
				const std::optional<assets::SCatalogEntry> entry =
					file.Id.IsValid() ? manager.GetCatalog().Find(file.Id) : std::nullopt;
				std::filesystem::path meta = file.File;
				meta += ".meta";
				names += FString::Format(
					"{}{} (record {}{}, catalog {}, slot {}, version {} past {})", names.IsEmpty() ? "" : ", ",
					file.Name, stored.has_value() ? static_cast<uint32>(stored->ImportStatus) : 0u,
					bRecord && data.Id64 != file.Id
						? FString::Format(
							" under another id: GUID {} "
							"(sub {}), the meta's {}; registered as {}",
							data.Id.Guid.ToString(), data.Id.SubId, ReadFileText(meta).Left(60), file.Guid.ToString())
						: FString(),
					entry.has_value() ? static_cast<uint32>(entry->AssetType) : 99u,
					slot.IsValid() ? static_cast<uint32>(assets::detail::GetState(slot)) : 99u,
					slot.IsValid() ? assets::detail::GetContentVersion(slot) : 0u, file.Version);
			}
		}
		return FString::Format(
			"{} within {} s, still waiting for {}; the manager {}{}", What, Seconds,
			names.IsEmpty() ? FString("nothing") : names, manager.IsIdle() ? "idle" : "busy",
			state.bBlender ? "; " + DescribeDccBridge() : FString());
	};
	// A texture's own deadline in a step that waits on Blender too (the brief: every .psd/.kra/.ora step has
	// TextureStepTimeoutSeconds; the step's DccBlenderStepTimeoutSeconds is the model's): true after failing the step.
	const auto textureLate = [&] (FStringView What, double Seconds)
	{
		if (!state.bBlender || platform::TimestampToSeconds(platform::ReadTimestamp() - state.StepStart) < Seconds)
		{
			return false;
		}
		const bool bTextureLeft = std::any_of(
			state.Files.begin(), state.Files.end(), [] (const SDccFile& File) { return !File.bModel && !File.bDone; });
		if (bTextureLeft)
		{
			fail(pending(What, Seconds));
		}
		return bTextureLeft;
	};
	// The excludes (§3.5.2) over Files' save names (GetDccSaveNames): a record or a RULE002 at any of them, and how many are on
	// disk - all of them, as the backups stay and the smoke leaves a stand-in at each name a sequence renamed away.
	const auto checkExcludes = [&] (std::span<const SDccFile* const> Files)
	{
		SDccExcludes out;
		for (const SDccFile* file : Files)
		{
			for (const char* suffix : GetDccSaveNames(file->File))
			{
				const FString path = file->MountPath + suffix;
				++out.Names;
				if (FindDccRecord(Engine, path).has_value())
				{
					out.Found += FString::Format(" {} (a record)", path);
				}
				registry->Live().ForEachDiagnosticAt(
					path.View(), [&] (assets::EProblemSource, const SDiagnostic& Problem)
				{
					out.Found += Problem.Code == assets::Rule002 ? FString::Format(" {} (RULE002)", path) : FString();
				});
				std::filesystem::path onDisk = file->File;
				onDisk += suffix;
				std::error_code ec;
				out.OnDisk += std::filesystem::exists(onDisk, ec) ? 1u : 0u;
			}
		}
		return out;
	};
	// A save of every file in Files as Bytes (each its application's sequence), Flushed; false after a failure.
	const auto saveAll = [&] (bool bB) -> bool
	{
		for (SDccFile& file : state.Files)
		{
			const std::vector<uint8>& bytes = bB ? file.B : file.A;
			FString why = SaveDccFile(file.File, bytes, state.RenameRetries);
			why = why.IsEmpty() ? LeaveDccStandIns(file.File, bytes) : why;
			if (!why.IsEmpty())
			{
				fail(FString::Format("dcc: {} saved as {}: {}", file.MountPath, bB ? "B" : "A", why));
				return false;
			}
		}
		Flush(state.Folder, "the DCC saves and their stand-ins");
		return true;
	};

	switch (state.Step)
	{
		case EStep::AwaitOthers:
		{
			if (bOthersPending || !manager.IsIdle())
			{
				if (bLate)
				{
					fail("dcc: the DCC step starts once the other file edits are done and the asset manager is idle");
				}
				return;
			}
			if (FString why = ReadDccManifest(state); !why.IsEmpty())
			{
				fail(FString::Format("dcc: the stage {}: {}", FString::FromPath(state.Stage), why));
				return;
			}
			state.Folder = paths::GetProjectContentDir() / DccFolderName.ToPath();
			state.PoolBefore = GetTexturePool(Engine).GetStats();
			std::error_code ec;
			std::filesystem::remove_all(state.Folder, ec);
			state.bWatching = true;
			Watch(true);
			// 1. Add: the A files written as a first save writes them, the model's own PNGs beside it (textures/), its library too.
			for (SDccFile& file : state.Files)
			{
				file.MountPath = FString::Format("/Project/{}/{}", DccFolderName, file.Name);
				file.File = state.Folder / file.Name.ToPath();
			}
			state.Library.MountPath = FString::Format("/Project/{}/{}", DccFolderName, state.Library.Name);
			state.Library.File = state.Folder / state.Library.Name.ToPath();
			FString why;
			for (const SDccFile& file : state.Files)
			{
				why = why.IsEmpty() ? WriteDccBytes(file.File, file.A) : why;
			}
			if (state.bBlender)
			{
				why = why.IsEmpty() ? WriteDccBytes(state.Library.File, state.Library.A) : why;
				for (const std::filesystem::path& companion : state.Companions)
				{
					const std::optional<std::vector<uint8>> bytes = ReadDccFile(companion);
					const std::filesystem::path target = state.Folder / "textures" / companion.filename();
					why = !why.IsEmpty() ? why
						: bytes.has_value() ? WriteDccBytes(target, *bytes)
						: FString::Format("{} cannot be read", FString::FromPath(companion));
				}
			}
			else
			{
				Log("  skip  dcc: the .blend steps: Blender not found (I29): the stage's dcc.json has no .blend part");
			}
			if (!why.IsEmpty())
			{
				fail(FString::Format("dcc: the A files written into Content/{}: {}", DccFolderName, why));
				return;
			}
			Flush(state.Folder, "the DCC files' first saves");
			next(EStep::AwaitRegistered, (std::max)(timeout(), MetaCreationTimeoutSeconds));
			return;
		}
		case EStep::AwaitRegistered:
		{
			// 2. Registered: each file a record of its importer, with its meta (the lifecycle's, after META001's delay), Analyzed -
			// the .blend with its labels, past LabelsPending (the resolver exported it).
			bool bAll = true;
			for (SDccFile& file : state.Files)
			{
				if (file.bDone)
				{
					continue;
				}
				const std::optional<assets::SStoredFile> stored = FindDccRecord(Engine, file.MountPath);
				std::error_code ec;
				std::filesystem::path meta = file.File;
				meta += ".meta";
				const bool bMeta = std::filesystem::is_regular_file(meta, ec);
				const bool bPending = stored.has_value()
					&& (stored->Flags & assets::ERecordFlags::LabelsPending) != assets::ERecordFlags::None;
				// The record's GUID the meta's (IsMetaGivenGuid): the lifecycle wrote the meta with a GUID of its own, which the record takes
				// once the watcher told the registry of the meta - before that it has its provisional id, and a load of that id would be
				// the slot of an asset that goes away.
				if (!stored.has_value() || !stored->Record.IsValid() || stored->Importer != file.Importer.View()
					|| !bMeta || stored->ImportStatus != assets::EImportStatus::Analyzed || bPending
					|| !assets::IsMetaGivenGuid(stored->MetaState, stored->Guid, file.MountPath))
				{
					bAll = false;
					continue;
				}
				assets::SAssetData data;
				(void)registry->Live().GetRecord(stored->Record, data);
				uint32 parts = 0u;
				registry->Live().ForEachSubEntry(stored->Record, [&parts] (assets::SRecordId) { ++parts; });
				file.Id = data.Id64;
				file.Guid = stored->Guid;
				file.bDone = true;
				Check(
					!file.bModel || parts > 0u,
					FString::Format(
						"dcc registered: {} as {}, meta {}, analyzed after {} frames{}", file.MountPath, file.Importer,
						file.Guid.ToString(), frames,
						file.bModel
							? FString::Format(", {} sub-asset(s) from its export (past LabelsPending)", parts)
							: FString()));
			}
			if (!bAll)
			{
				if (bLate)
				{
					fail(pending(
						"dcc: every DCC file registered with its importer, its meta and its analysis",
						(std::max)(timeout(), MetaCreationTimeoutSeconds)));
					return;
				}
				(void)textureLate(
					"dcc: every texture file registered with its importer, its meta and its analysis",
					(std::max)(TextureStepTimeoutSeconds, MetaCreationTimeoutSeconds));
				return;
			}
			std::vector<assets::SAssetId64> ids;
			for (const SDccFile& file : state.Files)
			{
				ids.push_back(file.Id);
			}
			// 3. Loaded: requested by id, no world draws them.
			state.Request = manager.Request(ids, assets::ELoadPriority::High);
			next(EStep::AwaitLoaded, timeout());
			return;
		}
		case EStep::AwaitLoaded:
		case EStep::AwaitUpdated:
		case EStep::AwaitLibrary:
		case EStep::AwaitRestart:
		case EStep::AwaitAvailable:
		{
			const bool bLoad = state.Step == EStep::AwaitLoaded;
			bool bAll = true;
			for (SDccFile& file : state.Files)
			{
				if (file.bDone)
				{
					continue;
				}
				const assets::HAsset slot = assets::detail::FindResident(file.Id);
				if (!slot.IsValid() || !assets::detail::IsReady(slot) || !settled())
				{
					bAll = false;
					continue;
				}
				if (!file.bModel)
				{
					const auto* texture = static_cast<const graphics::STexture*>(assets::detail::GetPayload(slot));
					const uint32 version = assets::detail::GetContentVersion(slot);
					if (texture == nullptr || (!bLoad && version <= file.Version))
					{
						bAll = false;
						continue;
					}
					const float (&expected)[4] = bLoad ? file.MeanA : file.MeanB;
					const bool bMatch = NearMean(texture->MeanColor, expected, state.Tolerance);
					const std::optional<assets::SStoredFile> stored = FindDccRecord(Engine, file.MountPath);
					const FString mean = FString::Format(
						"[{:.4f}, {:.4f}, {:.4f}, {:.4f}]", texture->MeanColor[0], texture->MeanColor[1],
						texture->MeanColor[2], texture->MeanColor[3]);
					if (bLoad)
					{
						Check(
							bMatch,
							FString::Format(
								"dcc loaded: {} mean colour {}, dcc.json's A [{:.4f}, {:.4f}, {:.4f}, {:.4f}] within {}",
								file.MountPath, mean, expected[0], expected[1], expected[2], expected[3],
								state.Tolerance));
					}
					else
					{
						Check(
							bMatch && stored.has_value() && stored->Guid == file.Guid,
							FString::Format(
								"dcc reloaded: {} version {} -> {}, after {} frames; mean "
								"colour {}, dcc.json's B [{:.4f}, {:.4f}, {:.4f}, {:.4f}]; its GUID {}",
								file.MountPath, file.Version, version, frames, mean, expected[0], expected[1],
								expected[2], expected[3],
								stored.has_value() && stored->Guid == file.Guid ? "unchanged" : "CHANGED"));
					}
					file.Slot = slot;
					file.Version = version;
					file.bDone = true;
					continue;
				}
				assets::HAsset meshSlot;
				const graphics::SMesh* mesh = GetDccMesh(slot, &meshSlot);
				const uint32 version = meshSlot.IsValid() ? assets::detail::GetContentVersion(meshSlot) : 0u;
				// A first load (A, and the model requested again once Blender is back) needs the mesh; a save needs its slot's new version.
				const bool bFresh = bLoad || state.Step == EStep::AwaitAvailable;
				// Once Blender is back, the availability watch analyzes the .blend records again before the model is judged.
				const uint64 analyzedBack = registry->GetCounters().Analyzed - state.AnalyzedBefore;
				if (mesh == nullptr || (!bFresh && (version <= file.Version || meshSlot != file.Slot))
					|| (state.Step == EStep::AwaitAvailable && analyzedBack < state.BlendRecords))
				{
					bAll = false;
					continue;
				}
				const FPositions positions = CollectPositions(*mesh);
				const std::optional<assets::SStoredFile> stored = FindDccRecord(Engine, file.MountPath);
				const bool bGuid = stored.has_value() && stored->Guid == file.Guid;
				// Every read-back of the model keeps the A export's shape (dcc.json's blender.a): no save here adds, drops or moves an
				// object out of its bounds.
				FString shape;
				const bool bShape = HasDccShape(state, *mesh, positions, shape);
				if (bLoad)
				{
					state.PositionsA = positions;
					state.Vertices[0] = static_cast<uint32>(mesh->Vertices.size());
					// Blender's version as its process said it (dcc.json's is the status's, which a cold identity cache leaves empty).
					const assets::SToolStatus blender = assets::CExternalTools::Get().GetStatus("Blender");
					Check(
						bShape,
						FString::Format(
							"dcc loaded: {} (Blender {}), its mesh {}; {} (the scene's linked cube, subdivided panel and Props "
							"collection's quad; no hidden object, no second scene's)",
							file.MountPath,
							blender.Identity.has_value() && !blender.Identity->Version.IsEmpty()
								? blender.Identity->Version
								: state.Version,
							DescribeMesh(*mesh), shape));
				}
				else if (state.Step == EStep::AwaitUpdated)
				{
					const SDccMove move = ComparePositions(state.PositionsA, positions);
					state.PositionsB = positions;
					state.Vertices[1] = static_cast<uint32>(mesh->Vertices.size());
					// The B save moved one vertex of the panel by modelMove; the Subdivision modifier the export applies spreads it over the
					// subdivided surface (its boundary smoothed too: with Blender 5.3.1 the largest position moves by 0.067), so a position
					// moved, by more than nothing and never by more than the vertex.
					Check(
						move.Moved > 0u && move.Largest > DccMoveTolerance
							&& move.Largest <= state.ModelMove + DccMoveTolerance && bGuid && bShape,
						FString::Format(
							"dcc reloaded: {} version {} -> {}, after {} frames; its mesh {} (A's {} vertices), {} position(s) moved, the largest by "
							"{:.4f} (dcc.json's modelMove {}: the subdivided panel's vertex); {}; its GUID {}",
							file.MountPath, file.Version, version, frames, DescribeMesh(*mesh), state.Vertices[0],
							move.Moved, move.Largest, state.ModelMove, shape, bGuid ? "unchanged" : "CHANGED"));
				}
				else if (state.Step == EStep::AwaitLibrary)
				{
					const SDccMove move = ComparePositions(state.PositionsB, positions);
					state.PositionsLibrary = positions;
					state.PositionsLast = positions;
					Check(
						move.Moved == 1u && std::abs(move.Largest - state.LibraryMove) <= DccMoveTolerance && bGuid
							&& bShape,
						FString::Format(
							"dcc library: {} "
							"saved as its B through Blender's sequence; {}'s mesh version {} -> {} after {} frames, {} position(s) moved, by {:.4f} (dcc.json's "
							"libraryMove {}): {}; {}",
							state.Library.MountPath, file.MountPath, file.Version, version, frames, move.Moved,
							move.Largest, state.LibraryMove, DescribeMesh(*mesh), shape));
				}
				else if (state.Step == EStep::AwaitRestart)
				{
					// Back to A's file over the library's B: A's read-back but for the library's moved vertex.
					const SDccMove move = ComparePositions(state.PositionsA, positions);
#if FRT_WITH_DEV_TOOLS
					const assets::SExternalToolCounters counters = state.DelayingInner != nullptr
						? state.DelayingInner->GetBridge().GetCounters()
						: assets::SExternalToolCounters {};
#else
					const assets::SExternalToolCounters counters;
#endif
					state.PositionsLast = positions;
					// The bridge's dead-before-write rule (decision 18): a kill that met the process before the request was written
					// replaces it with no retry - the step's timing missed the export, which is no lost request; the line says so.
					const bool bBeforeWrite =
						state.Killed == 1u && counters.Retries == 0u && counters.Starts == state.StartsAtKill + 1u;
					Check(
						state.Killed == 1u && counters.Starts == state.StartsAtKill + 1u && counters.Retries == 1u
							&& move.Moved == 1u && std::abs(move.Largest - state.LibraryMove) <= DccMoveTolerance
							&& bShape,
						FString::Format(
							"dcc restart: killed {}, started {} -> {}, "
							"retries {}; {} saved back as A with its export in flight, its mesh version {} -> {} after {} frames: A's read-back but for the "
							"library's moved position ({} moved, by {:.4f}); {}{}{}",
							state.Killed, state.StartsAtKill, counters.Starts, counters.Retries, file.MountPath,
							file.Version, version, frames, move.Moved, move.Largest, shape,
							state.RenameRetries != 0u
								? FString::Format(
									"; {} "
									"refused rename(s) retried",
									state.RenameRetries)
								: FString(),
							bBeforeWrite
								? "; the kill met the process before the request was "
									"written (the bridge replaced it with no retry, decision 18): the step's timing, not a lost request - run it again"
								: ""));
				}
				else
				{
					// Back as it was before the step: exactly the read-back the restart (or the library) left, its records analyzed again.
					const bool bSame = positions == state.PositionsLast;
					Check(
						bSame && analyzedBack == state.BlendRecords && bShape && bGuid,
						FString::Format(
							"dcc unavailable: the model Ready again after the "
							"Reconfigure back ({} frames): the availability watch analyzed {} record(s) (its .blend records: {}); its mesh {}, {} the read-back before "
							"the step ({} position(s) differ); {}; its GUID {}",
							frames, analyzedBack, state.BlendRecords, DescribeMesh(*mesh), bSame ? "exactly" : "NOT",
							ComparePositions(state.PositionsLast, positions).Moved, shape,
							bGuid ? "unchanged" : "CHANGED"));
				}
				file.Slot = meshSlot;
				file.Version = version;
				file.bDone = true;
			}
			if (!bAll)
			{
				if (bLate)
				{
					fail(pending(
						bLoad
							? "dcc: every DCC file's asset loaded and read back"
							: "dcc: every saved DCC file's asset updated",
						timeout()));
					return;
				}
				(void)textureLate(
					bLoad
						? "dcc: every texture file's asset loaded and read back"
						: "dcc: every saved texture file's asset updated",
					TextureStepTimeoutSeconds);
				return;
			}
			if (state.Step == EStep::AwaitLoaded)
			{
				// 4. Saved: B through each application's sequence.
				if (saveAll(true))
				{
					next(EStep::AwaitUpdated, timeout());
				}
				return;
			}
			if (state.Step == EStep::AwaitUpdated)
			{
				// 5's excludes, once the registry took in the watcher's last events (the stand-ins' among them): none of the save
				// sequences' names is a record or an unclaimed file's RULE002, and every one of them is on disk.
				if (!registry->IsIdle())
				{
					if (bLate)
					{
						fail(pending("dcc excludes: the registry idle after the saves", timeout()));
					}
					return;
				}
				std::vector<const SDccFile*> files;
				for (const SDccFile& file : state.Files)
				{
					files.push_back(&file);
				}
				const SDccExcludes excludes = checkExcludes(files);
				Check(
					excludes.Found.IsEmpty() && excludes.OnDisk == excludes.Names,
					FString::Format(
						"dcc excludes: no record and no RULE002 for any of the "
						"{} name(s) the saves make beside the files of {} (<file>.tmp, <file>~, <file>@, <file>1: §3.5.2), {} of them on disk{}",
						excludes.Names, DccFolderName, excludes.OnDisk,
						excludes.Found.IsEmpty() ? FString() : ": found" + excludes.Found));
				if (!state.bBlender)
				{
					next(EStep::AwaitCleanUp, timeout());
					std::error_code ec;
					state.Request.Release();
					std::filesystem::remove_all(state.Folder, ec);
					Flush(paths::GetProjectContentDir(), "the DCC folder's deletion");
					return;
				}
				// 7. Library (V4): SmokeLib.blend saved as its B.
				FString why = SaveDccFile(state.Library.File, state.Library.B, state.RenameRetries);
				why = why.IsEmpty() ? LeaveDccStandIns(state.Library.File, state.Library.B) : why;
				if (!why.IsEmpty())
				{
					fail(FString::Format("dcc library: {} saved as its B: {}", state.Library.MountPath, why));
					return;
				}
				Flush(state.Folder, "the library's save");
				next(EStep::AwaitLibrary, DccBlenderStepTimeoutSeconds);
				return;
			}
			if (state.Step == EStep::AwaitLibrary)
			{
				// 6. Restart (V5): Blender through the dev seam, its first request delayed in Blender, the model saved back as A.
#if FRT_WITH_DEV_TOOLS
				const CAssetStage* stage = Engine.GetAssetStage();
				auto delaying = std::make_unique<CDccDelayingBlender>(
					stage != nullptr ? stage->GetToolSettings() : assets::SToolSettings {});
				state.DelayingInner = &delaying->Inner;
				state.Delaying = std::move(delaying);
				state.SentAt.store(0u);
				state.bKillDone.store(false);
				state.KilledByThread.store(0u);
				assets::SToolBridgeTestHooks hooks;
				// The first send's begin (one timestamp, set once: a reader never sees it half set) starts the kill thread; the retry's
				// send finds it set.
				hooks.OnBeforeSend = [] (uint32 /*ProcessId*/)
				{
					SDccSmoke& dcc = GetDccSmoke();
					uint64 expected = 0u;
					if (!dcc.SentAt.compare_exchange_strong(
						expected, (std::max)(platform::ReadTimestamp(), uint64(1u))))
					{
						return;
					}
					const std::lock_guard lock(dcc.KillerMutex);
					if (!dcc.bKillerArmed)
					{
						return;   // the seam was withdrawn meanwhile (WithdrawDccSeam): nothing to kill, and no thread to join
					}
					dcc.Killer = std::thread([]
					{
						std::this_thread::sleep_for(std::chrono::duration<double>(DccRestartKillAfterSeconds));
						SDccSmoke& killer = GetDccSmoke();
						killer.StartsBeforeKill.store(killer.DelayingInner->GetBridge().GetCounters().Starts);
						killer.KilledByThread.store(killer.DelayingInner->GetBridge().KillProcesses());
						killer.bKillDone.store(true);
					});
				};
				{
					const std::lock_guard lock(state.KillerMutex);
					state.bKillerArmed = true;
				}
				assets::SetToolBridgeTestHooks(std::move(hooks));
				assets::CExternalTools::Get().SetToolForTest(state.Delaying.get());
				SDccFile& model = state.Files.back();
				FString why = SaveDccFile(model.File, model.A, state.RenameRetries);
				why = why.IsEmpty() ? LeaveDccStandIns(model.File, model.A) : why;
				if (!why.IsEmpty())
				{
					fail(FString::Format("dcc restart: {} saved back as A: {}", model.MountPath, why));
					return;
				}
				Flush(state.Folder, "the model's save back to A");
				next(EStep::AwaitRestartSent, DccBlenderStepTimeoutSeconds);
#else
				Log("  skip  dcc: the restart step needs the dev seams (FRT_WITH_DEV_TOOLS)");
				next(EStep::AwaitUnavailable, DccBlenderStepTimeoutSeconds);
#endif
				return;
			}
			if (state.Step == EStep::AwaitRestart)
			{
#if FRT_WITH_DEV_TOOLS
				// The seam withdrawn (nothing loads, nothing builds: settled): the code list's Blender serves again.
				if (FString note = WithdrawDccSeam(state, true); !note.IsEmpty())
				{
					Log(note);
				}
#endif
				// 8. Unavailable (V2): Blender's setting names a file that does not exist; the stage's availability watch does the rest.
				const CAssetStage* stage = Engine.GetAssetStage();
				state.Saved = stage != nullptr ? stage->GetToolSettings() : assets::SToolSettings {};
				assets::SToolSettings missing = state.Saved;
				missing.BlenderExe = FString::FromPath(paths::GetProjectDir() / "Local" / "NoBlender" / "blender.exe");
				state.AnalyzedBefore = registry->GetCounters().Analyzed;
				state.BlendRecords = 2u;   // Smoke.blend and SmokeLib.blend
				// The model stays held through the change: its reload then fails and keeps the old payload, marking the slot changed
				// (StreamableManager's FailShadow), so once let go it is freed rather than Cached and a new request loads it anew.
				assets::CExternalTools::Get().Reconfigure(missing);
				state.bReconfigured = true;
				next(EStep::AwaitUnavailable, DccBlenderStepTimeoutSeconds);
				return;
			}
			// AwaitAvailable: the .blend saves' names (the library's and the restart's saves came after 5's check), then 9. Clean-up.
			{
				if (!registry->IsIdle())
				{
					if (bLate)
					{
						fail(pending("dcc excludes of the .blend saves: the registry idle", timeout()));
					}
					return;
				}
				const SDccFile* const blends[] = { &state.Files.back(), &state.Library };
				const SDccExcludes excludes = checkExcludes(blends);
				Check(
					excludes.Found.IsEmpty() && excludes.OnDisk == excludes.Names,
					FString::Format(
						"dcc excludes of the .blend saves: no record and no RULE002 "
						"for any of the {} name(s) the library's and the restart's saves made beside {} and {} (<file>@, <file>1), {} of them on disk{}",
						excludes.Names, state.Files.back().MountPath, state.Library.MountPath, excludes.OnDisk,
						excludes.Found.IsEmpty() ? FString() : ": found" + excludes.Found));
			}
			state.Request.Release();
			std::error_code ec;
			std::filesystem::remove_all(state.Folder, ec);
			Flush(paths::GetProjectContentDir(), "the DCC folder's deletion");
			next(EStep::AwaitCleanUp, timeout());
			return;
		}
		case EStep::AwaitRestartSent:
		{
#if FRT_WITH_DEV_TOOLS
			// The kill thread the request's send started has killed (DccRestartKillAfterSeconds after the send began).
			if (!state.bKillDone.load())
			{
				if (bLate)
				{
					fail(FString::Format(
						"dcc restart: the model's export request sent to its process and its process killed within {} s ({})",
						DccBlenderStepTimeoutSeconds, DescribeDccBridge()));
				}
				return;
			}
			{
				std::thread killer;
				{
					const std::lock_guard lock(state.KillerMutex);
					killer = std::move(state.Killer);
				}
				if (killer.joinable())
				{
					killer.join();
				}
			}
			state.StartsAtKill = state.StartsBeforeKill.load();
			state.Killed = state.KilledByThread.load();
			next(EStep::AwaitRestart, DccBlenderStepTimeoutSeconds);
#endif
			return;
		}
		case EStep::AwaitUnavailable:
		{
			SDccFile& model = state.Files.back();
			const std::optional<assets::SStoredFile> stored = FindDccRecord(Engine, model.MountPath);
			const std::optional<assets::SStoredFile> library = FindDccRecord(Engine, state.Library.MountPath);
			const uint64 analyzed = registry->GetCounters().Analyzed - state.AnalyzedBefore;
			bool bImp010 = false;
			if (stored.has_value())
			{
				registry->Live().ForEachDiagnosticAt(
					model.MountPath.View(), [&bImp010] (assets::EProblemSource, const SDiagnostic& Problem)
				{
					bImp010 = bImp010 || Problem.Code == assets::Imp010;
				});
			}
			if (!stored.has_value() || stored->ImportStatus != assets::EImportStatus::ImporterUnavailable || !bImp010
				|| !library.has_value() || library->ImportStatus != assets::EImportStatus::ImporterUnavailable
				|| analyzed < state.BlendRecords || !manager.IsIdle())
			{
				if (bLate)
				{
					fail(FString::Format(
						"dcc unavailable: {} ImporterUnavailable with IMP010 within {} s after the Reconfigure (status {}, IMP010 {}, {} analyzed; {})",
						model.MountPath, DccBlenderStepTimeoutSeconds,
						stored.has_value() ? static_cast<uint32>(stored->ImportStatus) : 0u, bImp010, analyzed,
						DescribeDccBridge()));
				}
				return;
			}
			std::error_code ec;
			std::filesystem::path meta = model.File;
			meta += ".meta";
			const bool bMeta = std::filesystem::is_regular_file(meta, ec);
			Check(
				analyzed == state.BlendRecords && stored->Guid == model.Guid && bMeta,
				FString::Format(
					"dcc unavailable: after the Reconfigure to a missing "
					"Blender {} is ImporterUnavailable with IMP010, its GUID {} and its meta {}; the availability watch analyzed {} record(s) (its .blend records: {})",
					model.MountPath, stored->Guid == model.Guid ? "kept" : "CHANGED", bMeta ? "kept" : "GONE", analyzed,
					state.BlendRecords));
			state.Request.Release();
			next(EStep::AwaitFreed, DccBlenderStepTimeoutSeconds);
			return;
		}
		case EStep::AwaitFreed:
		{
			// Let go, the changed model's slot is freed (not Cached); then a request resolves it anew, with Blender missing.
			SDccFile& model = state.Files.back();
			if (assets::detail::FindResident(model.Id).IsValid() || !manager.IsIdle())
			{
				if (bLate)
				{
					fail(FString::Format(
						"dcc unavailable: {}'s model, let go with Blender missing, freed within {} s (it stays {}; the manager {}; {})",
						model.MountPath, DccBlenderStepTimeoutSeconds,
						static_cast<uint32>(DescribeAsset(Engine, model.Id).State), manager.IsIdle() ? "idle" : "busy",
						DescribeDccBridge()));
				}
				return;
			}
			const assets::SAssetId64 ids[] = { model.Id };
			state.Request = manager.Request(ids, assets::ELoadPriority::High);
			next(EStep::AwaitFailed, DccBlenderStepTimeoutSeconds);
			return;
		}
		case EStep::AwaitFailed:
		{
			SDccFile& model = state.Files.back();
			const ui::SLoadedAssetRow row = DescribeAsset(Engine, model.Id);
			if (row.State != assets::EAssetState::Failed)
			{
				if (bLate)
				{
					fail(FString::Format(
						"dcc unavailable: {}'s model, requested with Blender missing, the Failed placeholder within {} s (state {}: {}; {})",
						model.MountPath, DccBlenderStepTimeoutSeconds, static_cast<uint32>(row.State), row.Error,
						DescribeDccBridge()));
				}
				return;
			}
			Check(
				row.Error.Contains("IMP010"),
				FString::Format(
					"dcc unavailable: {}'s model requested with Blender missing is the Failed placeholder: {}",
					model.MountPath, row.Error));
			state.Request.Release();
			// The analyze counter before the Reconfigure back: the availability watch analyzes the .blend records again (AwaitAvailable).
			state.AnalyzedBefore = registry->GetCounters().Analyzed;
			assets::CExternalTools::Get().Reconfigure(state.Saved);
			state.bReconfigured = false;
			const assets::SAssetId64 ids[] = { model.Id };
			state.Request = manager.Request(ids, assets::ELoadPriority::High);
			model.Version = 0u;
			model.Slot = assets::HAsset {};
			next(EStep::AwaitAvailable, DccBlenderStepTimeoutSeconds);
			return;
		}
		case EStep::AwaitCleanUp:
		{
			// 9. Clean-up: no record and no meta of the folder's files is left.
			bool bLeft = false;
			for (const SDccFile& file : state.Files)
			{
				bLeft = bLeft || FindDccRecord(Engine, file.MountPath).has_value();
			}
			bLeft = bLeft || (state.bBlender && FindDccRecord(Engine, state.Library.MountPath).has_value());
			// And no live slot of the folder's assets left - the files', the model's mesh and materials, its own PNGs' textures - so the
			// texture edits after this step count only the template's.
			uint32 slots = 0u;
			{
				const FString prefix = FString::Format("/Project/{}/", DccFolderName);
				ui::CLoadedAssetsModel loaded;
				loaded.Refresh(manager);
				for (uint32 i = 0u; i < loaded.GetRowCount(); ++i)
				{
					slots += loaded.GetRowSlot(i).IsValid() && loaded.DescribeRow(i).Name.StartsWith(prefix.View())
						? 1u
						: 0u;
				}
			}
			const assets::STexturePoolStats pool = GetTexturePool(Engine).GetStats();
			std::error_code ec;
			if (bLeft || slots != 0u || pool.ResidentCount != state.PoolBefore.ResidentCount
				|| std::filesystem::exists(state.Folder, ec) || !manager.IsIdle())
			{
				if (bLate)
				{
					fail(FString::Format(
						"dcc clean-up: Content/{}, its records and their slots gone within {} s ({} record(s), {} slot(s) left, {} textures "
						"resident, {} before the step)",
						DccFolderName, timeout(), bLeft ? "some" : "no", slots, pool.ResidentCount,
						state.PoolBefore.ResidentCount));
				}
				return;
			}
			Check(
				true,
				FString::Format(
					"dcc clean-up: Content/{} deleted, its records, metas and slots gone after {} frames, the watcher off; the GpuTextures "
					"pool claimed {} -> {}, published {} -> {} distinct textures, resident {} again{}",
					DccFolderName, frames, state.PoolBefore.Claimed, pool.Claimed, state.PoolBefore.Published,
					pool.Published, pool.ResidentCount,
					state.RenameRetries != 0u
						? FString::Format("; {} refused rename(s) retried", state.RenameRetries)
						: FString()));
			done();
			return;
		}
		case EStep::Idle:
		case EStep::Done: return;
	}
}
}


CEditorSmokeTest::~CEditorSmokeTest ()
{
	// A run closed in the middle of the texture budget step (a WM_CLOSE): its destroyed entity (engine memory) and the request that
	// was bringing its model back (the manager's) go now, while the engine runs, not at static destruction after it.
	STextureSmoke& texture = GetTextureSmoke();
	texture.BudgetRequest.Release();
	texture.BudgetKept.Reset();
	texture.BudgetEvicted.clear();
	// The DCC step's request (the manager's) and, closed in the middle of it, its changes undone (asset-manager M9c): the restart
	// step's seam withdrawn (its Blender aborted and left alive: a worker may be in it) and Blender's settings given back.
	SDccSmoke& dcc = GetDccSmoke();
	dcc.Request.Release();
	for (const FString& note : UndoDccChanges(dcc))
	{
		Log(note);
	}
}

CEditorSmokeTest::CEditorSmokeTest (const config::CConfig& Config)
{
	const FString dir = Config.Get("Editor", "SmokeTestDir", "");
	// Text that is not UTF-8 (an INI saved in another code page) names no directory. Such a run
	// fails in the default one: an empty path would put the log, the captures and the input
	// overrides in the working directory, and the run would pass.
	const std::optional<std::filesystem::path> configuredDir = dir.IsEmpty() ? std::nullopt : dir.TryToPath();
	OutputDir = configuredDir.value_or(paths::GetLocalDir() / "SmokeTest");
	bEditFiles = Config.Get("Editor", "SmokeTestEdits", false);
	bTexturesOnly = Config.Get("Editor", "SmokeTestTextures", false);
	bOwnerRestart = Config.Get("Editor", "SmokeTestOwnerRestart", false);
	bBrowserOnly = Config.Get("Editor", "SmokeTestBrowser", false);
	// Asset-manager M9c (piece V): the DCC stage verify wrote below the scratch copy; empty: no DCC step.
	const FString dccStage = Config.Get("Editor", "SmokeTestDcc", "");
	DccStage = dccStage.IsEmpty() ? std::filesystem::path() : dccStage.TryToPath().value_or(std::filesystem::path());
	std::error_code ec;
	std::filesystem::create_directories(OutputDir, ec);
	std::ofstream(OutputDir / "SmokeTest.log", std::ios::trunc);
	// The run's input overrides start empty: it tests the shipped bindings.
	std::filesystem::remove(OutputDir / "EditorInput.ini", ec);
	if (!dir.IsEmpty() && !configuredDir)
	{
		Check(
			false,
			FString::Format(
				"[Editor] SmokeTestDir \"{}\" is not UTF-8; writing to {}", FString::FromUtf8Lossy(dir),
				FString::FromPath(OutputDir)));
	}
}

void CEditorSmokeTest::WriteInputOverrides (FStringView Text)
{
	platform::WriteFileText(OutputDir / "EditorInput.ini", Text);
}

void CEditorSmokeTest::TouchGameBuild (CEditor& Editor, CEngine& Engine, bool bUnsavedEdit)
{
	// What a build of the game module looks like to the editor, short of compiling one: a
	// newer write time on the DLL it watches. The editor looks at it on the next frame.
	const std::filesystem::path build(Editor.GetGameModule().GetBuildPath());
	std::error_code ec;
	bCanReload = !build.empty() && std::filesystem::exists(build, ec);
	if (!bCanReload)
	{
		Log("  skip  hot reload: this build loads no game module DLL it could watch");
		return;
	}
	std::filesystem::last_write_time(build, std::filesystem::file_time_type::clock::now(), ec);
	Check(!ec, "the game module's DLL takes a newer write time");
	Editor.PollGameModuleNow();
	// M9a decision 44: the reload's figures from here to the rebuilt world's fourth rendered frame (UpdateModuleReloadFigures).
	if (const CAssetStage* const stage = Engine.GetAssetStage())
	{
		SReloadSmoke& reload = GetReloadSmoke();
		reload.bArmed = true;
		reload.bReloaded = false;
		reload.bBuildsAllowed = bUnsavedEdit;
		reload.Reloads = Editor.GetGameReloads();
		reload.Before = stage->GetFigures();
		reload.Deadline = platform::MakeDeadline(DataEditTimeoutSeconds);
	}
}

void CEditorSmokeTest::UpdateModuleReloadFigures (CEditor& Editor, CEngine& Engine)
{
	SReloadSmoke& reload = GetReloadSmoke();
	if (!reload.bArmed)
	{
		return;
	}
	const graphics::CGpuScene& scene = Engine.GetRenderer()->GetScene();
	const bool bLate = platform::ReadTimestamp() >= reload.Deadline;
	if (!reload.bReloaded)
	{
		// The reload ran at this frame's start (CEditor::PollGameModule, before the commands and this Update), before any
		// frame of the rebuilt world rendered: the frames are counted from the scene's Update count now.
		if (Editor.GetGameReloads() > reload.Reloads)
		{
			reload.bReloaded = true;
			reload.BaseUpdates = scene.GetUpdateCount();
		}
		else if (bLate)
		{
			Check(
				false,
				FString::Format(
					"module reload: the editor reloaded the game module within {} s", DataEditTimeoutSeconds));
			reload.bArmed = false;
		}
		return;
	}
	const uint64 frames = scene.GetUpdateCount() - reload.BaseUpdates;
	if (frames < ModuleReloadFrames)
	{
		if (bLate)
		{
			Check(
				false,
				FString::Format(
					"module reload: the rebuilt world rendered {} frames within {} s, not {}", frames,
					DataEditTimeoutSeconds, ModuleReloadFrames));
			reload.bArmed = false;
		}
		return;
	}
	// What the reload did by the end of the rebuilt world's fourth frame (decision 44, the stage's own line's span): no Assimp import,
	// no cooked mesh written or given a BLAS again (their scene entries and buffers survived the world, decision 31), the world's
	// transients drawn again (registered again by its BuildWorld, decision 34).
	const SAssetStageFigures after = Engine.GetAssetStage()->GetFigures();
	const auto delta = [] (auto After, auto Before) { return After - std::min(After, Before); };
	const uint64 imports = delta(after.Imports, reload.Before.Imports);
	const uint32 uploads = delta(after.CookedMeshUploads, reload.Before.CookedMeshUploads);
	const uint32 blas = delta(after.CookedBlasBuilds, reload.Before.CookedBlasBuilds);
	const uint32 transients = delta(after.TransientMeshes, reload.Before.TransientMeshes);
	// Decision 44's builds 0 (piece V9's refix): nothing builds at the edit-mode and play-mode reloads; only V19's reload, whose unsaved
	// edit's document builds again in memory for the new module, may.
	const uint64 builds = delta(after.Builds, reload.Before.Builds);
	Check(
		imports == 0u && uploads == 0u && blas == 0u && transients > 0u && (builds == 0u || reload.bBuildsAllowed),
		FString::Format(
			"module reload: imports {}, "
			"cooked mesh uploads {}, cooked blas builds {}, transient meshes {}, frames {} (resident {} -> {}, builds {}{})",
			imports, uploads, blas, transients, frames, reload.Before.Resident, after.Resident, builds,
			reload.bBuildsAllowed ? ", an unsaved edit rides it" : ""));
	reload.bArmed = false;
}

void CEditorSmokeTest::WatchFiles (CEngine& Engine, bool bOn, std::initializer_list<std::filesystem::path> OnlyUnder)
{
	assets::CFileWatcherService* watcher = Engine.GetFileWatcher();
	if (watcher)
	{
		watcher->SetEnabled(bOn, std::span<const std::filesystem::path>(OnlyUnder.begin(), OnlyUnder.size()));
	}
	Check(
		watcher != nullptr && watcher->IsEnabled() == bOn,
		bOn ? "the file watcher is on for the steps that need it" : "the file watcher is off again");
}

void CEditorSmokeTest::FlushWatcher (CEngine& Engine, const std::filesystem::path& Directory, FStringView What)
{
	assets::CFileWatcherService* watcher = Engine.GetFileWatcher();
	Check(watcher != nullptr && watcher->Flush(Directory), FString::Format("the file watcher has seen {}", What));
}

void CEditorSmokeTest::BeginFileEdits (CEngine& Engine)
{
	if (!bEditFiles)
	{
		Log("  skip  file edits: not asked for ([Editor] SmokeTestEdits=1, on a scratch copy only)");
		return;
	}
	// Never the engine checkout's files: the project must be a copy outside it (FRT.bat new), and
	// the shaders a copy named by [Render] ShaderRoot.
	const std::filesystem::path& engineDir = paths::GetEngineDir();
	const bool bProjectOutside = !paths::GetProjectDir().empty() && !IsInside(paths::GetProjectDir(), engineDir);
	const bool bShadersOutside = !IsInside(paths::GetShaderRootDir(), engineDir);
	Check(
		bProjectOutside,
		"the project is a copy outside the engine checkout: " + FString::FromPath(paths::GetProjectDir()));
	Check(
		bShadersOutside,
		"the shaders are a copy outside the engine checkout ([Render] ShaderRoot): "
			+ FString::FromPath(paths::GetShaderRootDir()));
	bCanEditFiles = bProjectOutside && bShadersOutside;
	// The engine made the same decision at start-up (CAutomation::IsScratchEditRun): the run writes the copy's assets
	// exactly when it edits its files, and is read-only everywhere else.
	const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	Check(
		bCanEditFiles == CAutomation::IsScratchEditRun(Engine.GetConfig(), paths::GetProjectDir(), engineDir)
			&& registry != nullptr && registry->IsWriter() == bCanEditFiles,
		bCanEditFiles
			? FString("the run is the scratch copy's asset writer")
			: FString("the run writes no asset (read-only)"));
	if (!bCanEditFiles)
	{
		Log("  refusing to edit files of the engine checkout");
		return;
	}

	// The project's loaded material with the first path, so that every run edits the same one: found among the manager's
	// frt.Material slots (M9a decision 4: the payload is the material; a reload swaps it, so the smoke keeps its id).
	const std::vector<SLoadedMaterial> materials = FindLoadedProjectMaterials(Engine);
	if (!materials.empty())
	{
		EditedMaterialId = materials.front().Id;
		EditedMaterialFile = materials.front().File;
	}
	Check(EditedMaterialId.IsValid(), "the project has a material loaded from its Content/ (an frt.Material asset)");
	// The copies alone: the engine checkout's files (its Editor/Config, say) stay unwatched.
	WatchFiles(Engine, true, { paths::GetProjectDir(), paths::GetShaderRootDir() });
}

void CEditorSmokeTest::EditMaterial (CEngine& Engine)
{
	const graphics::SMaterial* const material = FindMaterialPayload(EditedMaterialId, &MaterialVersion);
	if (!bCanEditFiles || material == nullptr)
	{
		return;
	}
	// The file's roughness line rewritten through the scratch copy's asset writer (WriteMaterialRoughness): the reload
	// then runs through the asset pipeline (the registry's delta, a shadow load, a payload swap, M9a decision 33), in some
	// later frame: UpdateMaterialReload polls for it (M7 decision 23).
	const std::filesystem::path file = EditedMaterialFile;
	const float roughness = material->Roughness < 0.5f ? 0.75f : 0.25f;
	EditedRoughness = roughness;
	const FString why = WriteMaterialRoughness(Engine, file, roughness);
	Check(
		why.IsEmpty(),
		FString::Format(
			"{} rewritten with roughness {}{}{}", FString::FromPath(file.filename()), roughness,
			why.IsEmpty() ? "" : ": ", why));
	FlushWatcher(Engine, file.parent_path(), "the material's change");
	bAwaitingMaterialReload = why.IsEmpty();
	MaterialEditFrame = Engine.GetFrameIndex();
	MaterialDeadline = platform::MakeDeadline(DataEditTimeoutSeconds);
}

void CEditorSmokeTest::UpdateMaterialReload (CEngine& Engine)
{
	if (!bAwaitingMaterialReload)
	{
		return;
	}
	const FString file = FString::FromPath(EditedMaterialFile.filename());
	const uint64 frames = Engine.GetFrameIndex() - MaterialEditFrame;
	uint32 version = 0u;
	const graphics::SMaterial* const material = FindMaterialPayload(EditedMaterialId, &version);
	if (material == nullptr || version <= MaterialVersion)
	{
		if (platform::ReadTimestamp() >= MaterialDeadline)
		{
			Check(
				false,
				FString::Format(
					"{} reloaded within {} s: its content version is still {} (it was {} before the edit) after {} frames",
					file, DataEditTimeoutSeconds, version, MaterialVersion, frames));
			bAwaitingMaterialReload = false;
		}
		return;
	}
	// Its slot's ContentVersion rose: the reload swapped in a payload with the new values (M9a decision 33).
	bAwaitingMaterialReload = false;
	Check(
		material->Roughness == EditedRoughness,
		FString::Format(
			"{} reloaded: version {} -> {}, roughness {}, after {} frames", file, MaterialVersion, version,
			material->Roughness, frames));
	ArmMaterialEntriesCheck(Engine, "the material reload");
}

void CEditorSmokeTest::ArmMaterialEntriesCheck (CEngine& Engine, FStringView After)
{
	// The check runs at the end of this frame's Update (or the next rendered one), where the GPU scene has just written the
	// entries and no Pump has run since: a Finalize in the next frame's Pump cannot make it see a material no Update has
	// seen. One still pending waits for the newer event's Update too.
	EntriesCheckAfter =
		EntriesCheckAfter.IsEmpty() ? FString(After) : FString::Format("{} and {}", EntriesCheckAfter, After);
	EntriesCheckDeadline = platform::MakeDeadline(DataEditTimeoutSeconds);
	Engine.GetRenderer()->GetScene().RequestMaterialEntriesCheck();
}

void CEditorSmokeTest::UpdateMaterialEntriesCheck (CEngine& Engine)
{
	if (EntriesCheckAfter.IsEmpty())
	{
		return;
	}
	const std::optional<graphics::CGpuScene::SMaterialEntriesCheck>& check =
		Engine.GetRenderer()->GetScene().GetRequestedMaterialEntriesCheck();
	if (!check.has_value())
	{
		// No Update ran it: the renderer stopped describing frames. The run fails and can still end (the exit waits for no armed check).
		if (platform::ReadTimestamp() >= EntriesCheckDeadline)
		{
			Check(
				false,
				FString::Format(
					"material entries: checked after {} within {} s (no GPU scene Update ran the check)",
					EntriesCheckAfter, DataEditTimeoutSeconds));
			EntriesCheckAfter.Clear();
		}
		return;
	}
	// "<n> checked after <what>, <u> undrawn": verify reads n per template (MATERIAL_ENTRIES) and requires the suffix.
	Check(
		check->Mismatched == 0u,
		FString::Format(
			"material entries: {} checked after {}, {} undrawn{}{}", check->Checked, EntriesCheckAfter, check->Undrawn,
			check->Mismatched != 0u ? FString::Format(", {} differ; first: ", check->Mismatched) : FString(),
			check->FirstMismatch));
	EntriesCheckAfter.Clear();
}

void CEditorSmokeTest::OpenFloorMaterial (CEditor& Editor, CEngine& Engine)
{
	assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr)
	{
		return;   // the registry step logged the skip
	}
	const assets::CRegistryView& view = registry->Live();
	const std::optional<assets::SRecordId> record = view.Find(assets::GetIdOf(BlankFloorMaterial));
	assets::SAssetData data;
	if (!record.has_value() || !view.GetRecord(*record, data))
	{
		Log("  skip  inspector over a material: this project has no Blank Floor material (no record of Floor's GUID)");
		return;
	}
	FloorMaterial = data.Id;
	FloorMaterialPath = data.MountPath;
	// A frt.Material record, a data asset the inspector opens (a `.frt` document; a Material.Legacy record read-only).
	const std::optional<SInspectorTarget> target = MakeInspectorTarget(view, *record);
	Check(
		target.has_value() && target->Type == reflect::core_types::Get().Material,
		FString::Format("the inspector can show {} as frt.Material", FloorMaterialPath));
	if (target.has_value())
	{
		Editor.GetInspector().Open(*target);
	}
}

void CEditorSmokeTest::CheckFloorMaterial (CEditor& Editor, CEngine& Engine)
{
	if (!FloorMaterial.IsValid())
	{
		return;
	}
	CInspectorPanel& inspector = Editor.GetInspector();
	assets::CDocumentAccess* access = inspector.GetAccess();
	const assets::CDataDocument* document = access != nullptr ? access->GetDocument() : nullptr;
	// What DrawReflectedObject draws: every field of frt.Material through the document accessor (a key the document leaves
	// out reads as its C++ default), as many as the type has.
	uint32 fields = 0u;
	if (access != nullptr)
	{
		(void)access->ForEachField("", [&] (const reflect::SReflectedField&) { ++fields; });
	}
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(inspector.GetTarget().Type);
	const uint32 typeFields = info != nullptr ? static_cast<uint32>(info->Fields.size()) : 0u;
	// Its albedo colour as the inspector reads it, against the material payload its slot serves (which the GPU scene draws).
	const std::optional<SColor> color = access != nullptr ? ReadColor(access->Read("albedo.color")) : std::nullopt;
	const graphics::SMaterial* const live = FindMaterialPayload(assets::GetIdOf(BlankFloorMaterial));
	const bool bSameColor = color.has_value() && live != nullptr && color->R == live->DiffuseAlbedo.R
		&& color->G == live->DiffuseAlbedo.G && color->B == live->DiffuseAlbedo.B && color->A == live->DiffuseAlbedo.A;
	const bool bWriter = Engine.GetAssetRegistry()->IsWriter();
	Check(
		inspector.bOpen && document != nullptr && inspector.GetTarget().Id == FloorMaterial
			&& access->IsReadOnly() == !bWriter && info != nullptr && fields == typeFields && fields > 0u && bSameColor,
		FString::Format(
			"inspector: {} ({}) {}, {} fields (albedo.color {}, as the live material holds it{})",
			MountPathName(FloorMaterialPath), info != nullptr ? info->Name : FStringView("no type"),
			bWriter ? "editable (the scratch copy's writer)" : "read-only", fields,
			color.has_value()
				? FString::Format("[ {}, {}, {}, {} ]", color->R, color->G, color->B, color->A)
				: FString("none"),
			fields == typeFields ? FString() : FString::Format("; the type has {}", typeFields)));
	if (document != nullptr && document->IsReadOnly())
	{
		Log(FString::Format("  read-only because {}", document->GetReadOnlyReason()));
	}
	Capture(Engine, "23_inspector_material");
}

void CEditorSmokeTest::OpenBaseMaterial (CEditor& Editor, CEngine& Engine)
{
	assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr)
	{
		return;   // the registry step logged the skip
	}
	const assets::CRegistryView& view = registry->Live();
	const std::optional<assets::SRecordId> record = view.Find(assets::GetIdOf(DemoBaseMaterial));
	assets::SAssetData data;
	if (!record.has_value() || !view.GetRecord(*record, data))
	{
		Log("  skip  inspector over a material's base: this project has no Duck_mat1.frt (no record of its GUID)");
		return;
	}
	BaseMaterial = data.Id;
	BaseMaterialPath = data.MountPath;
	const std::optional<SInspectorTarget> target = MakeInspectorTarget(view, *record);
	Check(
		target.has_value() && target->Type == reflect::core_types::Get().Material,
		FString::Format("the inspector can show {} as frt.Material", BaseMaterialPath));
	if (target.has_value())
	{
		Editor.GetInspector().Open(*target);
	}
}

void CEditorSmokeTest::CheckBaseMaterial (CEditor& Editor, CEngine& Engine)
{
	// The line's reader over documents the Material builder reads as having no base (piece V9's refix; reflect::ReadAssetRefNode, as
	// the builder reads base:) or refuses: no line for `base: null`, `base: { $asset: null }`, a text base (DATA009), none, a sub-asset
	// named by its native id or by a label that is not a model's `material:` entry (BUILD001, the builder's MaterialSubPrefix rule;
	// cross-piece review G5-1); and for a base whose GUID no record has, its path hint and label. In every project (no record needed).
	{
		const FStringView noBase[] = {
			"$type: frt.Material\nbase: null\n", "$type: frt.Material\nbase: { $asset: null }\n",
			"$type: frt.Material\nbase: /Project/Models/Duck/Duck.gltf\n", "$type: frt.Material\nroughness: 1\n",
			"$type: frt.Material\nbase: { $asset: 0123456789abcdef0123456789abcdef, sub: \"$0123456789abcdef\" }\n",
			"$type: frt.Material\nbase: { $asset: 0123456789abcdef0123456789abcdef, sub: \"mesh:#flat\", path: /Project/Models/Duck/Duck.gltf }\n"
		};
		uint32 silent = 0u;
		for (const FStringView text : noBase)
		{
			reflect::CDataTree tree;
			silent +=
				reflect::ParseYaml(text, tree) && DescribeMaterialBaseOf(tree.GetRoot(), nullptr).IsEmpty() ? 1u : 0u;
		}
		reflect::CDataTree unknown;
		const bool bParsed = reflect::ParseYaml(
			"$type: frt.Material\nbase: { $asset: 0123456789abcdef0123456789abcdef, sub: \"material:#default\", "
			"path: /Project/Models/Duck/Duck.gltf }\n",
			unknown);
		const FString named = bParsed ? DescribeMaterialBaseOf(unknown.GetRoot(), nullptr) : FString();
		Check(
			silent == std::size(noBase)
				&& named.View().StartsWith(
					"values not set here come from /Project/Models/Duck/Duck.gltf#material:#default; "),
			FString::Format(
				"inspector: no base line over {} of the {} documents with no base the builder takes (null, $asset: null, a text base, none, "
				"a native-id sub, a mesh: sub); '{}' over a base no record has",
				silent, std::size(noBase), named));
	}
	if (!BaseMaterial.IsValid())
	{
		return;
	}
	// M9a decision 63: a material document with a base: says above its fields where the values it leaves out come from - the
	// line the inspector's header draws (DescribeMaterialBase), over the document the inspector has open, the base named as the
	// registry names its GUID now.
	CInspectorPanel& inspector = Editor.GetInspector();
	assets::CDocumentAccess* access = inspector.GetAccess();
	const assets::CDataDocument* document =
		access != nullptr && inspector.GetTarget().Id == BaseMaterial ? access->GetDocument() : nullptr;
	const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	const FString line = document != nullptr ? DescribeMaterialBase(*document, &registry->Live()) : FString();
	// What the header drew for that document in its last Draw (piece V9's refix: the line on screen, not only the formatter's answer).
	const FString drawn = document != nullptr ? GetDrawnMaterialBase(*document) : FString();
	Check(
		inspector.bOpen && document != nullptr && line.View().StartsWith("values not set here come from /")
			&& drawn == line,
		FString::Format(
			"inspector: {} "
			"shows '{}' above its fields{}",
			MountPathName(BaseMaterialPath), document != nullptr ? drawn : FString("no document"),
			drawn == line
				? FString()
				: FString::Format(" (the header drew '{}', the document's base gives '{}')", drawn, line)));
	inspector.bOpen = false;
}

void CEditorSmokeTest::ReadEditWorldForPlay (CEditor& Editor, CEngine& Engine)
{
	SPlaySmoke& play = GetPlaySmoke();
	play.bArmed = true;
	play.PlayFrame = Engine.GetFrameIndex();
	play.PlayUpdates = Engine.GetRenderer()->GetScene().GetUpdateCount();
	play.PlaySlots = CountLiveSlots(Engine);
	play.PlayDataSlots = CountLiveDataSlots(Engine);
	CollectModelHandles(Editor.GetEditWorld(), play.Legacy, play.Ecs);
	ui::CLoadedAssetsModel model;
	model.Refresh(Engine.GetAssets().GetStreamableManager());
	play.PublicRefs.clear();
	const auto note = [&] (assets::HAsset Slot)
	{
		if (std::none_of(
			play.PublicRefs.begin(), play.PublicRefs.end(), [Slot] (const auto& Entry) { return Entry.first == Slot; }))
		{
			play.PublicRefs.emplace_back(Slot, model.DescribeSlot(Slot).PublicRefs);
		}
	};
	for (const auto& [name, slot] : play.Legacy)
	{
		note(slot);
	}
	for (const assets::HAsset slot : play.Ecs)
	{
		note(slot);
	}
}

void CEditorSmokeTest::CheckPlaySharesHandles (CEditor& Editor, CEngine& Engine)
{
	// M9a decision 45: the play world (CWorldScene::Clone) after its first rendered frame - its first extraction and GPU scene
	// Update ran - against the edit world: every cloned Comp_RenderModel names the edit world's model slot (the portal quad too,
	// which BuildPortalMeshes stored in its entity's component at BuildWorld and the clone copied), each model slot's public
	// refs rose by exactly its copies, and the slots are those of the edit world's first idle (no load, no transient made) -
	// but for the data the game's BeginPlay loaded for itself, which is counted apart.
	SPlaySmoke& play = GetPlaySmoke();
	const CPlaySession& session = Editor.GetPlaySession();
	CWorldScene* const world = session.GetWorld();
	// Rendered (piece V9's refix): since the edit world was read, frame 150's edit-world Update and the play world's first one, frame 151's.
	const uint64 rendered = Engine.GetRenderer()->GetScene().GetUpdateCount() - play.PlayUpdates;
	if (!play.bArmed || !session.IsPlaying() || world == nullptr || rendered < 2u)
	{
		Check(
			false,
			FString::Format(
				"play shares handles: the play world runs after its first rendered frame, the edit world read before Play (GPU scene "
				"Updates since: {}, not at least 2)",
				rendered));
		return;
	}
	std::vector<std::pair<FString, assets::HAsset>> legacy;
	std::vector<assets::HAsset> ecs;
	CollectModelHandles(*world, legacy, ecs);
	const bool bSameHandles = legacy == play.Legacy && ecs == play.Ecs;
	const uint32 models = static_cast<uint32>(legacy.size() + ecs.size());
	ui::CLoadedAssetsModel model;
	model.Refresh(Engine.GetAssets().GetStreamableManager());
	FString firstRefs;
	for (const auto& [slot, before] : play.PublicRefs)
	{
		const uint32 copies = static_cast<uint32>(
			std::count_if(legacy.begin(), legacy.end(), [slot] (const auto& Entry) { return Entry.second == slot; })
			+ std::count(ecs.begin(), ecs.end(), slot));
		const uint32 now = model.DescribeSlot(slot).PublicRefs;
		if (firstRefs.IsEmpty() && now != before + copies)
		{
			firstRefs = FString::Format(
				"; {}: public refs {} -> {}, its copies {}", model.DescribeSlot(slot).Name, before, now, copies);
		}
	}
	const uint32 data = CountLiveDataSlots(Engine);
	const uint32 gameData = data > play.PlayDataSlots ? data - play.PlayDataSlots : 0u;
	const uint32 slots = CountLiveSlots(Engine) - gameData;
	const bool bIdleBase = play.bIdleSeen && play.IdleFrame <= play.PlayFrame;
	const uint32 base = bIdleBase ? play.IdleSlots : play.PlaySlots;
	Check(
		bSameHandles && firstRefs.IsEmpty() && models > 0u && slots == base && slots == play.PlaySlots,
		FString::Format(
			"play shares handles: models {}, "
			"slots {}{}, game data +{}; the play world's {} entity model(s) and {} ECS model(s) {} the edit world's{}; {} slots {} but for that "
			"data (the edit world's {} {} slots, {} before Play)",
			models, slots >= base ? "+" : "-", slots >= base ? slots - base : base - slots, gameData, legacy.size(),
			ecs.size(), bSameHandles ? "are" : "are not", firstRefs, slots, slots == base ? "now" : "now, not",
			bIdleBase ? "first idle's" : "(not idle before Play)", base, play.PlaySlots));
}

void CEditorSmokeTest::BeginMaterialInspectorEdit ()
{
	if (!bCanEditFiles || !EditedMaterialId.IsValid())
	{
		return;   // the file edits' step said why
	}
	// Stepped every frame from now on: it waits for the scene's inspector edits to end (the inspector shows one target).
	InspectorEditStep = EInspectorEditStep::AwaitTurn;
}

void CEditorSmokeTest::UpdateMaterialInspectorEdit (CEditor& Editor, CEngine& Engine)
{
	using EStep = EInspectorEditStep;
	if (InspectorEditStep == EStep::Idle || InspectorEditStep == EStep::Done)
	{
		return;
	}
	const auto next = [&] (EStep Step)
	{
		InspectorEditStep = Step;
		InspectorEditDeadline = platform::MakeDeadline(DataEditTimeoutSeconds);
		InspectorEditFrame = Engine.GetFrameIndex();
	};
	const auto fail = [&] (FStringView What)
	{
		Check(false, What);
		InspectorEditStep = EStep::Done;
	};

	if (InspectorEditStep == EStep::AwaitTurn)
	{
		const SDataSmoke& scene = GetDataSmoke();
		if (scene.Step != SDataSmoke::EStep::Idle && scene.Step != SDataSmoke::EStep::Done)
		{
			return;
		}
		// The project's loaded material with the second path (the reload step rewrites the first): a material document the
		// manager loaded, whose payload the inspector's transient build must swap (M9a decision 33).
		const std::vector<SLoadedMaterial> materials = FindLoadedProjectMaterials(Engine);
		assets::SAssetId64 id;
		for (const SLoadedMaterial& material : materials)
		{
			if (material.Id != EditedMaterialId)
			{
				id = material.Id;
				InspectedMaterialFile = material.File;
				break;
			}
		}
		InspectedMaterialId = id;
		const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
		const std::optional<assets::SRecordId> record =
			registry != nullptr && id.IsValid() ? registry->Live().Find(id) : std::nullopt;
		assets::SAssetData data;
		const std::optional<SInspectorTarget> target = record.has_value() && registry->Live().GetRecord(*record, data)
			? MakeInspectorTarget(registry->Live(), *record)
			: std::nullopt;
		if (!target.has_value())
		{
			fail(FString::Format(
				"material inspector: the project has a second loaded material the inspector can show ({})",
				!id.IsValid() ? FString("none loaded") : FString::FromPath(InspectedMaterialFile.filename())));
			return;
		}
		InspectedMaterialAsset = data.Id;
		InspectedMaterialPath = data.MountPath;
		InspectedMaterialText = ReadFileText(InspectedMaterialFile);
		Editor.GetInspector().Open(*target);
		next(EStep::AwaitDocument);
		return;
	}

	const bool bLate = platform::ReadTimestamp() >= InspectorEditDeadline;
	CInspectorPanel& inspector = Editor.GetInspector();
	assets::CDocumentAccess* access = inspector.GetAccess();
	assets::CDataDocument* document =
		access != nullptr && inspector.GetTarget().Id == InspectedMaterialAsset ? access->GetDocument() : nullptr;
	assets::CDocumentSet& documents = Editor.GetDocuments();
	const FStringView name = MountPathName(InspectedMaterialPath);
	uint32 version = 0u;
	const graphics::SMaterial* const inspected = FindMaterialPayload(InspectedMaterialId, &version);
	const float live = inspected != nullptr ? inspected->Roughness : -1.0f;
	const uint64 frames = Engine.GetFrameIndex() - InspectorEditFrame;
	switch (InspectorEditStep)
	{
		case EStep::AwaitDocument:
		{
			if (document == nullptr || document->IsReadOnly())
			{
				if (bLate)
				{
					fail(FString::Format(
						"material inspector: the inspector opened {} for writing ({})", InspectedMaterialPath,
						document != nullptr ? document->GetReadOnlyReason()
							: !inspector.GetOpenError().IsEmpty() ? inspector.GetOpenError()
							: FString("no document")));
				}
				return;
			}
			// The live value now, and the other of two values, so a copy edited by an earlier run toggles back.
			InspectedRoughness[0] = live;
			InspectedRoughness[1] = live < 0.5f ? 0.75f : 0.25f;
			reflect::SReflectedEdit edit;
			edit.Op = reflect::EReflectedEditOp::Set;
			edit.FieldPath = FString(InspectedField);
			const bool bParsed = reflect::ParseYaml(FString::Format("{}", InspectedRoughness[1]).View(), edit.Value);
			InspectedRevision = document->GetRevision();
			InspectedVersion = version;
			const bool bAsked = bParsed && access->RequestEdit(edit);
			Check(
				bAsked,
				FString::Format(
					"material inspector: the inspector asks to set {}'s {} to {}", InspectedMaterialPath,
					InspectedField, InspectedRoughness[1]));
			if (!bAsked)
			{
				InspectorEditStep = EStep::Done;
				return;
			}
			next(EStep::AwaitEdit);
			return;
		}
		case EStep::AwaitEdit:
		{
			// The first edit checks the file out on a worker, then the Material builder's transient build reloads the material:
			// Finalize writes the edited value into the same live object, Version + 1 (decisions 23, 26).
			const bool bApplied = document != nullptr && document->GetRevision() != InspectedRevision
				&& document->IsDirty() && !documents.HasPending();
			if (!bApplied || version <= InspectedVersion || live != InspectedRoughness[1])
			{
				if (bLate)
				{
					fail(FString::Format(
						"material inspector: an unsaved edit of {}'s roughness shows in the live material (applied: {}; its roughness {}, "
						"version {}, {} before) within {} s",
						InspectedMaterialPath, bApplied, live, version, InspectedVersion, DataEditTimeoutSeconds));
				}
				return;
			}
			Check(
				ReadFileText(InspectedMaterialFile) == InspectedMaterialText,
				FString::Format(
					"material inspector: an unsaved edit of {}'s roughness "
					"{} -> {} shows in the live material through a transient build (version {} -> {}) after {} frames, and the file is unchanged",
					name, InspectedRoughness[0], InspectedRoughness[1], InspectedVersion, version, frames));
			ArmMaterialEntriesCheck(Engine, "the inspector's material edit");
			InspectedRevision = document->GetRevision();
			InspectedVersion = version;
			documents.RequestUndo(InspectedMaterialAsset);
			next(EStep::AwaitUndo);
			return;
		}
		case EStep::AwaitUndo:
		{
			// The clean document builds again (its file's tree): the live material takes the value it had before the edit.
			const bool bUndone = document != nullptr && document->GetRevision() != InspectedRevision
				&& !document->IsDirty() && !documents.HasPending();
			if (!bUndone || version <= InspectedVersion || live != InspectedRoughness[0])
			{
				if (bLate)
				{
					fail(FString::Format(
						"material inspector: Undo restores {}'s roughness {} in the live material (undone: {}; its roughness {}, version "
						"{}, {} before) within {} s",
						InspectedMaterialPath, InspectedRoughness[0], bUndone, live, version, InspectedVersion,
						DataEditTimeoutSeconds));
				}
				return;
			}
			Check(
				ReadFileText(InspectedMaterialFile) == InspectedMaterialText,
				FString::Format(
					"material inspector: Undo restores {}'s roughness {} in "
					"the live material (version {} -> {}) after {} frames and leaves the document clean",
					name, InspectedRoughness[0], InspectedVersion, version, frames));
			InspectedVersion = version;
			documents.RequestRedo(InspectedMaterialAsset);
			documents.RequestSave(InspectedMaterialAsset);
			next(EStep::AwaitSave);
			return;
		}
		case EStep::AwaitSave:
		{
			const FString text = ReadFileText(InspectedMaterialFile);
			if (document == nullptr || documents.HasPending() || document->IsDirty() || text == InspectedMaterialText
				|| live != InspectedRoughness[1])
			{
				if (bLate)
				{
					fail(FString::Format(
						"material inspector: Redo and Save write {} ({}; its live roughness {}) within {} s",
						InspectedMaterialPath,
						document != nullptr ? document->GetStatus().View() : FStringView("no document"), live,
						DataEditTimeoutSeconds));
				}
				return;
			}
			FString line = FString::Format("{}: ", InspectedField);
			reflect::AppendCanonicalNumber(line, InspectedRoughness[1]);
			const FString why = CompareSavedDocument(
				InspectedMaterialText.View(), text.View(), reflect::core_types::Get().Material, InspectedField,
				line.View());
			Check(
				why.IsEmpty(),
				FString::Format(
					"material inspector: Redo and Save wrote {} canonically: it differs from what it was only in the line "
					"'{}' (the live roughness {}, version {} after {} frames){}{}",
					InspectedMaterialPath, line, live, version, frames, why.IsEmpty() ? "" : ": ", why));
			InspectorEditStep = EStep::Done;
			return;
		}
		case EStep::Idle:
		case EStep::AwaitTurn:
		case EStep::Done: return;
	}
}

void CEditorSmokeTest::EditShaderInclude (CEngine& Engine)
{
	if (!bCanEditFiles)
	{
		return;
	}
	// [Editor] SmokeTestInclude names the file to edit, relative to the shader root: any shader file a
	// program reads, a .hlsl too (PortGate.py --smoke-edits --include). Without it, the include the fewest
	// programs read (then the first by path): the shortest rebuild.
	graphics::rhi::CPipelineLibrary& pipelines = Engine.GetRenderer()->GetPipelines();
	const std::filesystem::path shaderRoot = paths::GetShaderRootDir();
	const FString chosen = Engine.GetConfig().Get("Editor", "SmokeTestInclude", "");
	if (!chosen.IsEmpty())
	{
		const std::optional<std::filesystem::path> named = chosen.TryToPath();
		for (const auto& [file, programs] : pipelines.GetWatchedFiles())
		{
			std::error_code ec;
			if (named && IsInside(file, shaderRoot) && std::filesystem::equivalent(file, shaderRoot / *named, ec))
			{
				EditedInclude = file;
				IncludePrograms = programs;
			}
		}
		if (EditedInclude.empty())
		{
			Check(
				false,
				FString::Format(
					"a program reads {} ([Editor] SmokeTestInclude) from the shaders' copy",
					FString::FromUtf8Lossy(chosen)));
			return;
		}
	}
	for (const auto& [file, programs] : pipelines.GetWatchedFiles())
	{
		if (chosen.IsEmpty() && FString::FromPath(file.extension()).Equals<ESearchCase::IgnoreCaseAscii>(".hlsli")
			&& IsInside(file, shaderRoot) && (EditedInclude.empty() || programs < IncludePrograms))
		{
			EditedInclude = file;
			IncludePrograms = programs;
		}
	}
	if (EditedInclude.empty())
	{
		Check(false, "a program reads an include from the shaders' copy");
		return;
	}
	HotReloads = pipelines.GetHotReloadCount();
	// A comment changes the file's hash - so the shader cache misses and compiles - and none of its code.
	{
		std::ofstream include(EditedInclude, std::ios::app | std::ios::binary);
		include << "\n// FRT editor smoke test: a comment changes this file's hash, not its code\n";
		Check(include.good(), "a comment appended to " + FString::FromPath(EditedInclude.filename()));
	}
	FlushWatcher(Engine, shaderRoot, "the include's change");
}

void CEditorSmokeTest::CheckProgramsRebuilt (CEngine& Engine)
{
	if (!bCanEditFiles || EditedInclude.empty())
	{
		return;
	}
	const graphics::rhi::CPipelineLibrary& pipelines = Engine.GetRenderer()->GetPipelines();
	Check(
		pipelines.GetHotReloadCount() == HotReloads + IncludePrograms && pipelines.GetErrors().empty(),
		FString::Format(
			"exactly the {} program(s) that read {} were rebuilt ({}), without errors ({})", IncludePrograms,
			FString::FromPath(EditedInclude.filename()), pipelines.GetHotReloadCount() - HotReloads,
			pipelines.GetErrors().size()));
}

void CEditorSmokeTest::BeginMetaCreation (CEngine& Engine)
{
	if (!bCanEditFiles)
	{
		return;
	}
	assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr || registry->GetRepairs() == nullptr || !registry->IsWriter())
	{
		Check(false, "the scratch copy's editor is its writer, with a lifecycle that repairs");
		WatchFiles(Engine, false);
		MetaStep = EMetaStep::Done;
		return;
	}
	MetaStep = EMetaStep::AwaitProvider;
	MetaDeadline = platform::MakeDeadline(MetaCreationTimeoutSeconds);
}

void CEditorSmokeTest::UpdateMetaCreation (CEngine& Engine)
{
	assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	const bool bLate = platform::ReadTimestamp() >= MetaDeadline;
	if (MetaStep == EMetaStep::AwaitProvider)
	{
		// Detected on a worker at start-up (CEngine::StartUp): settled long before this, but never assumed.
		const assets::IVcsProvider* provider = registry->GetRepairs()->GetProvider(assets::ProjectMountId);
		if (provider == nullptr)
		{
			if (bLate)
			{
				Check(false, "the provider of /Project was detected");
				WatchFiles(Engine, false);
				MetaStep = EMetaStep::Done;
			}
			return;
		}
		MetaProvider = FString(provider->GetName());
		// Named after the provider, so a second run over the same copy with another one adds a file of its own.
		AddedFile = paths::GetProjectContentDir() / ("SmokeTest" + MetaProvider + ".png").ToPath();
		const std::filesystem::path metaPath = assets::GetMetaPath(FString::FromPath(AddedFile)).ToPath();
		std::error_code ec;
		Check(
			!std::filesystem::exists(AddedFile, ec) && !std::filesystem::exists(metaPath, ec),
			FString::Format("{} is new, with no meta", FString::FromPath(AddedFile.filename())));
		FString error;
		Check(
			platform::WriteFileAtomic(AddedFile, std::span<const uint8>(TinyPng), true, &error),
			FString::Format(
				"{} added to Content/{}", FString::FromPath(AddedFile.filename()),
				error.IsEmpty() ? FString() : ": " + error));
		FlushWatcher(Engine, AddedFile.parent_path(), "the new file");
		MetaStep = EMetaStep::AwaitMeta;
		MetaDeadline = platform::MakeDeadline(MetaCreationTimeoutSeconds);
		return;
	}

	// The meta on disk, parsed, and the registry's record of the file taking its GUID (Paired): the lifecycle's whole loop,
	// from the watcher's event through the creation delay, the writer and the provider to the rescan.
	const std::filesystem::path metaPath = assets::GetMetaPath(FString::FromPath(AddedFile)).ToPath();
	std::optional<assets::SGuid> guid;
	if (const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(metaPath); bytes.has_value())
	{
		assets::SMetaParseResult parse;
		assets::ParseMeta(
			FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())), parse);
		if (parse.State == assets::EMetaParseState::Ok)
		{
			guid = parse.Meta.Guid;
		}
	}
	const std::optional<FString> mountPath = registry->GetMounts().ToMountPath(AddedFile);
	const std::optional<assets::SStoredFile> stored =
		mountPath.has_value() ? assets::FindStoredFile(registry->Live(), *mountPath) : std::nullopt;
	const bool bPaired = guid.has_value() && stored.has_value() && stored->MetaState == assets::EMetaState::Paired
		&& stored->Guid == *guid;
	if (!bPaired && !bLate)
	{
		return;
	}
	Check(
		bPaired,
		FString::Format(
			"the lifecycle created {}.meta through the {} provider (GUID {}), and the registry pairs it",
			FString::FromPath(AddedFile.filename()), MetaProvider,
			guid.has_value() ? guid->ToString() : FString("none")));
	if (!bPaired)
	{
		// What a failure needs: whether the registry saw the file, whether the lifecycle ran, and what could hold it.
		const assets::SAssetRepairsStats stats = registry->GetRepairs()->GetStats();
		const assets::CFileWatcherService* watcher = Engine.GetFileWatcher();
		Log(FString::Format(
			"  registry: {} ({}), idle {}, revision {}, repairs {} applied / {} refused; lifecycle runs {}, events {}; "
			"watcher {} (holding {}, pending {})",
			stored.has_value() ? "has the file" : "has no row of the file",
			stored.has_value() ? enum_::ToString(stored->MetaState) : FStringView("-"), registry->IsIdle(),
			registry->GetRevision(), registry->GetCounters().RepairsApplied, registry->GetCounters().RepairsRefused,
			stats.Runs, stats.TrackedEvents, watcher != nullptr && watcher->IsEnabled() ? "on" : "off",
			watcher != nullptr && watcher->GetStats().bHolding,
			watcher != nullptr ? watcher->GetStats().PendingPaths : 0u));
		for (const assets::SMount& mount : registry->GetMounts().GetMounts())
		{
			const assets::IVcsProvider* provider = registry->GetRepairs()->GetProvider(mount.Id);
			Log(FString::Format(
				"  {}: provider {}{}", mount.GetRootMountPath(),
				provider != nullptr ? provider->GetName() : FStringView("(not settled)"),
				provider != nullptr && provider->IsBusy() ? ", busy" : ""));
		}
		if (mountPath.has_value())
		{
			registry->Live().ForEachProblem(
				[&] (FStringView Subject, assets::EProblemSource, const SDiagnostic& Problem)
			{
				if (Subject == mountPath->View())
				{
					Log(FString::Format("  problem {} {}", FormatDiagnosticCode(Problem.Code), Problem.Message));
				}
			});
		}
	}
	WatchFiles(Engine, false);
	MetaStep = EMetaStep::Done;
}

void CEditorSmokeTest::CheckCameraController ()
{
	// Unreal's numbers, in metres and radians: 0.2 degrees and 1 cm per mouse count at speed 1,
	// 0.96 m per wheel notch, the pivot 10.24 m ahead. Engine axes: +X left, +Y up, +Z forward;
	// +yaw turns left, +pitch looks down.
	constexpr float Degree = 0.017453292519943295f;
	const auto fresh = [] (graphics::CCamera& Camera, float Pitch = 0.0f)
	{
		Camera.Transform.SetTranslation(0.0f, 0.0f, 0.0f);
		Camera.Transform.SetRotation(Pitch, 0.0f, 0.0f);
		Camera.FieldOfViewY = 1.0f;
	};
	const auto drag = [] (uint8 Buttons, float Dx, float Dy, bool bAlt = false, bool bCtrl = false)
	{
		SViewportNavigationInput input;
		input.Buttons = Buttons;
		input.MouseDelta = Vector2f(Dx, Dy);
		input.bAlt = bAlt;
		input.bCtrl = bCtrl;
		return input;
	};
	const float dt = 1.0f / 60.0f;

	{
		graphics::CCamera camera;
		fresh(camera);
		CViewportCameraController controller;
		controller.Update(camera, drag(viewport_button::Right, 100.0f, -50.0f), dt);
		Check(
			Near(camera.Transform.GetRotation().y, -20.0f * Degree)
				&& Near(camera.Transform.GetRotation().x, -10.0f * Degree),
			"RMB: 100 counts right turns 20 degrees right, 50 up looks 10 degrees up");
		Check(
			Distance(camera.Transform.GetTranslation(), Vector3f(0.0f, 0.0f, 0.0f)) == 0.0f, "RMB look does not move");
		controller.Update(camera, drag(viewport_button::Right, 0.0f, -100000.0f), dt);
		Check(
			camera.Transform.GetRotation().x > -1.5708f && camera.Transform.GetRotation().x < -1.5f,
			"pitch stops short of straight up");
	}
	{
		graphics::CCamera camera;
		fresh(camera, -0.5f);
		CViewportCameraController controller;
		controller.Update(camera, drag(viewport_button::Left, 30.0f, -100.0f), dt);
		const Vector3f p = camera.Transform.GetTranslation();
		Check(
			Near(p.z, 1.0f) && Near(p.y, 0.0f) && Near(p.x, 0.0f),
			"LMB: 100 counts up moves 1 m along the ground, pitch ignored");
		Check(
			Near(camera.Transform.GetRotation().y, -6.0f * Degree) && Near(camera.Transform.GetRotation().x, -0.5f),
			"LMB turns, never pitches");

		controller.Update(camera, drag(viewport_button::Left, 50.0f, -100.0f, false, true), dt);
		Check(
			Near(camera.Transform.GetTranslation().z, p.z) && Near(camera.Transform.GetRotation().y, -6.0f * Degree),
			"Ctrl suspends mouse navigation, turning too");
	}
	{
		graphics::CCamera camera;
		fresh(camera, -0.5f);
		CViewportCameraController controller;
		controller.Update(camera, drag(viewport_button::Left | viewport_button::Right, 100.0f, -100.0f), dt);
		const Vector3f p = camera.Transform.GetTranslation();
		Check(Near(p.x, -1.0f) && Near(p.y, 1.0f) && Near(p.z, 0.0f), "LMB+RMB: pans 1 m right and 1 m up the world");

		// Pitched up 0.5 rad, the camera's up leans back: MMB pans along it, also with RMB.
		const Vector3f before = camera.Transform.GetTranslation();
		const Vector3f rotationBefore = camera.Transform.GetRotation();
		controller.Update(camera, drag(viewport_button::Right | viewport_button::Middle, 0.0f, -100.0f), dt);
		const Vector3f moved = camera.Transform.GetTranslation() - before;
		Check(
			Near(moved.y, std::cos(0.5f)) && Near(moved.z, -std::sin(0.5f))
				&& Near(camera.Transform.GetRotation().x, rotationBefore.x),
			"RMB+MMB pans along the camera's up, as MMB does");
	}
	{
		graphics::CCamera camera;
		fresh(camera);
		CViewportCameraController controller;
		controller.Speed = 5.0f;
		SViewportNavigationInput wheel;
		wheel.Wheel = 1.0f;
		controller.Update(camera, wheel, dt);
		Check(Near(camera.Transform.GetTranslation().z, 0.96f), "wheel: 0.96 m forward per notch, whatever the speed");

		SViewportNavigationInput speed = drag(viewport_button::Right, 0.0f, 0.0f);
		speed.Wheel = 2.0f;
		controller.Update(camera, speed, dt);
		Check(Near(controller.Speed, 5.0f * 1.1f * 1.1f, 1e-3f), "wheel during a drag: speed x1.1 per notch");
	}
	{
		graphics::CCamera camera;
		fresh(camera);
		CViewportCameraController controller;
		controller.Update(camera, SViewportNavigationInput(), dt);
		const Vector3f pivot = controller.GetLookAt();
		Check(Near(Distance(pivot, Vector3f(0.0f, 0.0f, 10.24f)), 0.0f), "the pivot starts 10.24 m ahead");

		controller.Update(camera, drag(viewport_button::Left, 50.0f, -30.0f, true), dt);
		Check(
			Near(Distance(camera.Transform.GetTranslation(), pivot), 10.24f, 1e-3f),
			"Alt+LMB orbits at the same distance");
		Check(Near(camera.Transform.GetRotation().y, -10.0f * Degree), "Alt+LMB: 50 counts orbit 10 degrees");
		const Vector3f toPivot = pivot - camera.Transform.GetTranslation();
		const Vector3f forward = camera.GetLookDirection();
		Check(
			Near((toPivot.x * forward.x + toPivot.y * forward.y + toPivot.z * forward.z) / 10.24f, 1.0f, 1e-3f),
			"... still looking at the pivot");

		controller.Update(camera, drag(viewport_button::Right, 100.0f, 0.0f, true), dt);
		Check(
			Near(Distance(camera.Transform.GetTranslation(), pivot), 9.24f, 1e-3f),
			"Alt+RMB: 100 counts right dollies 1 m in");
		controller.Update(camera, drag(viewport_button::Right, 100000.0f, 0.0f, true), dt);
		Check(Distance(camera.Transform.GetTranslation(), pivot) > 0.0f, "... and never through the pivot");

		controller.Update(camera, drag(viewport_button::Right, -200.0f, 0.0f, true), dt);
		const float orbitDistance = Distance(camera.Transform.GetTranslation(), pivot);
		SViewportNavigationInput orbitWheel = drag(viewport_button::Left, 0.0f, 0.0f, true);
		orbitWheel.Wheel = -1.0f;
		controller.Update(camera, orbitWheel, dt);
		Check(
			Near(Distance(camera.Transform.GetTranslation(), pivot), orbitDistance + 0.96f, 1e-3f)
				&& Near(Distance(controller.GetLookAt(), pivot), 0.0f),
			"the wheel during an orbit dollies away from the same pivot");

		const Vector3f before = camera.Transform.GetTranslation();
		const Vector3f offset = controller.GetLookAt() - before;
		controller.Update(camera, drag(viewport_button::Middle, 40.0f, 25.0f, true), dt);
		const Vector3f offsetAfter = controller.GetLookAt() - camera.Transform.GetTranslation();
		Check(
			Distance(camera.Transform.GetTranslation(), before) > 0.4f
				&& Near(Distance(offset, offsetAfter), 0.0f, 1e-4f),
			"Alt+MMB tracks camera and pivot together");
	}
	{
		graphics::CCamera camera;
		fresh(camera);
		CViewportCameraController controller;
		SViewportNavigationInput fly = drag(viewport_button::Right, 0.0f, 0.0f);
		fly.Keys[static_cast<size_t>(EViewportKey::Forward)] = true;
		for (int i = 0; i < 120; ++i)
		{
			controller.Update(camera, fly, dt);
		}
		const float speed = Distance(controller.GetVelocity(), Vector3f(0.0f, 0.0f, 0.0f));
		Check(speed > 18.0f && speed < 20.5f, "W while flying accelerates to about 20 m/s at speed 1");
		for (int i = 0; i < 120; ++i)
		{
			controller.Update(camera, SViewportNavigationInput(), dt);
		}
		const Vector3f stopped = camera.Transform.GetTranslation();
		controller.Update(camera, SViewportNavigationInput(), dt);
		Check(
			Distance(controller.GetVelocity(), Vector3f(0.0f, 0.0f, 0.0f)) == 0.0f
				&& Distance(stopped, camera.Transform.GetTranslation()) == 0.0f,
			"released, it glides to a stop");
	}
	{
		graphics::CCamera camera;
		fresh(camera);
		CViewportCameraController controller;
		SViewportNavigationInput zoom = drag(viewport_button::Right, 0.0f, 0.0f);
		zoom.Keys[static_cast<size_t>(EViewportKey::FovZoomIn)] = true;
		for (int i = 0; i < 30; ++i)
		{
			controller.Update(camera, zoom, dt);
		}
		const float zoomed = camera.FieldOfViewY;
		Check(zoomed < 0.9f, "C while flying narrows the view");
		const SViewportNavigationInput holding = drag(viewport_button::Right, 0.0f, 0.0f);
		for (int i = 0; i < 30; ++i)
		{
			controller.Update(camera, holding, dt);
		}
		Check(camera.FieldOfViewY < 0.9f, "... and stays zoomed while the button is held");
		for (int i = 0; i < 60; ++i)
		{
			controller.Update(camera, SViewportNavigationInput(), dt);
		}
		Check(camera.FieldOfViewY == 1.0f, "... and springs back exactly once released");
	}
	{
		graphics::CCamera camera;
		fresh(camera);
		CViewportCameraController controller;
		controller.Update(camera, SViewportNavigationInput(), dt);
		camera.Transform.SetTranslation(5.0f, 0.0f, 0.0f);
		controller.Update(camera, SViewportNavigationInput(), dt);
		Check(
			Near(Distance(controller.GetLookAt(), Vector3f(5.0f, 0.0f, 10.24f)), 0.0f),
			"a camera moved by something else keeps its pivot ahead");
	}
}

void CEditorSmokeTest::Update (CEditor& Editor, CEngine& Engine)
{
	if (bOwnerRestart)
	{
		UpdateOwnerRestart(Engine);
		return;
	}
	if (bTexturesOnly)
	{
		// [Editor] SmokeTestTextures: the texture checks and mesh contents (FRT.bat verify's empty and warm DDC runs).
		const auto check = [this] (bool bPassed, FStringView What) { Check(bPassed, What); };
		const auto log = [this] (FStringView Line) { Log(Line); };
		UpdateTextureChecks(Engine, check, log);
		UpdateMeshChecks(Engine, check, log);
		if (!AreTextureChecksPending() && !AreMeshChecksPending() && !bFinished)
		{
			bFinished = true;
			Log(Failures == 0u ? "PASSED" : FString::Format("FAILED: {} check(s)", Failures));
			Engine.RequestQuit(Failures == 0u ? 0 : 2);
		}
		return;
	}
	if (StartFrame == 0u)
	{
		StartFrame = Engine.GetFrameIndex();
		// The edit world was built before the first frame (CEditor::StartUp): the GPU scene's material entries are checked
		// at the end of the first rendered Update, which has seen it.
		ArmMaterialEntriesCheck(Engine, "the world was built");
	}
	const uint64 frame = Engine.GetFrameIndex() - StartFrame;

	// Each step runs on its frame; commands it queues apply on the next one. The gaps leave
	// time for resizes to settle and views to render before anything is checked or captured.
	struct SStep
	{
		uint32 Frame;
		FStringLiteral Name;
		void (*Run)(CEditorSmokeTest& Test, CEditor& Editor, CEngine& Engine);
	};
	static const SStep steps[] = {
		{ 2u, "camera controller", [] (CEditorSmokeTest& T, CEditor&, CEngine&) { T.CheckCameraController(); } },
		// The asset registry's initial scan was complete before the first BuildWorld; the Content Browser finds what a
		// query of it matches (read-only, nothing here writes).
		{ 3u, "asset registry", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G) { T.CheckAssetRegistry(E, G); } },
		{ 6u, "Content Browser", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G) { T.CheckContentBrowser(E, G); } },
		// The Data Browser's view model lists what the registry answers for type:frt.Texture, with the type's columns (open or
		// not: its state, not ImGui's, is checked).
		{
			7u, "Data Browser",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				assets::CAssetRegistry* registry = G.GetAssetRegistry();
				if (registry == nullptr)
				{
					return;   // the registry step logged the skip
				}
				CDataBrowserPanel& browser = E.GetDataBrowser();
				browser.SetQuery(DataBrowserQuery);
				const bool bRan = browser.RefreshNow(G);
				std::vector<assets::SRecordId> records;
				const std::optional<uint32> matched = registry->Live().RunText(DataBrowserQuery, records);
				const assets::CDataView* view = browser.GetView();
				const bool bSame = bRan && view != nullptr && view->GetError().IsEmpty()
					&& view->GetShownRevision() == registry->GetRevision() && matched.has_value()
					&& view->GetMatched() == *matched
					&& view->GetFetchedCount() == std::min(*matched, assets::CDataView::PageRows);
				T.Check(
					bSame && view->FindColumn("Width").has_value(),
					FString::Format(
						"the Data Browser shows {} of {} record(s) of {} with a Width column",
						view != nullptr ? view->GetFetchedCount() : 0u, view != nullptr ? view->GetMatched() : 0u,
						DataBrowserQuery));
				// A saved view's sort survives the panel's first draw of its table (a new ImGui table reports a dirty sort of
				// its own): opened here, checked at frame 10.
				if (assets::CDataView* sortedView = browser.GetView())
				{
					assets::SDataViewSettings sorted;
					sorted.Query = FString(DataBrowserQuery);
					sorted.SortColumn = "Width";
					sorted.bDescending = true;
					sortedView->ApplySettings(sorted);
					browser.bOpen = true;
				}
			}
		},
		{
			10u, "Data Browser sort",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				if (G.GetAssetRegistry() == nullptr)
				{
					return;
				}
				CDataBrowserPanel& browser = E.GetDataBrowser();
				const assets::CDataView* view = browser.GetView();
				T.Check(
					view != nullptr && view->GetSortColumn().View() == "Width" && view->IsSortDescending()
						&& view->GetError().IsEmpty(),
					FString::Format(
						"the open Data Browser kept a saved view's sort (Width descending) through its table's first draws: '{}'{}",
						view != nullptr ? view->GetSortColumn() : FString(),
						view != nullptr && view->IsSortDescending() ? " descending" : ""));
				browser.bOpen = false;
			}
		},
		// The Asset problems panel lists what `validate` does (and comes to the front for a capture); its "Go to" shows
		// the asset in the Content Browser, checked two frames later.
		{
			8u, "Asset problems panel",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G) { T.CheckProblemsPanel(E, G); }
		},
		{
			12u, "Asset problems capture",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				T.CheckProblemsDrawn(E);
				T.Capture(G, "00_asset_problems");
			}
		},
		{ 13u, "Asset problems Go to", [] (CEditorSmokeTest& T, CEditor& E, CEngine&) { T.GoToProblem(E); } },
		{
			15u, "Asset problems Go to listed",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G) { T.CheckProblemsGoTo(E, G); }
		},
		// Blank's data (M6 piece L6): its scene and table are resident after BuildEditWorld, held as BuildWorld holds them; the
		// inspector shows the scene, read-only in place (the scratch copy's writer may edit it, below). A project without
		// Blank's scene skips these.
		{
			16u, "Blank's data",
			[] (CEditorSmokeTest& T, CEditor&, CEngine& G)
			{
				SDataSmoke& data = GetDataSmoke();
				assets::CAssetRegistry* registry = G.GetAssetRegistry();
				const std::optional<assets::SRecordId> record =
					registry != nullptr ? registry->Live().Find(assets::GetIdOf(BlankSceneAsset)) : std::nullopt;
				assets::SAssetData scene;
				if (!record.has_value() || !registry->Live().GetRecord(*record, scene))
				{
					T.Log("  skip  Blank's data: this project has no Blank scene (no record of BlankScene.frt's GUID)");
					return;
				}
				data.bScene = true;
				data.ScenePath = scene.MountPath;
				data.SceneId = scene.Id;
				const ui::SLoadedAssetRow sceneRow = DescribeAsset(G, assets::GetIdOf(BlankSceneAsset));
				const ui::SLoadedAssetRow shapesRow = DescribeAsset(G, assets::GetIdOf(BlankShapesAsset));
				T.Check(
					sceneRow.State == assets::EAssetState::Ready && shapesRow.State == assets::EAssetState::Ready
						&& sceneRow.PublicRefs >= 1u && shapesRow.PrivateRefs >= 1u && sceneRow.Pins == 0u
						&& shapesRow.Pins == 0u,
					FString::Format(
						"Blank's scene and table are resident after BuildEditWorld: {} (public {}, private {}), {} (public {}, private {})",
						sceneRow.Name, sceneRow.PublicRefs, sceneRow.PrivateRefs, shapesRow.Name, shapesRow.PublicRefs,
						shapesRow.PrivateRefs));
			}
		},
		{
			17u, "inspector: Blank's scene",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				const SDataSmoke& data = GetDataSmoke();
				if (!data.bScene)
				{
					return;
				}
				const assets::CRegistryView& view = G.GetAssetRegistry()->Live();
				const std::optional<assets::SRecordId> record = view.Find(assets::GetIdOf(BlankSceneAsset));
				const std::optional<SInspectorTarget> target =
					record.has_value() ? MakeInspectorTarget(view, *record) : std::nullopt;
				T.Check(target.has_value(), FString::Format("the inspector can show {}", data.ScenePath));
				if (target.has_value())
				{
					E.GetInspector().Open(*target);
				}
			}
		},
		{
			20u, "inspector shows Blank's scene",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				const SDataSmoke& data = GetDataSmoke();
				if (!data.bScene)
				{
					return;
				}
				CInspectorPanel& inspector = E.GetInspector();
				assets::CDocumentAccess* access = inspector.GetAccess();
				const assets::CDataDocument* document = access != nullptr ? access->GetDocument() : nullptr;
				// What DrawReflectedObject draws: the scene's fields through the document accessor, in descriptor order.
				FString fields;
				if (access != nullptr)
				{
					(void)access->ForEachField("", [&] (const reflect::SReflectedField& Field)
					{
						fields += fields.IsEmpty() ? Field.Path : ", " + Field.Path;
					});
				}
				const std::optional<float> y = access != nullptr ? ReadVectorY(access->Read(EditedField)) : std::nullopt;
				const std::optional<float> payloadY = ReadPayloadY(G, assets::GetIdOf(BlankSceneAsset), EditedField);
				const bool bWriter = G.GetAssetRegistry()->IsWriter();
				T.Check(
					inspector.bOpen && document != nullptr && inspector.GetTarget().Id == data.SceneId
						&& access->IsReadOnly() == !bWriter && fields == "CameraTranslation, Shapes" && y.has_value()
						&& y == payloadY,
					FString::Format(
						"the inspector shows {} {} with its fields {} (CameraTranslation's y {}, as in the payload)",
						data.ScenePath, bWriter ? "editable (the scratch copy's writer)" : "read-only", fields,
						y.has_value() ? FString::Format("{}", *y) : FString("none")));
				T.Capture(G, "22_inspector");
			}
		},
		{
			21u, "inspector closed",
			[] (CEditorSmokeTest&, CEditor& E, CEngine&)
			{
				if (GetDataSmoke().bScene)
				{
					E.GetInspector().bOpen = false;
				}
			}
		},
		// The inspector over a material (M7 decision 26): Blank's Floor, read-only in place (the scratch copy's writer may
		// edit it); a project without it skips these.
		{
			22u, "inspector: Blank's Floor material",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G) { T.OpenFloorMaterial(E, G); }
		},
		{
			25u, "inspector shows Blank's Floor material",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G) { T.CheckFloorMaterial(E, G); }
		},
		{
			26u, "inspector closed again",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine&)
			{
				if (T.FloorMaterial.IsValid())
				{
					E.GetInspector().bOpen = false;
				}
			}
		},
		// The inspector over a material document with a base: (M9a decision 63): Demo's Duck_mat1.frt, read-only in place, the line
		// above its fields naming where the values it leaves out come from; a project without it skips these.
		{
			26u, "inspector: a material with a base",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G) { T.OpenBaseMaterial(E, G); }
		},
		{
			29u, "inspector names the material's base",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G) { T.CheckBaseMaterial(E, G); }
		},
		{
			30u, "docked",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				T.Check(E.GetViewport(EViewportTarget::Scene).GetFrame().bVisible, "the Scene view is visible");
				T.Check(!E.GetViewport(EViewportTarget::Game).GetFrame().bVisible, "the Game view is a background tab");
				T.Capture(G, "01_docked");
				E.Execute(EEditorCommand::ToggleMaximize, EViewportTarget::Game);
			}
		},
		// Transitions are captured on their first frame too: a glitch lasts exactly one.
		{
			31u, "maximize, first frame",
			[] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.Capture(G, "02_maximize_first_frame"); }
		},
		{
			60u, "maximized",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				T.Check(E.GetMaximizedViewport() == &E.GetViewport(EViewportTarget::Game), "the Game view is maximized");
				T.Check(E.GetViewport(EViewportTarget::Game).GetFrame().bVisible, "the maximized Game view is visible");
				T.Check(!E.GetViewport(EViewportTarget::Scene).GetFrame().bVisible, "the covered Scene view is not rendered");
				T.Capture(G, "03_maximized");
				E.Execute(EEditorCommand::ToggleMaximize, EViewportTarget::Game);
			}
		},
		{
			61u, "restore, first frame",
			[] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.Capture(G, "04_restore_first_frame"); }
		},
		{
			80u, "restored",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine&)
			{
				T.Check(E.GetMaximizedViewport() == nullptr, "nothing is maximized");
				T.Check(E.GetViewport(EViewportTarget::Game).GetFrame().bVisible, "the Game tab is selected");
				E.Execute(EEditorCommand::ToggleFullscreen, EViewportTarget::Scene);
			}
		},
		{
			82u, "fullscreen, first frame",
			[] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.Capture(G, "05_fullscreen_first_frame"); }
		},
		{
			120u, "fullscreen",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				T.Check(E.IsFullscreen() && G.GetWindow()->IsImmersive(), "the Scene view is fullscreen");
				const graphics::CRenderView& view = E.GetViewport(EViewportTarget::Scene).GetView();
				const graphics::CRenderer& renderer = *G.GetRenderer();
				T.Check(
					view.GetDisplayWidth() == renderer.GetBackBufferWidth()
						&& view.GetDisplayHeight() == renderer.GetBackBufferHeight(),
					"the fullscreen view covers the whole back buffer");
				T.Capture(G, "06_fullscreen");
				E.Execute(EEditorCommand::ToggleFullscreen);
			}
		},
		{
			121u, "windowed, first frame",
			[] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.Capture(G, "07_windowed_first_frame"); }
		},
		{
			150u, "windowed",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				T.Check(!E.IsFullscreen() && !G.GetWindow()->IsImmersive(), "the window is back to normal");
				T.Check(E.GetViewport(EViewportTarget::Scene).GetFrame().bVisible, "the Scene tab is selected again");
				T.Capture(G, "08_windowed");
				T.EditWorldHash = HashWorld(E.GetEditWorld());
				// V22: every slot as the first Play finds it; each Stop must leave it so (CompareAfterStop).
				GetDataSmoke().BeforePlay = SnapshotSlots(G);
				// M9a decision 45: the edit world's model handles and slots, which the clone must share.
				T.ReadEditWorldForPlay(E, G);
				E.Execute(EEditorCommand::Play);
			}
		},
		{
			151u, "play, first frame",
			[] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.Capture(G, "09_play_first_frame"); }
		},
		// The play session started at frame 151's commands and its world rendered once that frame: the clone shares handles.
		{
			152u, "play shares handles",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G) { T.CheckPlaySharesHandles(E, G); }
		},
		{
			190u, "playing",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				const CPlaySession& play = E.GetPlaySession();
				T.Check(play.IsPlaying() && !play.IsPaused(), "playing");
				T.Check(
					&E.GetActiveWorld() == play.GetWorld() && play.GetWorld() != &E.GetEditWorld(),
					"the viewports show the session's copy");
				T.Check(
					E.GetViewport(EViewportTarget::Game).GetFrame().bVisible
						&& E.GetViewport(EViewportTarget::Game).GetFrame().bFocused,
					"the Game view came forward with focus");
				T.Check(play.GetWorld()->Clock.SimulatedFrames > 0u, "the game simulates");
				T.PlayWorldHash = HashWorld(*play.GetWorld());
				T.Check(T.PlayWorldHash != T.EditWorldHash, "the session's world diverged from the edit world");
				T.Check(HashWorld(E.GetEditWorld()) == T.EditWorldHash, "the edit world is untouched while playing");
				T.Capture(G, "10_playing");
				// V22: the session's set preloads Blank's table through the session's game context, as game code would.
				SDataSmoke& data = GetDataSmoke();
				if (data.bScene && play.IsPlaying())
				{
					data.ShapesPublicBefore = DescribeAsset(G, assets::GetIdOf(BlankShapesAsset)).PublicRefs;
					const SGameContext context = play.MakeContext();
					const assets::SAssetId64 shapes[] = { assets::GetIdOf(BlankShapesAsset) };
					context.WorldAssets.Preload(shapes);
				}
				E.Execute(EEditorCommand::TogglePause);
			}
		},
		{
			200u, "paused",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				const CPlaySession& play = E.GetPlaySession();
				T.Check(play.IsPlaying() && play.IsPaused(), "paused");
				SDataSmoke& data = GetDataSmoke();
				if (data.bScene)
				{
					const ui::SLoadedAssetRow shapes = DescribeAsset(G, assets::GetIdOf(BlankShapesAsset));
					T.Check(
						shapes.PublicRefs == data.ShapesPublicBefore + 1u && shapes.State == assets::EAssetState::Ready
							&& HasSet(G, "Play"),
						FString::Format(
							"the session's set holds {}: its public refs rose by exactly 1 ({} -> {})", shapes.Name,
							data.ShapesPublicBefore, shapes.PublicRefs));
				}
				data.DuringPlay = SnapshotSlots(G);
				T.PausedFrames = play.GetWorld()->Clock.SimulatedFrames;
				E.Execute(EEditorCommand::Step);
			}
		},
		{
			210u, "stepped",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				const CPlaySession& play = E.GetPlaySession();
				T.Check(
					play.IsPaused() && play.GetWorld()->Clock.SimulatedFrames == T.PausedFrames + 1u,
					"Step advanced exactly one frame");
				T.Capture(G, "11_paused");
				E.Execute(EEditorCommand::Stop);
			}
		},
		{
			211u, "stop, first frame",
			[] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.Capture(G, "12_stop_first_frame"); }
		},
		{
			240u, "stopped",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				T.Check(!E.GetPlaySession().IsPlaying() && &E.GetActiveWorld() == &E.GetEditWorld(), "back in edit mode");
				T.Check(HashWorld(E.GetEditWorld()) == T.EditWorldHash, "Stop left the edit world exactly as Play found it");
				{
					const SDataSmoke& data = GetDataSmoke();
					const SAfterStop slots = CompareAfterStop(
						data.BeforePlay, SnapshotSlots(G), CountLiveDataSlots(G) - GetPlaySmoke().PlayDataSlots);
					T.Check(
						slots.bOk,
						FString::Format(
							"{}: every slot's counts and state are as before the first Play ({})", "after the first Stop",
							slots.Text));
					T.Check(!HasSet(G, "Play"), FString::Format("{}: no session set holds an asset", "after the first Stop"));
				}
				T.Capture(G, "13_stopped");
				E.Execute(EEditorCommand::ToggleMaximize, EViewportTarget::Game);
			}
		},
		// Closing a maximized viewport (here as the View menu does) must hand the editor back.
		{
			260u, "close while maximized",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine&)
			{
				T.Check(E.GetMaximizedViewport() == &E.GetViewport(EViewportTarget::Game), "the Game view is maximized");
				E.GetViewport(EViewportTarget::Game).bOpen = false;
			}
		},
		{
			262u, "closed",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine&)
			{
				T.Check(E.GetMaximizedViewport() == nullptr, "closing the maximized viewport restores the editor");
				T.Check(E.GetViewport(EViewportTarget::Scene).GetFrame().bVisible, "the Scene view shows again");
				E.GetViewport(EViewportTarget::Game).bOpen = true;
				E.Execute(EEditorCommand::ToggleMaximize, EViewportTarget::Scene);
			}
		},
		// Play while another viewport fills the editor: the Game view takes its place.
		{
			280u, "play over a maximized Scene view",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine&)
			{
				T.Check(E.GetMaximizedViewport() == &E.GetViewport(EViewportTarget::Scene), "the Scene view is maximized");
				E.Execute(EEditorCommand::Play);
			}
		},
		{
			290u, "play again: the session's set preloads",
			[] (CEditorSmokeTest&, CEditor& E, CEngine& G)
			{
				const CPlaySession& play = E.GetPlaySession();
				// V22: the session's set preloads Blank's table through the session's game context, as game code would.
				SDataSmoke& data = GetDataSmoke();
				if (data.bScene && play.IsPlaying())
				{
					data.ShapesPublicBefore = DescribeAsset(G, assets::GetIdOf(BlankShapesAsset)).PublicRefs;
					const SGameContext context = play.MakeContext();
					const assets::SAssetId64 shapes[] = { assets::GetIdOf(BlankShapesAsset) };
					context.WorldAssets.Preload(shapes);
				}
			}
		},
		{
			300u, "playing maximized",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				const SViewportFrame& game = E.GetViewport(EViewportTarget::Game).GetFrame();
				T.Check(
					E.GetMaximizedViewport() == &E.GetViewport(EViewportTarget::Game),
					"the Game view took the maximized place");
				T.Check(game.bVisible && game.bFocused, "... visible and focused");
				T.Capture(G, "14_playing_maximized");
				SDataSmoke& data = GetDataSmoke();
				if (data.bScene)
				{
					const ui::SLoadedAssetRow shapes = DescribeAsset(G, assets::GetIdOf(BlankShapesAsset));
					T.Check(
						shapes.PublicRefs == data.ShapesPublicBefore + 1u && shapes.State == assets::EAssetState::Ready
							&& HasSet(G, "Play"),
						FString::Format(
							"the session's set holds {}: its public refs rose by exactly 1 ({} -> {})", shapes.Name,
							data.ShapesPublicBefore, shapes.PublicRefs));
				}
				const FString slots = SnapshotSlots(G);
				T.Check(
					slots == data.DuringPlay,
					FString::Format(
						"every slot's counts and state at the same point of the second Play are the first's ({})",
						CompareSnapshots(data.DuringPlay, slots)));
				E.Execute(EEditorCommand::Stop);
			}
		},
		{
			320u, "done",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				T.Check(
					!E.GetPlaySession().IsPlaying() && HashWorld(E.GetEditWorld()) == T.EditWorldHash,
					"stopped, edit world unchanged");
				{
					const SDataSmoke& data = GetDataSmoke();
					const SAfterStop slots = CompareAfterStop(
						data.BeforePlay, SnapshotSlots(G), CountLiveDataSlots(G) - GetPlaySmoke().PlayDataSlots);
					T.Check(
						slots.bOk,
						FString::Format(
							"{}: every slot's counts and state are as before the first Play ({})", "after the second Stop",
							slots.Text));
					T.Check(!HasSet(G, "Play"), FString::Format("{}: no session set holds an asset", "after the second Stop"));
				}
			}
		},
		// ---- input bindings, end to end ----
		{
			330u, "shipped bindings",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				const CEditorInput& input = E.GetInput();
				T.Check(input.HasDefaults() && input.GetProblems().empty(), "the shipped input config reads without problems");
				T.Check(
					input.GetShortcutText(EEditorCommand::TogglePlay) == "Ctrl+P"
						&& input.GetShortcutText(EEditorCommand::ExitFullscreen) == "Escape",
					"TogglePlay is Ctrl+P, ExitFullscreen is Escape");
				T.InputGeneration = input.GetGeneration();
				// Overrides are re-read when the file watcher reports them: on for these steps, and for the
				// overrides' directory alone - the run may be in the engine checkout, whose shaders, materials
				// and input a developer may be editing meanwhile.
				T.WatchFiles(G, true, { T.OutputDir });
				const assets::CFileWatcherService* watcher = G.GetFileWatcher();
				T.Check(
					watcher != nullptr && watcher->GetStats().Roots == 1u,
					"... watching the overrides' directory and nothing else");
				PostCtrlP(G, true);
			}
		},
		{
			335u, "Ctrl+P",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				T.Check(E.GetPlaySession().IsPlaying(), "a posted Ctrl+P starts play");
				PostCtrlP(G, false);
			}
		},
		{ 338u, "Ctrl+P again", [] (CEditorSmokeTest&, CEditor&, CEngine& G) { PostCtrlP(G, true); } },
		{
			343u, "Ctrl+P stopped",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				T.Check(!E.GetPlaySession().IsPlaying(), "... and stops it");
				PostCtrlP(G, false);
				T.WriteInputOverrides("[Commands]\nTogglePlay=F5\n");
				T.FlushWatcher(G, T.OutputDir, "the override written");
			}
		},
		{
			400u, "user override",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				const CEditorInput& input = E.GetInput();
				T.Check(
					input.GetGeneration() > T.InputGeneration && input.GetShortcutText(EEditorCommand::TogglePlay) == "F5",
					"an override written while the editor runs is picked up");
				T.InputGeneration = input.GetGeneration();
				PostKey(G, VK_F5, 0x3F, false, true);
			}
		},
		{
			403u, "F5",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				T.Check(E.GetPlaySession().IsPlaying(), "the overriding chord plays");
				PostKey(G, VK_F5, 0x3F, false, false);
				PostKey(G, VK_F5, 0x3F, false, true);
			}
		},
		{
			406u, "F5 again",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				T.Check(!E.GetPlaySession().IsPlaying(), "... and stops");
				PostKey(G, VK_F5, 0x3F, false, false);
				PostCtrlP(G, true);
			}
		},
		{
			409u, "Ctrl+P unbound",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				T.Check(!E.GetPlaySession().IsPlaying(), "the overridden chord no longer plays");
				PostCtrlP(G, false);
				T.WriteInputOverrides("[Commands]\nTogglePlay=Bogus\n[Nonsense]\nX=1\n");
				T.FlushWatcher(G, T.OutputDir, "the bad override written");
			}
		},
		{
			470u, "bad override",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				const CEditorInput& input = E.GetInput();
				T.Check(
					input.GetGeneration() > T.InputGeneration && input.GetProblems().size() == 2u
						&& input.GetChords(EEditorCommand::TogglePlay).empty(),
					"an unreadable chord and an unknown section are reported, and the binding is dropped");
				T.InputGeneration = input.GetGeneration();
				std::error_code ec;
				std::filesystem::remove(T.OutputDir / "EditorInput.ini", ec);
				T.FlushWatcher(G, T.OutputDir, "the override removed");
			}
		},
		{
			530u, "override removed",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				const CEditorInput& input = E.GetInput();
				T.Check(
					input.GetGeneration() > T.InputGeneration && input.GetProblems().empty()
						&& input.GetShortcutText(EEditorCommand::TogglePlay) == "Ctrl+P",
					"removing the override restores the shipped binding");
				T.WatchFiles(G, false);
				E.Execute(EEditorCommand::ResetLayout);
			}
		},
		{
			550u, "keyboard navigation",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				T.Check(E.GetViewport(EViewportTarget::Scene).GetFrame().bFocused, "the Scene view has focus");
				T.CameraStart = E.GetSceneCamera().Transform.GetTranslation();
				PostKey(G, VK_UP, 0x48, true, true);
			}
		},
		{
			580u, "Up held",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				const Vector3f moved = E.GetSceneCamera().Transform.GetTranslation() - T.CameraStart;
				const Vector3f forward = E.GetSceneCamera().GetLookDirection();
				T.Check(
					moved.x * forward.x + moved.y * forward.y + moved.z * forward.z > 0.2f,
					"Up moves the focused Scene camera forward, no mouse button needed");
				T.ReleaseSpeed = Distance(E.GetSceneCameraController().GetVelocity(), Vector3f(0.0f, 0.0f, 0.0f));
				PostKey(G, VK_UP, 0x48, true, false);
			}
		},
		{
			640u, "Up released",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine&)
			{
				const float speed = Distance(E.GetSceneCameraController().GetVelocity(), Vector3f(0.0f, 0.0f, 0.0f));
				T.Check(T.ReleaseSpeed > 1.0f && speed < T.ReleaseSpeed * 0.5f, "released, it slows down");
			}
		},
		// A second at the very least, even at 250 frames per second.
		{
			900u, "Up stopped",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine&)
			{
				T.Check(
					Distance(E.GetSceneCameraController().GetVelocity(), Vector3f(0.0f, 0.0f, 0.0f)) == 0.0f,
					"... and comes to a stop");
			}
		},
		// ---- game module hot reload: a build stood in for by a newer write time ----
		{
			910u, "rebuild in edit mode",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				T.GameReloads = E.GetGameReloads();
				T.EditEntities = E.GetEditWorld().GetEntities().Count();
				T.TouchGameBuild(E, G);
			}
		},
		{
			915u, "reloaded in edit mode",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				if (!T.bCanReload)
				{
					return;
				}
				T.Check(
					E.GetGameReloads() == T.GameReloads + 1u && E.GetGameModule().IsLoaded(),
					"a newer build of the game module is loaded");
				T.Check(E.GetEditWorld().GetEntities().Count() == T.EditEntities, "... and has built the edit world again");
				T.ArmMaterialEntriesCheck(G, "a module reload in edit mode");
				T.Capture(G, "15_reloaded");
				E.Execute(EEditorCommand::Play);
			}
		},
		{
			945u, "rebuild while playing",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				if (!T.bCanReload)
				{
					return;
				}
				const CPlaySession& play = E.GetPlaySession();
				T.Check(play.IsPlaying() && play.GetWorld()->Clock.SimulatedFrames > 0u, "the reloaded game plays");
				T.GameReloads = E.GetGameReloads();
				T.TouchGameBuild(E, G);
			}
		},
		{
			950u, "reloaded while playing",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				if (!T.bCanReload)
				{
					return;
				}
				T.Check(E.GetGameReloads() == T.GameReloads + 1u, "a newer build is loaded during play");
				T.Check(!E.GetPlaySession().IsPlaying() && &E.GetActiveWorld() == &E.GetEditWorld(), "... which stops play");
				T.Check(E.GetEditWorld().GetEntities().Count() == T.EditEntities, "... and builds the edit world again");
				T.ArmMaterialEntriesCheck(G, "a module reload during play");
				T.Capture(G, "16_reloaded_from_play");
				E.Execute(EEditorCommand::Play);
			}
		},
		{
			980u, "playing after a reload",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				if (!T.bCanReload)
				{
					return;
				}
				const CPlaySession& play = E.GetPlaySession();
				T.Check(play.IsPlaying() && play.GetWorld()->Clock.SimulatedFrames > 0u, "play starts again on the new build");
				T.Capture(G, "17_playing_after_reload");
				E.Execute(EEditorCommand::Stop);
			}
		},
		{
			1000u, "stopped after a reload",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine&)
			{
				if (T.bCanReload)
				{
					T.Check(!E.GetPlaySession().IsPlaying(), "stopped");
				}
			}
		},
		// Text beyond ASCII in the editor's own widgets: the Editor panel's entity combo and name
		// field show the selected entity's name. A project whose names are all ASCII skips this.
		// A capture is of the frame it is asked in: the next selection waits a frame.
		{
			1010u, "entity names beyond ASCII",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine&) { T.SelectNamedEntity(E, 0u); }
		},
		{
			1020u, "first such name",
			[] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.CaptureNamedEntity(G, 0u, "18_entity_name_1"); }
		},
		{ 1021u, "second such name", [] (CEditorSmokeTest& T, CEditor& E, CEngine&) { T.SelectNamedEntity(E, 1u); } },
		{
			1030u, "second such name, shown",
			[] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.CaptureNamedEntity(G, 1u, "19_entity_name_2"); }
		},
		{ 1031u, "third such name", [] (CEditorSmokeTest& T, CEditor& E, CEngine&) { T.SelectNamedEntity(E, 2u); } },
		{
			1040u, "third such name, shown",
			[] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.CaptureNamedEntity(G, 2u, "20_entity_name_3"); }
		},
		{ 1041u, "names done", [] (CEditorSmokeTest&, CEditor& E, CEngine&) { E.GetTools().SelectEntity(-1); } },
		// ---- [Editor] SmokeTestEdits: a scratch copy's files edited, and reloaded through the watcher ----
		{ 1050u, "file edits", [] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.BeginFileEdits(G); } },
		// The material's reload is polled each frame from here (UpdateMaterialReload), at most DataEditTimeoutSeconds.
		{ 1051u, "edit a material", [] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.EditMaterial(G); } },
		{ 1061u, "edit a shader include", [] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.EditShaderInclude(G); } },
		{ 1070u, "programs rebuilt", [] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.CheckProgramsRebuilt(G); } },
		// The lifecycle, live (§4.7): a file added with no meta gets one from this writer, through /Project's provider.
		{ 1080u, "add a metaless file", [] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.BeginMetaCreation(G); } },
		// The Data Browser over a table the copy gains: its $rowType is not registered, so the table is TYPE001 and its rows are
		// gathered schema-free; `rows table:SmokeTable` lists them, and the open panel draws them.
		{
			1090u, "Data Browser table",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				if (!T.bCanEditFiles)
				{
					return;
				}
				assets::CAssetRegistry* registry = G.GetAssetRegistry();
				const std::filesystem::path file = paths::GetProjectContentDir() / FStringView(SmokeTableName).ToPath();
				FString error;
				T.Check(
					platform::WriteFileAtomic(file, FStringView(SmokeTableText), true, &error),
					FString::Format("{} written to Content/{}", SmokeTableName, error.IsEmpty() ? FString() : ": " + error));
				const std::optional<FString> mountPath = registry->GetMounts().ToMountPath(file);
				const FString scanned[] = { mountPath.value_or(FString()) };
				T.Check(
					mountPath.has_value() && registry->ScanPathsSynchronous(scanned, 30.0),
					FString::Format("the registry scanned {}", SmokeTableName));
				bool bType001 = false;
				if (mountPath.has_value())
				{
					registry->Live().ForEachDiagnosticAt(
						mountPath->View(), [&] (assets::EProblemSource, const SDiagnostic& Problem)
					{
						bType001 = bType001 || Problem.Code == assets::Type001;
					});
				}
				CDataBrowserPanel& browser = E.GetDataBrowser();
				browser.SetQuery(SmokeTableQuery);
				browser.bOpen = true;
				const bool bRan = browser.RefreshNow(G);
				const assets::CDataView* view = browser.GetView();
				T.Check(
					bType001 && bRan && view != nullptr && view->GetError().IsEmpty() && view->GetMatched() == SmokeTableRows
						&& view->GetFetchedCount() == SmokeTableRows,
					FString::Format(
						"the Data Browser lists {} row(s) of {}, a table whose $rowType is not registered (TYPE001: {})",
						view != nullptr ? view->GetMatched() : 0u, SmokeTableQuery, bType001 ? "yes" : "no"));
			}
		},
		{
			1095u, "Data Browser drawn",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				if (!T.bCanEditFiles)
				{
					return;
				}
				CDataBrowserPanel& browser = E.GetDataBrowser();
				T.Check(
					browser.GetDrawnRows() == SmokeTableRows,
					FString::Format("the open Data Browser drew {} row(s)", browser.GetDrawnRows()));
				T.Capture(G, "21_data_browser");
				browser.bOpen = false;
			}
		},
		// The inspector edits Blank's scene (M6 piece L6, V19's smoke half), stepped every frame by UpdateDataEdits: an unsaved
		// edit shows in the payload, survives a module reload, and Undo restores it; Redo and Save write the canonical file.
		{
			1100u, "inspector edits",
			[] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
			{
				if (!T.bCanEditFiles)
				{
					return;   // the file edits' step said why
				}
				SDataSmoke& data = GetDataSmoke();
				if (!data.bScene)
				{
					T.Log("  skip  inspector edits: this project has no Blank scene");
					return;
				}
				const std::optional<std::filesystem::path> file =
					G.GetAssetRegistry()->GetMounts().FromMountPath(data.ScenePath);
				data.File = file.value_or(std::filesystem::path());
				data.FileText = ReadFileText(data.File);
				const bool bTemplate = data.FileText.Contains(CameraLines[0]);
				data.From = bTemplate ? 0u : 1u;
				const bool bKnown = bTemplate || data.FileText.Contains(CameraLines[1]);
				T.Check(
					bKnown,
					FString::Format(
						"{} holds one of the two camera lines the edits toggle between ('{}')", data.ScenePath,
						CameraLines[0]));
				if (!bKnown)
				{
					return;
				}
				const assets::CRegistryView& view = G.GetAssetRegistry()->Live();
				const std::optional<assets::SRecordId> record = view.Find(assets::GetIdOf(BlankSceneAsset));
				if (const std::optional<SInspectorTarget> target =
					record.has_value() ? MakeInspectorTarget(view, *record) : std::nullopt)
				{
					E.GetInspector().Open(*target);
				}
				data.Step = SDataSmoke::EStep::AwaitDocument;
				data.Deadline = platform::MakeDeadline(DataEditTimeoutSeconds);
			}
		},
		// The inspector edits a material (M7 decision 26), stepped every frame by UpdateMaterialInspectorEdit once the scene's
		// edits are done: an unsaved edit of its roughness shows in the live material, Undo restores it, Redo and Save write
		// the canonical file.
		{
			1110u, "inspector edits a material",
			[] (CEditorSmokeTest& T, CEditor&, CEngine&) { T.BeginMaterialInspectorEdit(); }
		},
		// The texture edits (asset-manager M8: decisions 19, 12, 33), stepped every frame by UpdateTextureEdits once the other
		// file edits are done: a texture reloaded, a material's albedo switched between two textures with no leak, and the
		// budget pressure over an entity's textures.
		{
			1120u, "texture edits",
			[] (CEditorSmokeTest& T, CEditor&, CEngine&)
			{
				if (!T.bCanEditFiles)
				{
					if (!T.DccStage.empty())
					{
						T.Log("  skip  dcc: the DCC step edits a scratch copy's files alone");
					}
					return;   // the file edits' step said why
				}
				STextureSmoke& textures = GetTextureSmoke();
				textures.Edit = STextureSmoke::EEdit::AwaitOthers;
				// The other file edits and then the model reload (its two reloads) come first.
				textures.EditDeadline = platform::MakeDeadline(TextureStepTimeoutSeconds * 3.0);
				// M9a decision 33: the model reload first (UpdateModelEdits), which the texture edits wait for.
				SModelSmoke& models = GetModelSmoke();
				models.Step = SModelSmoke::EStep::AwaitOthers;
				models.Deadline = platform::MakeDeadline(TextureStepTimeoutSeconds * 2.0);
				// Asset-manager M9c (piece V): the DCC sources after the model reload and before the texture edits ([Editor]
				// SmokeTestDcc names their stage; without it no DCC step runs). The texture edits wait for it too, so they get its time.
				if (!T.DccStage.empty())
				{
					SDccSmoke& dcc = GetDccSmoke();
					dcc.Stage = T.DccStage;
					dcc.Step = SDccSmoke::EStep::AwaitOthers;
					dcc.Deadline = platform::MakeDeadline(TextureStepTimeoutSeconds * 2.0);
					textures.EditDeadline =
						platform::MakeDeadline(TextureStepTimeoutSeconds * 3.0 + DccBlenderStepTimeoutSeconds * 8.0);
				}
			}
		},
	};

	if (bBrowserOnly)
	{
		NextStep = static_cast<uint32>(std::size(steps));
	}

	// Hitches: the longest frame between two steps goes into the log with the next step.
	LongestFrameMs = (std::max)(LongestFrameMs, Engine.GetClock().GetDeltaSeconds() * 1000.0f);
	if (MetaStep == EMetaStep::AwaitProvider || MetaStep == EMetaStep::AwaitMeta)
	{
		UpdateMetaCreation(Engine);
	}
	UpdateMaterialReload(Engine);
	UpdateMaterialEntriesCheck(Engine);
	UpdateModuleReloadFigures(Editor, Engine);
	SDataSmoke& data = GetDataSmoke();
	const bool bDataEdits = data.Step != SDataSmoke::EStep::Idle && data.Step != SDataSmoke::EStep::Done;
	if (bDataEdits)
	{
		UpdateDataEdits(
			Editor, Engine, [this] (bool bPassed, FStringView What) { Check(bPassed, What); },
			[&] { TouchGameBuild(Editor, Engine, true); });
	}
	UpdateMaterialInspectorEdit(Editor, Engine);
	const auto check = [this] (bool bPassed, FStringView What) { Check(bPassed, What); };
	const auto log = [this] (FStringView Line) { Log(Line); };
	UpdateTextureChecks(Engine, check, log);
	UpdateMeshChecks(Engine, check, log);
	const bool bOtherEdits = MetaStep == EMetaStep::AwaitProvider || MetaStep == EMetaStep::AwaitMeta || bDataEdits
		|| bAwaitingMaterialReload
		|| (InspectorEditStep != EInspectorEditStep::Idle && InspectorEditStep != EInspectorEditStep::Done)
		|| !EntriesCheckAfter.IsEmpty();
	const auto flush = [this, &Engine] (const std::filesystem::path& Directory, FStringView What)
	{
		FlushWatcher(Engine, Directory, What);
	};
	const auto watch = [this, &Engine] (bool bOn)
	{
		WatchFiles(Engine, bOn, { paths::GetProjectDir(), paths::GetShaderRootDir() });
	};
	UpdateModelEdits(Engine, bOtherEdits, check, log, flush, watch);
	UpdateDccSmoke(Engine, bOtherEdits || AreModelEditsPending(), check, log, flush, watch);
	UpdateTextureEdits(
		Editor, Engine, bOtherEdits || AreModelEditsPending() || AreDccStepsPending(), check, log, flush, watch);
	while (NextStep < std::size(steps) && frame >= steps[NextStep].Frame)
	{
		const SStep& step = steps[NextStep++];
		Log(FString::Format(
			"step: {} (frame {}, longest frame since the last step {:.1f} ms)", step.Name, frame, LongestFrameMs));
		LongestFrameMs = 0.0f;
		step.Run(*this, Editor, Engine);
	}

	// Done: quit once the captures are on disk and nothing is awaited.
	const bool bAwaiting = MetaStep == EMetaStep::AwaitProvider || MetaStep == EMetaStep::AwaitMeta
		|| (data.Step != SDataSmoke::EStep::Idle && data.Step != SDataSmoke::EStep::Done) || bAwaitingMaterialReload
		|| (InspectorEditStep != EInspectorEditStep::Idle && InspectorEditStep != EInspectorEditStep::Done)
		|| !EntriesCheckAfter.IsEmpty() || AreTextureChecksPending() || AreMeshChecksPending()
		|| (GetTextureSmoke().Edit != STextureSmoke::EEdit::Idle
			&& GetTextureSmoke().Edit != STextureSmoke::EEdit::Done)
		|| GetTextureSmoke().bWatching || AreModelEditsPending() || AreDccStepsPending() || GetReloadSmoke().bArmed;
	const double now = platform::TimestampToSeconds(platform::ReadTimestamp());
	if (NextStep == std::size(steps) && !bAwaiting)
	{
		// What the browser's steps are depends on who may write the project and on its version control.
		assets::CAssetRegistry* const registry = Engine.GetAssetRegistry();
		const assets::CAssetRepairs* const repairs = registry != nullptr ? registry->GetRepairs() : nullptr;
		if (!bBrowserAdded && (repairs == nullptr || repairs->AreProvidersSettled()))
		{
			bBrowserAdded = true;
			AddBrowserSteps(Editor, Engine);
		}
		Sequence.Update(now, check, log);
	}
	if (NextStep == std::size(steps) && !bFinished && !bAwaiting && bBrowserAdded && Sequence.IsDone()
		&& !Engine.GetRenderer()->HasPendingCaptures())
	{
		bFinished = true;
		// V20's smoke half (M6 piece L6): only the edit world's set holds Blank's scene, so the exit drops it to the soft
		// cache with the world (CEditor::ShutDown), where the exit barrier releases its payload: the "[assets] exit:
		// released <n> game payloads, 0 leaked" line after this.
		if (data.bScene)
		{
			FString residency;
			Engine.GetAssets().ExplainResidency(assets::GetIdOf(BlankSceneAsset), residency);
			const ui::SLoadedAssetRow scene = DescribeAsset(Engine, assets::GetIdOf(BlankSceneAsset));
			Check(
				scene.State == assets::EAssetState::Ready && scene.PublicRefs == 1u
					&& residency.Contains("set World: holds it") && !HasSet(Engine, "Play"),
				FString::Format(
					"at exit only the edit world's set holds {} (public {}): it drops to the soft cache "
					"with the world, and the exit barrier releases its payload",
					scene.Name, scene.PublicRefs));
		}
		// Glyphs are rasterised as text first needs them: the atlas grows with what the run drew.
		const ImTextureData* atlas = ImGui::GetIO().Fonts->TexData;
		Log(FString::Format("UI font atlas: {}x{}", atlas->Width, atlas->Height));
		Log(Failures == 0u ? "PASSED" : FString::Format("FAILED: {} check(s)", Failures));
		if (Sequence.CloseEditor(now, Failures != 0u, log))
		{
			bFinished = false;   // the step quits; if it does not in time, that fails and the run ends here after all
		}
		else
		{
			Engine.RequestQuit(Failures == 0u ? 0 : 2);
		}
	}
}

void CEditorSmokeTest::UpdateOwnerRestart (CEngine& Engine)
{
	// Asset-manager M8 decision 25's evidence: a start of the scratch copy as its owner (the copy's asset writer: [Editor]
	// SmokeTestEdits on a copy outside the engine checkout, CAutomation::IsScratchEditRun), closed through its window - a
	// WM_CLOSE posted to its own message queue, as a person's click on the close box sends it - once the asset manager is
	// idle after the world's build, so the exit runs the order a person's close does (decision 6: the exit snapshot, the
	// BuildState appends of the run). FRT.bat verify starts the copy so twice and reads the second start's builds line.
	if (OwnerDeadline == 0u)
	{
		OwnerDeadline = platform::MakeDeadline(TextureIdleTimeoutSeconds);
		const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
		Check(
			CAutomation::IsScratchEditRun(Engine.GetConfig(), paths::GetProjectDir(), paths::GetEngineDir())
				&& registry != nullptr && registry->IsWriter(),
			FString::Format(
				"owner restart: the run is the scratch copy's asset writer ({})",
				FString::FromPath(paths::GetProjectDir())));
	}
	if (bFinished)
	{
		return;   // the WM_CLOSE is on its way
	}
	const graphics::CGpuScene& scene = Engine.GetRenderer()->GetScene();
	OwnerIdleFrames = scene.IsStreamingIdle() && scene.GetUpdateCount() > 0u ? OwnerIdleFrames + 1u : 0u;
	if (Failures != 0u || platform::ReadTimestamp() >= OwnerDeadline)
	{
		if (Failures == 0u)
		{
			Check(
				false,
				FString::Format("owner restart: the asset manager is idle within {} s", TextureIdleTimeoutSeconds));
		}
		bFinished = true;
		Log(FString::Format("FAILED: {} check(s)", Failures));
		Engine.RequestQuit(2);
		return;
	}
	if (OwnerIdleFrames < 2u)
	{
		return;
	}
	bFinished = true;
	Check(
		true,
		FString::Format(
			"owner restart: idle at frame {}; closing through its window (WM_CLOSE)", Engine.GetFrameIndex()));
	::PostMessageW(Engine.GetWindow()->GetHandle(), WM_CLOSE, 0, 0);
}

void CEditorSmokeTest::CheckAssetRegistry (CEditor& Editor, CEngine& Engine)
{
	assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr)
	{
		Log("  skip  no asset registry runs ([Assets] Registry=0)");
		return;
	}
	const assets::SInitialScanReport& report = registry->GetInitialScanReport();
	Check(
		registry->IsInitialScanComplete() && report.bComplete,
		FString::Format(
			"registry: {} records, initial scan {:.0f} ms", registry->Live().GetRecordCount(), report.TotalMs));
	// Recorded by the first BuildWorld itself: a scan that completes by this frame anyway (the Demo's takes less than
	// the window's start-up) proves nothing about the wait before it.
	Check(
		Editor.WasInitialScanCompleteAtFirstBuildWorld(),
		"the initial scan was complete when the first BuildWorld ran");
	Check(
		registry->Exists(assets::SAssetId {}) == assets::EExists::No,
		"the registry answers Exists with Yes or No once its scan is complete");
	// CEngine::StartUp hands the registry its DDC (4d): the tree cache keeps parsed documents there, so a re-gather after a
	// type change parses nothing. Without a DDC (one that could not be opened) neither has one.
	if (Engine.GetDerivedDataCache() != nullptr)
	{
		Check(registry->GetDerivedDataCache() == Engine.GetDerivedDataCache(), "registry tree cache: the engine's DDC");
	}
	else
	{
		Log("  skip  registry tree cache: the engine has no DDC");
	}
	Editor.GetContentBrowser().GoTo({}, kBrowserQuery);
}

void CEditorSmokeTest::CheckContentBrowser (CEditor& Editor, CEngine& Engine)
{
	assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr)
	{
		return;
	}
	// What the registry itself answers, against what the browser shows below every folder.
	std::vector<assets::SRecordId> records;
	const std::optional<uint32> matched = registry->Live().RunText(kBrowserQuery, records);
	const ui::AssetBrowser_T* const browser = Editor.GetContentBrowser().GetBrowser();
	const assets::CDataView* const shown = browser != nullptr ? &browser->GetPane().GetData() : nullptr;
	Check(
		shown != nullptr && shown->GetError().IsEmpty() && shown->GetShownRevision() == registry->GetRevision(),
		"the Content Browser searched the current revision");
	Check(
		browser != nullptr && matched.has_value() && browser->GetQuery() == kBrowserQuery
			&& browser->GetPane().GetAssetCount() == *matched,
		FString::Format(
			"the Content Browser finds {} asset(s) with {}",
			browser != nullptr ? browser->GetPane().GetAssetCount() : 0u, kBrowserQuery));
}

void CEditorSmokeTest::CheckProblemsPanel (CEditor& Editor, CEngine& Engine)
{
	assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr)
	{
		return;
	}
	// A list made now, on a worker as the panel always makes it, against what validate's function returns for the same
	// options over the same revision.
	CAssetProblemsPanel& panel = Editor.GetProblemsPanel();
	panel.RefreshNow(Editor.MakeContext());
	const std::shared_ptr<const assets::CRegistryView> view = registry->Acquire();
	std::vector<SDiagnostic> expected;
	const assets::SValidateOptions options = assets::MakeProblemListOptions(
		*registry, Engine.GetAssetStage()->GetCodeUses(), Engine.GetAssetStage()->GetVcsStatusTable());
	assets::RunValidation(*view, options, expected);
	const std::vector<assets::SProblemEntry>& entries = panel.GetEntries();
	bool bSame = panel.GetShownRevision() == view->GetRevision() && entries.size() == expected.size();
	for (size_t i = 0u; bSame && i < entries.size(); ++i)
	{
		bSame = entries[i].Problem == expected[i];
	}
	const assets::SValidationCounts counts = assets::CountValidation(expected);
	panel.SetFilter(assets::SProblemFilter {});
	// The panel's options, which are validate's but for the providers: the lifecycle's, none where no lifecycle runs.
	const size_t providers = options.Providers.size();
	Check(
		bSame,
		FString::Format(
			"the Asset problems panel lists {} problem(s) in {} asset(s), as RunValidation does with its options "
			"({} error(s), {} warning(s), {} info; {} mount(s) ask a VCS)",
			entries.size(), panel.GetGroups().size(), counts.Errors, counts.Warnings, counts.Infos, providers));
	if (!bSame)
	{
		for (const SDiagnostic& problem : expected)
		{
			Log(FString::Format(
				"  validate: {} {} {}", FormatDiagnosticCode(problem.Code), problem.Subject, problem.Message));
		}
		for (const assets::SProblemEntry& entry : entries)
		{
			Log(FString::Format(
				"  panel:    {} {} {}", FormatDiagnosticCode(entry.Problem.Code), entry.Problem.Subject,
				entry.Problem.Message));
		}
	}

	// Every entry's fix-its through the editor's own context, and one a META001 on /Engine offers where this process does
	// not write /Engine (edit [14]): the `assets fix --engine` command, shown and copied. A process that writes nothing can
	// apply none of them.
	const assets::SProblemFixContext context { &registry->GetMounts(), registry->GetRepairs(), &registry->Live() };
	uint32 offered = 0u;
	uint32 enabled = 0u;
	const auto count = [&] (const std::vector<assets::SProblemFixIt>& FixIts)
	{
		for (const assets::SProblemFixIt& fix : FixIts)
		{
			++offered;
			enabled += fix.Kind == assets::EProblemFixKind::Apply && fix.Disabled.IsEmpty() ? 1u : 0u;
		}
	};
	for (const assets::SProblemEntry& entry : entries)
	{
		count(assets::GetProblemFixIts(entry.Problem, context));
	}
	const auto engine = std::find_if(
		registry->GetMounts().GetMounts().begin(), registry->GetMounts().GetMounts().end(),
		[] (const assets::SMount& Mount) { return Mount.Kind == assets::EMountKind::Engine; });
	if (engine != registry->GetMounts().GetMounts().end()
		&& (registry->GetRepairs() == nullptr || registry->GetRepairs()->GetWriterOf(engine->Id) == nullptr))
	{
		SDiagnostic probe;
		probe.Code = assets::Meta001;
		probe.Severity = ESeverity::Error;
		probe.Subject = FString::Format("/{}/SmokeProbe.png", engine->Name);
		const std::vector<assets::SProblemFixIt> fixIts = assets::GetProblemFixIts(probe, context);
		count(fixIts);
		const FString command = FString::Format(
			"\"{}\" assets fix --engine", FString::FromPath((engine->OwnerRoot / "FRT.bat").make_preferred()));
		const auto copy = std::find_if(
			fixIts.begin(), fixIts.end(),
			[] (const assets::SProblemFixIt& Fix) { return Fix.Kind == assets::EProblemFixKind::Copy; });
		Check(
			copy != fixIts.end() && copy->Text == command
				&& std::count_if(
					fixIts.begin(), fixIts.end(),
					[] (const assets::SProblemFixIt& Fix) { return Fix.Kind == assets::EProblemFixKind::Copy; }) == 1,
			FString::Format(
				"a META001 on /{} offers {}", engine->Name, copy != fixIts.end() ? copy->Text : FString("no command")));
	}
	// Every host's registry runs the meta lifecycle (CEngine::StartUp): the writer's repairs /Project, a reader's only
	// reports (its META001 and the rest), so a metaless file is a problem in a read-only editor too.
	assets::CAssetRepairs* repairs = registry->GetRepairs();
	if (!registry->IsWriter())
	{
		Check(
			offered > 0u && enabled == 0u,
			FString::Format("the read-only editor offers {} fix-it(s) and none it could apply", offered));
		Check(
			repairs != nullptr && repairs->GetWriter() == nullptr
				&& repairs->GetWriterOf(assets::ProjectMountId) == nullptr,
			"the read-only registry runs the meta lifecycle, reporting only");
	}
	else
	{
		Check(
			repairs != nullptr && repairs->GetWriterOf(assets::ProjectMountId) != nullptr,
			"the writer's registry runs the meta lifecycle, repairing /Project");
	}

	ImGui::SetWindowFocus(CAssetProblemsPanel::Name);
	if (entries.empty())
	{
		Log("  skip  no asset problem to filter or go to");
		return;
	}
	// Filtered by the first entry's code: exactly the entries of that code are left.
	assets::SProblemFilter filter;
	filter.Code = FormatDiagnosticCode(entries.front().Problem.Code);
	panel.SetFilter(filter);
	size_t shown = 0u;
	for (const assets::SProblemGroup& group : panel.GetGroups())
	{
		shown += group.Entries.size();
	}
	const size_t ofCode = static_cast<size_t>(std::count_if(
		entries.begin(), entries.end(),
		[&] (const assets::SProblemEntry& Entry) { return Entry.Problem.Code == entries.front().Problem.Code; }));
	Check(
		shown == ofCode,
		FString::Format(
			"the Asset problems panel filtered by code {} shows its {} problem(s)",
			filter.Code.IsEmpty() ? "(none)" : filter.Code, ofCode));
	panel.SetFilter(assets::SProblemFilter {});

	// "Go to" an entry that the browser shows, having no panel of its own: one with a record if there is one, else the first.
	GoToEntry.reset();
	for (const assets::SProblemEntry& entry : entries)
	{
		if (!CAssetProblemsPanel::HasPanel(registry->Live(), entry)
			&& (!GoToEntry.has_value() || (GoToEntry->Type.IsEmpty() && !entry.Type.IsEmpty())))
		{
			GoToEntry = entry;   // the entry itself: a later list may hold it at another index
		}
	}
	if (!GoToEntry.has_value())
	{
		Log("  skip  every asset problem is of something with a panel of its own");
	}
}

void CEditorSmokeTest::GoToProblem (CEditor& Editor)
{
	if (GoToEntry.has_value())
	{
		Editor.GetProblemsPanel().GoTo(Editor.MakeContext(), *GoToEntry);
	}
}

void CEditorSmokeTest::CheckProblemsDrawn (CEditor& Editor)
{
	const CAssetProblemsPanel& panel = Editor.GetProblemsPanel();
	if (panel.GetEntries().empty())
	{
		return;
	}
	Check(
		panel.GetRowsDrawn() > 0u,
		FString::Format(
			"the Asset problems panel drew {} row(s) of {} group(s) last frame", panel.GetRowsDrawn(),
			panel.GetGroups().size()));
}

void CEditorSmokeTest::CheckProblemsGoTo (CEditor& Editor, CEngine& Engine)
{
	assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	const ui::AssetBrowser_T* const browser = Editor.GetContentBrowser().GetBrowser();
	if (registry == nullptr || browser == nullptr || !GoToEntry.has_value())
	{
		return;
	}
	// An asset is selected in its folder; a folder is gone into; of a file that is gone, its folder is shown.
	const FStringView folder = browser->GetSearch().Folder;
	assets::SAssetData selected;
	const EditorContext_H context = Editor.MakeContext();
	const assets::SelectionEntry_D* const focused = context.Selection.GetFocused();
	const std::optional<assets::SRecordId> record =
		focused != nullptr ? context.View->Find(focused->Asset) : std::nullopt;
	const bool bSelected =
		record && context.View->GetRecord(*record, selected) && selected.MountPath == GoToEntry->Asset;
	const FStringView parent = assets::GetMountPathParent(GoToEntry->Asset);
	Check(
		browser->GetSearch().Text.IsEmpty()
			&& (GoToEntry->bFolder
				? folder == GoToEntry->Asset
				: folder == parent && (bSelected || GoToEntry->Type.IsEmpty())),
		FString::Format(
			"the Asset problems panel's Go to shows {} in the Content Browser ({})", GoToEntry->Asset,
			folder.IsEmpty() ? FStringView("All") : folder));
}

void CEditorSmokeTest::SelectNamedEntity (CEditor& Editor, uint32 Which)
{
	if (Which == 0u)
	{
		NamedEntities.clear();
		const auto& entities = Editor.GetEditWorld().GetEntities();
		for (uint32 i = 0u; i < entities.Count() && NamedEntities.size() < 3u; ++i)
		{
			const CEntity* entity = entities[i].GetRawIgnoringLifetime();
			if (entity && !entity->Name.IsAscii())
			{
				NamedEntities.push_back(static_cast<int32>(i));
			}
		}
		if (NamedEntities.empty())
		{
			Log("  skip  every entity name is ASCII");
		}
	}
	if (Which >= NamedEntities.size())
	{
		return;
	}

	// Drawn with the UI font, so every character needs a glyph in it - a fallback's included.
	const CEntity& entity = *Editor.GetEditWorld().GetEntities()[NamedEntities[Which]].GetRawIgnoringLifetime();
	ImFont* font = ImGui::GetFont();
	uint32 missing = 0u;
	for (const char32_t codePoint : entity.Name.CodePoints())
	{
		if (!font->IsGlyphInFont(static_cast<ImWchar>(codePoint)))
		{
			Log(FString::Format("  no glyph for U+{:04X}", static_cast<uint32>(codePoint)));
			++missing;
		}
	}
	Check(missing == 0u, "the UI font has a glyph for every character of \"" + entity.Name + "\"");
	Editor.GetTools().SelectEntity(NamedEntities[Which]);
	// The panel's tab to the front: the dock node it shares may show another one by now.
	ImGui::SetWindowFocus("Editor");
}

void CEditorSmokeTest::CaptureNamedEntity (CEngine& Engine, uint32 Which, FStringLiteral Name)
{
	if (Which < NamedEntities.size())
	{
		Capture(Engine, Name);
	}
}

void CEditorSmokeTest::Check (bool bPassed, FStringView What)
{
	Log(FString(bPassed ? "  ok    " : "  FAIL  ") + What);
	if (!bPassed)
	{
		++Failures;
	}
}

void CEditorSmokeTest::Capture (CEngine& Engine, FStringLiteral Name)
{
	Engine.GetRenderer()->RequestBackBufferCapture(OutputDir / Name.ToPath());
	Log("  capture " + Name);
}

void CEditorSmokeTest::Log (FStringView Line)
{
	std::printf("[smoke] %.*s\n", static_cast<int>(Line.Len()), Line.GetData());
	std::fflush(stdout);
	std::ofstream(OutputDir / "SmokeTest.log", std::ios::app) << Line << '\n';
}
}
