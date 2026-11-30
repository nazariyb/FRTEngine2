#include "EditorSmokeTest.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include "EnginePaths.h"
#include "Timer.h"
#include "Window.h"
#include "GameInstance.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRefConst.h"
#include "Assets/AssetRegistry.h"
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
#include "Assets/Meta/ProblemList.h"
#include "Assets/Registry/DataView.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/MaterialType.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Config/Config.h"
#include "Containers/String.h"
#include "Engine/Automation.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "Entity.h"
#include "Functional/FunctionRef.h"
#include "Hash/StableHash.h"
#include "WorldScene.h"
#include "Graphics/Camera.h"
#include "Graphics/Render/MaterialLibrary.h"
#include "Graphics/Render/Renderer.h"
#include "Graphics/Render/Scene/GpuScene.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Timestamp.h"
#include "Reflect/CanonicalEmitter.h"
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
	0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4, 0x89, 0x00, 0x00, 0x00, 0x0A, 0x49, 0x44, 0x41,
	0x54, 0x78, 0x9C, 0x63, 0x00, 0x01, 0x00, 0x00, 0x05, 0x00, 0x01, 0x0D, 0x0A, 0x2D, 0xB4, 0x00, 0x00, 0x00, 0x00, 0x49,
	0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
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
constexpr assets::SAssetRefConst BlankSceneAsset = FRT_ASSET("7c425d2180ca46f7a016c462d46a7e47", "/Project/Data/BlankScene.frt");
constexpr assets::SAssetRefConst BlankShapesAsset = FRT_ASSET("f76cdedce397466ea378aca646519fc1", "/Project/Data/BlankShapes.frt");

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
constexpr assets::SAssetRefConst BlankFloorMaterial = FRT_ASSET("55f7bd0fe90549b99f3a850eed11b1b9", "/Project/Materials/Floor.frt");
// The material field the scratch copy's inspector edits (the root key `roughness:` of a material document).
constexpr FStringLiteral InspectedField = "roughness";

/**
 * What the data steps keep between frames. File-scope, as the header's members are not L6's to change: one smoke test runs
 * in a process. Strings are FStrings, whose blocks come from the CRT heap, so a run that ends early destroys them safely.
 */
struct SDataSmoke
{
	bool bScene = false;          // the project has Blank's scene (a record of its GUID)
	FString ScenePath;            // its mount path
	assets::SAssetId SceneId;     // its main asset id (the document's)
	// V22: every live slot's counts and state before the first Play, and at the same point of the first Play.
	FString BeforePlay;
	FString DuringPlay;
	uint32 ShapesPublicBefore = 0u;
	// V19's smoke half, on a scratch copy: a state machine stepped every frame from its first step on.
	enum class EStep : uint8 { Idle, AwaitDocument, AwaitEdit, AwaitReload, AwaitUndo, AwaitSave, Done };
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
		lines.push_back(FString::Format("{:016x} {} state {} public {} private {} pins {}", row.Id.Value, row.Name, static_cast<uint32>(row.State),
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

// A load set holds slots under that name now.
bool HasSet (CEngine& Engine, FStringView Name)
{
	ui::CLoadedAssetsModel model;
	model.Refresh(Engine.GetAssets().GetStreamableManager());
	return std::any_of(model.GetSets().begin(), model.GetSets().end(), [&] (const ui::SLoadedAssetSet& Set) { return Set.Name == Name; });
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
	return bytes.has_value() ? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size()))) : FString();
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
FString CompareSavedDocument (FStringView Original, FStringView Saved, reflect::TypeId Type, FStringView Key, FStringView Line)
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
FString WriteMaterialRoughness (CEngine& Engine, const std::filesystem::path& File, float Roughness)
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
	assets::SAssetOp op;
	op.Id = assets::SGuid::NewRandom();
	op.Verb = "smoke-edit-material";
	assets::SAssetOpStep& step = op.Steps.emplace_back();
	step.Kind = assets::EAssetOpStep::WriteFile;
	step.Path = *mountPath;
	step.Bytes.assign(edited.View().AsBytes().begin(), edited.View().AsBytes().end());
	step.Prior = assets::EAssetOpPrior::Holds;
	step.PriorHash = hash::HashContent(*bytes);
	const assets::SAssetCommandResult result = assets::RunAssetOp(*writer, std::move(op));
	if (!result.IsOk() || result.Report.bStale)
	{
		return result.Report.bStale ? FString("it changed on disk since it was read") : !result.Problems.empty() ? result.Problems.front().Message
			: FString("the write failed");
	}
	return FString();
}

/**
 * V19's smoke half on a scratch copy, one step per call (every frame while it runs; Check is the smoke test's): an unsaved
 * inspector edit of the scene's CameraTranslation shows in its payload (a transient build) while the file is unchanged;
 * it survives a module reload (TouchGameBuild: the barrier releases the payload, the resume publishes it again - the
 * slot's ContentVersion rises - and the dirty-documents hook builds the edit again); Undo restores the file's value
 * in the payload and leaves the document clean; Redo and Save write the canonical file, which differs from what it was
 * in exactly that field's line. A step not done within DataEditTimeoutSeconds fails and ends the sequence.
 */
void UpdateDataEdits (CEditor& Editor, CEngine& Engine, TFunctionRef<void (bool, FStringView)> Check, TFunctionRef<void ()> TouchGameBuild)
{
	using EStep = SDataSmoke::EStep;
	SDataSmoke& data = GetDataSmoke();
	const bool bLate = platform::ReadTimestamp() >= data.Deadline;
	CInspectorPanel& inspector = Editor.GetInspector();
	assets::CDocumentAccess* access = inspector.GetAccess();
	assets::CDataDocument* document = access != nullptr && inspector.GetTarget().Id == data.SceneId ? access->GetDocument() : nullptr;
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
				late(FString::Format("the inspector opened {} for writing ({})", data.ScenePath, document == nullptr ? FStringView("no document")
					: document->GetReadOnlyReason().View()));
			}
			return;
		}
		reflect::SReflectedEdit edit;
		edit.Op = reflect::EReflectedEditOp::Set;
		edit.FieldPath = FString(EditedField);
		const bool bParsed = reflect::ParseYaml(FStringView(CameraValues[to]), edit.Value);
		data.Revision = document->GetRevision();
		Check(bParsed && access->RequestEdit(edit), FString::Format("the inspector asks to set {} of {} to {}", EditedField, data.ScenePath,
			CameraValues[to]));
		next(EStep::AwaitEdit);
		return;
	}
	case EStep::AwaitEdit:
	{
		// The first edit checks the file out on a worker (J6), then the transient build swaps into the slot in a full Pump.
		const bool bApplied = document != nullptr && document->GetRevision() != data.Revision && document->IsDirty() && !documents.HasPending();
		if (!bApplied || payloadY != CameraYs[to])
		{
			if (bLate)
			{
				late(FString::Format("an unsaved edit of {}'s {} shows in its payload (applied: {}; the payload's y: {})", data.ScenePath, EditedField,
					bApplied, payloadText));
			}
			return;
		}
		Check(ReadFileText(data.File) == data.FileText, FString::Format("an unsaved edit of {}'s {} shows in its payload (y {}, a transient "
			"build), and the file is unchanged", data.ScenePath, EditedField, payloadText));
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
				late(FString::Format("the unsaved edit survives a module reload (reloads {} -> {}; the scene's content version {} -> {}{}; "
					"the payload's y: {})", data.GameReloads, Editor.GetGameReloads(), data.SceneVersion, version,
					slot != data.SceneSlot ? FStringView(", another slot") : FStringView(), payloadText));
			}
			return;
		}
		Check(document != nullptr && document->IsDirty(), FString::Format("the unsaved edit survives a module reload: the scene's payload was "
			"made again (content version {} -> {}{}) and its y is {} again, the document still unsaved", data.SceneVersion, version,
			slot != data.SceneSlot ? FStringView(", another slot") : FStringView(), payloadText));
		data.Revision = document != nullptr ? document->GetRevision() : 0u;
		documents.RequestUndo(data.SceneId);
		next(EStep::AwaitUndo);
		return;
	}
	case EStep::AwaitUndo:
	{
		const bool bUndone = document != nullptr && document->GetRevision() != data.Revision && !document->IsDirty() && !documents.HasPending();
		if (!bUndone || payloadY != CameraYs[data.From])
		{
			if (bLate)
			{
				late(FString::Format("Undo restores {} (undone: {}; the payload's y: {})", data.ScenePath, bUndone, payloadText));
			}
			return;
		}
		Check(ReadFileText(data.File) == data.FileText, FString::Format("Undo restores the file's {} in the payload (y {}) and leaves {} clean",
			EditedField, payloadText, data.ScenePath));
		documents.RequestRedo(data.SceneId);
		documents.RequestSave(data.SceneId);
		next(EStep::AwaitSave);
		return;
	}
	case EStep::AwaitSave:
	{
		// Saved, and the redone edit's transient build (the document clean again, its revision moved) swapped into the slot.
		const FString text = ReadFileText(data.File);
		if (document == nullptr || documents.HasPending() || document->IsDirty() || text == data.FileText || payloadY != CameraYs[to])
		{
			if (bLate)
			{
				late(FString::Format("Redo and Save write {} ({}; the payload's y: {})", data.ScenePath, document != nullptr
					? document->GetStatus().View() : FStringView("no document"), payloadText));
			}
			return;
		}
		// What git diff shows of the copy (everything is staged by FRT.bat new): that one line, and nothing else.
		const FString expected = data.FileText.Replace(CameraLines[data.From], CameraLines[to]);
		Check(expected != data.FileText && text == expected, FString::Format("Redo and Save wrote {} canonically: it differs from what it was "
			"only in the line '{}' (the payload's y: {})", data.ScenePath, CameraLines[to], payloadText));
		data.Step = EStep::Done;
		return;
	}
	case EStep::Idle:
	case EStep::Done:
		return;
	}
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
	std::error_code ec;
	std::filesystem::create_directories(OutputDir, ec);
	std::ofstream(OutputDir / "SmokeTest.log", std::ios::trunc);
	// The run's input overrides start empty: it tests the shipped bindings.
	std::filesystem::remove(OutputDir / "EditorInput.ini", ec);
	if (!dir.IsEmpty() && !configuredDir)
	{
		Check(false, FString::Format("[Editor] SmokeTestDir \"{}\" is not UTF-8; writing to {}",
			FString::FromUtf8Lossy(dir), FString::FromPath(OutputDir)));
	}
}

void CEditorSmokeTest::WriteInputOverrides (FStringView Text)
{
	platform::WriteFileText(OutputDir / "EditorInput.ini", Text);
}

void CEditorSmokeTest::TouchGameBuild (CEditor& Editor)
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
}

void CEditorSmokeTest::WatchFiles (CEngine& Engine, bool bOn, std::initializer_list<std::filesystem::path> OnlyUnder)
{
	assets::CFileWatcherService* watcher = Engine.GetFileWatcher();
	if (watcher)
	{
		watcher->SetEnabled(bOn, std::span<const std::filesystem::path>(OnlyUnder.begin(), OnlyUnder.size()));
	}
	Check(watcher != nullptr && watcher->IsEnabled() == bOn, bOn ? "the file watcher is on for the steps that need it" : "the file watcher is off again");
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
	Check(bProjectOutside, "the project is a copy outside the engine checkout: " + FString::FromPath(paths::GetProjectDir()));
	Check(bShadersOutside, "the shaders are a copy outside the engine checkout ([Render] ShaderRoot): " + FString::FromPath(paths::GetShaderRootDir()));
	bCanEditFiles = bProjectOutside && bShadersOutside;
	// The engine made the same decision at start-up (CAutomation::IsScratchEditRun): the run writes the copy's assets
	// exactly when it edits its files, and is read-only everywhere else.
	const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	Check(bCanEditFiles == CAutomation::IsScratchEditRun(Engine.GetConfig(), paths::GetProjectDir(), engineDir)
		&& registry != nullptr && registry->IsWriter() == bCanEditFiles,
		bCanEditFiles ? FString("the run is the scratch copy's asset writer") : FString("the run writes no asset (read-only)"));
	if (!bCanEditFiles)
	{
		Log("  refusing to edit files of the engine checkout");
		return;
	}

	// The project's material with the first path, so that every run edits the same one.
	const std::filesystem::path content = paths::GetProjectContentDir();
	Engine.GetMaterials().ForEachMaterial([&] (const memory::TRefShared<graphics::SMaterial>& Material)
	{
		std::error_code ec;
		if (!Material->SourcePath.empty() && IsInside(Material->SourcePath, content) && std::filesystem::is_regular_file(Material->SourcePath, ec)
			&& (EditedMaterial == nullptr || Material->SourcePath < EditedMaterial->SourcePath))
		{
			EditedMaterial = Material.GetRawIgnoringLifetime();
		}
	});
	Check(EditedMaterial != nullptr, "the project has a material loaded from its Content/");
	// It loaded as an frt.Material asset (M7): the material bridge holds its live object, and must hold that very address
	// after the reload (decision 4).
	if (const assets::CMaterialBridge* bridge = assets::GetInstalledMaterialBridge(); bridge != nullptr && EditedMaterial != nullptr)
	{
		bridge->ForEachLive([&] (assets::SAssetId64 Id, const assets::SMaterialBridgeEntry& Entry)
		{
			if (Entry.Shared.GetRawIgnoringLifetime() == EditedMaterial)
			{
				EditedMaterialId = Id;
			}
		});
	}
	Check(EditedMaterialId.IsValid(), FString::Format("the material bridge holds {} (an frt.Material asset)", EditedMaterial != nullptr
		? FString::FromPath(EditedMaterial->SourcePath.filename()) : FString("no material")));
	// The copies alone: the engine checkout's files (its Editor/Config, say) stay unwatched.
	WatchFiles(Engine, true, { paths::GetProjectDir(), paths::GetShaderRootDir() });
}

void CEditorSmokeTest::EditMaterial (CEngine& Engine)
{
	if (!bCanEditFiles || EditedMaterial == nullptr)
	{
		return;
	}
	// The file's roughness line rewritten through the scratch copy's asset writer (WriteMaterialRoughness): the reload
	// then runs through the asset pipeline (the registry's delta, a shadow load, Finalize into the same live object), in
	// some later frame: UpdateMaterialReload polls for it (M7 decision 23).
	const std::filesystem::path file = EditedMaterial->SourcePath;
	const float roughness = EditedMaterial->Roughness < 0.5f ? 0.75f : 0.25f;
	MaterialVersion = EditedMaterial->Version;
	EditedRoughness = roughness;
	const FString why = WriteMaterialRoughness(Engine, file, roughness);
	Check(why.IsEmpty(), FString::Format("{} rewritten with roughness {}{}{}", FString::FromPath(file.filename()), roughness,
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
	const FString file = FString::FromPath(EditedMaterial->SourcePath.filename());
	const uint64 frames = Engine.GetFrameIndex() - MaterialEditFrame;
	if (EditedMaterial->Version <= MaterialVersion)
	{
		if (platform::ReadTimestamp() >= MaterialDeadline)
		{
			Check(false, FString::Format("{} reloaded within {} s: its version is still {} (it was {} before the edit) after {} frames", file,
				DataEditTimeoutSeconds, EditedMaterial->Version, MaterialVersion, frames));
			bAwaitingMaterialReload = false;
		}
		return;
	}
	// Its Version rose: Finalize wrote the new values into the same live object, which the bridge still holds.
	bAwaitingMaterialReload = false;
	const assets::CMaterialBridge* bridge = assets::GetInstalledMaterialBridge();
	const bool bSameAddress = bridge != nullptr && bridge->FindLive(EditedMaterialId).GetRawIgnoringLifetime() == EditedMaterial;
	Check(EditedMaterial->Roughness == EditedRoughness && bSameAddress, FString::Format("{} reloaded: version {} -> {}, roughness {}, after {} "
		"frames{}", file, MaterialVersion, EditedMaterial->Version, EditedMaterial->Roughness, frames, bSameAddress ? ""
		: " (the material bridge holds another object for it)"));
	ArmMaterialEntriesCheck(Engine, "the material reload");
}

void CEditorSmokeTest::ArmMaterialEntriesCheck (CEngine& Engine, FStringView After)
{
	// The check runs at the end of this frame's Update (or the next rendered one), where the GPU scene has just written the
	// entries and no Pump has run since: a Finalize in the next frame's Pump cannot make it see a material no Update has
	// seen. One still pending waits for the newer event's Update too.
	EntriesCheckAfter = EntriesCheckAfter.IsEmpty() ? FString(After) : FString::Format("{} and {}", EntriesCheckAfter, After);
	Engine.GetRenderer()->GetScene().RequestMaterialEntriesCheck();
}

void CEditorSmokeTest::UpdateMaterialEntriesCheck (CEngine& Engine)
{
	if (EntriesCheckAfter.IsEmpty())
	{
		return;
	}
	const std::optional<graphics::CGpuScene::SMaterialEntriesCheck>& check = Engine.GetRenderer()->GetScene().GetRequestedMaterialEntriesCheck();
	if (!check.has_value())
	{
		return;   // no rendered Update since the event: the GPU scene has not seen it yet
	}
	// "<n> checked after <what>, <u> undrawn": verify reads n per template (MATERIAL_ENTRIES) and requires the suffix.
	Check(check->Mismatched == 0u, FString::Format("material entries: {} checked after {}, {} undrawn{}{}", check->Checked,
		EntriesCheckAfter, check->Undrawn, check->Mismatched != 0u ? FString::Format(", {} differ; first: ", check->Mismatched) : FString(),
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
	Check(target.has_value() && target->Type == reflect::core_types::Get().Material, FString::Format("the inspector can show {} as frt.Material",
		FloorMaterialPath));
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
	// Its albedo colour as the inspector reads it, against the live material the façade hands out (the bridge's object for
	// that GUID, which the GPU scene draws).
	const std::optional<SColor> color = access != nullptr ? ReadColor(access->Read("albedo.color")) : std::nullopt;
	const assets::CMaterialBridge* bridge = assets::GetInstalledMaterialBridge();
	const memory::TRefShared<graphics::SMaterial> live = bridge != nullptr ? bridge->FindLive(assets::GetIdOf(BlankFloorMaterial))
		: memory::TRefShared<graphics::SMaterial> {};
	const bool bSameColor = color.has_value() && live && color->R == live->DiffuseAlbedo.R && color->G == live->DiffuseAlbedo.G
		&& color->B == live->DiffuseAlbedo.B && color->A == live->DiffuseAlbedo.A;
	const bool bWriter = Engine.GetAssetRegistry()->IsWriter();
	Check(inspector.bOpen && document != nullptr && inspector.GetTarget().Id == FloorMaterial && access->IsReadOnly() == !bWriter
		&& info != nullptr && fields == typeFields && fields > 0u && bSameColor,
		FString::Format("inspector: {} ({}) {}, {} fields (albedo.color {}, as the live material holds it{})", MountPathName(FloorMaterialPath),
			info != nullptr ? info->Name : FStringView("no type"), bWriter ? "editable (the scratch copy's writer)" : "read-only", fields,
			color.has_value() ? FString::Format("[ {}, {}, {}, {} ]", color->R, color->G, color->B, color->A) : FString("none"),
			fields == typeFields ? FString() : FString::Format("; the type has {}", typeFields)));
	if (document != nullptr && document->IsReadOnly())
	{
		Log(FString::Format("  read-only because {}", document->GetReadOnlyReason()));
	}
	Capture(Engine, "23_inspector_material");
}

void CEditorSmokeTest::BeginMaterialInspectorEdit ()
{
	if (!bCanEditFiles || EditedMaterial == nullptr)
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
		// library handed out, so its live object is the façade's, which the inspector's transient build must reach.
		const std::filesystem::path content = paths::GetProjectContentDir();
		InspectedMaterial = nullptr;
		Engine.GetMaterials().ForEachMaterial([&] (const memory::TRefShared<graphics::SMaterial>& Material)
		{
			std::error_code ec;
			const graphics::SMaterial* material = Material.GetRawIgnoringLifetime();
			if (material != EditedMaterial && !material->SourcePath.empty() && IsInside(material->SourcePath, content)
				&& std::filesystem::is_regular_file(material->SourcePath, ec)
				&& (InspectedMaterial == nullptr || material->SourcePath < InspectedMaterial->SourcePath))
			{
				InspectedMaterial = material;
			}
		});
		assets::SAssetId64 id;
		if (const assets::CMaterialBridge* bridge = assets::GetInstalledMaterialBridge(); bridge != nullptr && InspectedMaterial != nullptr)
		{
			bridge->ForEachLive([&] (assets::SAssetId64 Id, const assets::SMaterialBridgeEntry& Entry)
			{
				if (Entry.Shared.GetRawIgnoringLifetime() == InspectedMaterial)
				{
					id = Id;
				}
			});
		}
		const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
		const std::optional<assets::SRecordId> record = registry != nullptr && id.IsValid() ? registry->Live().Find(id) : std::nullopt;
		assets::SAssetData data;
		const std::optional<SInspectorTarget> target = record.has_value() && registry->Live().GetRecord(*record, data)
			? MakeInspectorTarget(registry->Live(), *record) : std::nullopt;
		if (!target.has_value())
		{
			fail(FString::Format("material inspector: the project has a second loaded material the inspector can show ({})", InspectedMaterial == nullptr
				? FString("none loaded") : FString::FromPath(InspectedMaterial->SourcePath.filename())));
			return;
		}
		InspectedMaterialAsset = data.Id;
		InspectedMaterialPath = data.MountPath;
		InspectedMaterialFile = InspectedMaterial->SourcePath;
		InspectedMaterialText = ReadFileText(InspectedMaterialFile);
		Editor.GetInspector().Open(*target);
		next(EStep::AwaitDocument);
		return;
	}

	const bool bLate = platform::ReadTimestamp() >= InspectorEditDeadline;
	CInspectorPanel& inspector = Editor.GetInspector();
	assets::CDocumentAccess* access = inspector.GetAccess();
	assets::CDataDocument* document = access != nullptr && inspector.GetTarget().Id == InspectedMaterialAsset ? access->GetDocument() : nullptr;
	assets::CDocumentSet& documents = Editor.GetDocuments();
	const FStringView name = MountPathName(InspectedMaterialPath);
	const float live = InspectedMaterial->Roughness;
	const uint32 version = InspectedMaterial->Version;
	const uint64 frames = Engine.GetFrameIndex() - InspectorEditFrame;
	switch (InspectorEditStep)
	{
	case EStep::AwaitDocument:
	{
		if (document == nullptr || document->IsReadOnly())
		{
			if (bLate)
			{
				fail(FString::Format("material inspector: the inspector opened {} for writing ({})", InspectedMaterialPath, document != nullptr
					? document->GetReadOnlyReason() : !inspector.GetOpenError().IsEmpty() ? inspector.GetOpenError() : FString("no document")));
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
		Check(bAsked, FString::Format("material inspector: the inspector asks to set {}'s {} to {}", InspectedMaterialPath, InspectedField,
			InspectedRoughness[1]));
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
		const bool bApplied = document != nullptr && document->GetRevision() != InspectedRevision && document->IsDirty() && !documents.HasPending();
		if (!bApplied || version <= InspectedVersion || live != InspectedRoughness[1])
		{
			if (bLate)
			{
				fail(FString::Format("material inspector: an unsaved edit of {}'s roughness shows in the live material (applied: {}; its roughness {}, "
					"version {}, {} before) within {} s", InspectedMaterialPath, bApplied, live, version, InspectedVersion, DataEditTimeoutSeconds));
			}
			return;
		}
		Check(ReadFileText(InspectedMaterialFile) == InspectedMaterialText, FString::Format("material inspector: an unsaved edit of {}'s roughness "
			"{} -> {} shows in the live material through a transient build (version {} -> {}) after {} frames, and the file is unchanged", name,
			InspectedRoughness[0], InspectedRoughness[1], InspectedVersion, version, frames));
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
		const bool bUndone = document != nullptr && document->GetRevision() != InspectedRevision && !document->IsDirty() && !documents.HasPending();
		if (!bUndone || version <= InspectedVersion || live != InspectedRoughness[0])
		{
			if (bLate)
			{
				fail(FString::Format("material inspector: Undo restores {}'s roughness {} in the live material (undone: {}; its roughness {}, version "
					"{}, {} before) within {} s", InspectedMaterialPath, InspectedRoughness[0], bUndone, live, version, InspectedVersion,
					DataEditTimeoutSeconds));
			}
			return;
		}
		Check(ReadFileText(InspectedMaterialFile) == InspectedMaterialText, FString::Format("material inspector: Undo restores {}'s roughness {} in "
			"the live material (version {} -> {}) after {} frames and leaves the document clean", name, InspectedRoughness[0], InspectedVersion,
			version, frames));
		InspectedVersion = version;
		documents.RequestRedo(InspectedMaterialAsset);
		documents.RequestSave(InspectedMaterialAsset);
		next(EStep::AwaitSave);
		return;
	}
	case EStep::AwaitSave:
	{
		const FString text = ReadFileText(InspectedMaterialFile);
		if (document == nullptr || documents.HasPending() || document->IsDirty() || text == InspectedMaterialText || live != InspectedRoughness[1])
		{
			if (bLate)
			{
				fail(FString::Format("material inspector: Redo and Save write {} ({}; its live roughness {}) within {} s", InspectedMaterialPath,
					document != nullptr ? document->GetStatus().View() : FStringView("no document"), live, DataEditTimeoutSeconds));
			}
			return;
		}
		FString line = FString::Format("{}: ", InspectedField);
		reflect::AppendCanonicalNumber(line, InspectedRoughness[1]);
		const FString why = CompareSavedDocument(InspectedMaterialText.View(), text.View(), reflect::core_types::Get().Material, InspectedField,
			line.View());
		Check(why.IsEmpty(), FString::Format("material inspector: Redo and Save wrote {} canonically: it differs from what it was only in the line "
			"'{}' (the live roughness {}, version {} after {} frames){}{}", InspectedMaterialPath, line, live, version, frames,
			why.IsEmpty() ? "" : ": ", why));
		InspectorEditStep = EStep::Done;
		return;
	}
	case EStep::Idle:
	case EStep::AwaitTurn:
	case EStep::Done:
		return;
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
			Check(false, FString::Format("a program reads {} ([Editor] SmokeTestInclude) from the shaders' copy", FString::FromUtf8Lossy(chosen)));
			return;
		}
	}
	for (const auto& [file, programs] : pipelines.GetWatchedFiles())
	{
		if (chosen.IsEmpty() && FString::FromPath(file.extension()).Equals<ESearchCase::IgnoreCaseAscii>(".hlsli") && IsInside(file, shaderRoot)
			&& (EditedInclude.empty() || programs < IncludePrograms))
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
	Check(pipelines.GetHotReloadCount() == HotReloads + IncludePrograms && pipelines.GetErrors().empty(),
		FString::Format("exactly the {} program(s) that read {} were rebuilt ({}), without errors ({})", IncludePrograms,
			FString::FromPath(EditedInclude.filename()), pipelines.GetHotReloadCount() - HotReloads, pipelines.GetErrors().size()));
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
		Check(!std::filesystem::exists(AddedFile, ec) && !std::filesystem::exists(metaPath, ec),
			FString::Format("{} is new, with no meta", FString::FromPath(AddedFile.filename())));
		FString error;
		Check(platform::WriteFileAtomic(AddedFile, std::span<const uint8>(TinyPng), true, &error),
			FString::Format("{} added to Content/{}", FString::FromPath(AddedFile.filename()), error.IsEmpty() ? FString() : ": " + error));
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
		assets::ParseMeta(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())), parse);
		if (parse.State == assets::EMetaParseState::Ok)
		{
			guid = parse.Meta.Guid;
		}
	}
	const std::optional<FString> mountPath = registry->GetMounts().ToMountPath(AddedFile);
	const std::optional<assets::SStoredFile> stored = mountPath.has_value() ? assets::FindStoredFile(registry->Live(), *mountPath) : std::nullopt;
	const bool bPaired = guid.has_value() && stored.has_value() && stored->MetaState == assets::EMetaState::Paired && stored->Guid == *guid;
	if (!bPaired && !bLate)
	{
		return;
	}
	Check(bPaired, FString::Format("the lifecycle created {}.meta through the {} provider (GUID {}), and the registry pairs it",
		FString::FromPath(AddedFile.filename()), MetaProvider, guid.has_value() ? guid->ToString() : FString("none")));
	if (!bPaired)
	{
		// What a failure needs: whether the registry saw the file, whether the lifecycle ran, and what could hold it.
		const assets::SAssetRepairsStats stats = registry->GetRepairs()->GetStats();
		const assets::CFileWatcherService* watcher = Engine.GetFileWatcher();
		Log(FString::Format("  registry: {} ({}), idle {}, revision {}, repairs {} applied / {} refused; lifecycle runs {}, events {}; "
			"watcher {} (holding {}, pending {})", stored.has_value() ? "has the file" : "has no row of the file",
			stored.has_value() ? enum_::ToString(stored->MetaState) : FStringView("-"), registry->IsIdle(), registry->GetRevision(),
			registry->GetCounters().RepairsApplied, registry->GetCounters().RepairsRefused, stats.Runs, stats.TrackedEvents,
			watcher != nullptr && watcher->IsEnabled() ? "on" : "off", watcher != nullptr && watcher->GetStats().bHolding,
			watcher != nullptr ? watcher->GetStats().PendingPaths : 0u));
		for (const assets::SMount& mount : registry->GetMounts().GetMounts())
		{
			const assets::IVcsProvider* provider = registry->GetRepairs()->GetProvider(mount.Id);
			Log(FString::Format("  {}: provider {}{}", mount.GetRootMountPath(), provider != nullptr ? provider->GetName() : FStringView("(not settled)"),
				provider != nullptr && provider->IsBusy() ? ", busy" : ""));
		}
		if (mountPath.has_value())
		{
			registry->Live().ForEachProblem([&] (FStringView Subject, assets::EProblemSource, const SDiagnostic& Problem)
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
		Check(Near(camera.Transform.GetRotation().y, -20.0f * Degree) && Near(camera.Transform.GetRotation().x, -10.0f * Degree),
			"RMB: 100 counts right turns 20 degrees right, 50 up looks 10 degrees up");
		Check(Distance(camera.Transform.GetTranslation(), Vector3f(0.0f, 0.0f, 0.0f)) == 0.0f, "RMB look does not move");
		controller.Update(camera, drag(viewport_button::Right, 0.0f, -100000.0f), dt);
		Check(camera.Transform.GetRotation().x > -1.5708f && camera.Transform.GetRotation().x < -1.5f, "pitch stops short of straight up");
	}
	{
		graphics::CCamera camera;
		fresh(camera, -0.5f);
		CViewportCameraController controller;
		controller.Update(camera, drag(viewport_button::Left, 30.0f, -100.0f), dt);
		const Vector3f p = camera.Transform.GetTranslation();
		Check(Near(p.z, 1.0f) && Near(p.y, 0.0f) && Near(p.x, 0.0f), "LMB: 100 counts up moves 1 m along the ground, pitch ignored");
		Check(Near(camera.Transform.GetRotation().y, -6.0f * Degree) && Near(camera.Transform.GetRotation().x, -0.5f), "LMB turns, never pitches");

		controller.Update(camera, drag(viewport_button::Left, 50.0f, -100.0f, false, true), dt);
		Check(Near(camera.Transform.GetTranslation().z, p.z) && Near(camera.Transform.GetRotation().y, -6.0f * Degree), "Ctrl suspends mouse navigation, turning too");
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
		Check(Near(moved.y, std::cos(0.5f)) && Near(moved.z, -std::sin(0.5f)) && Near(camera.Transform.GetRotation().x, rotationBefore.x),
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
		Check(Near(Distance(camera.Transform.GetTranslation(), pivot), 10.24f, 1e-3f), "Alt+LMB orbits at the same distance");
		Check(Near(camera.Transform.GetRotation().y, -10.0f * Degree), "Alt+LMB: 50 counts orbit 10 degrees");
		const Vector3f toPivot = pivot - camera.Transform.GetTranslation();
		const Vector3f forward = camera.GetLookDirection();
		Check(Near((toPivot.x * forward.x + toPivot.y * forward.y + toPivot.z * forward.z) / 10.24f, 1.0f, 1e-3f), "... still looking at the pivot");

		controller.Update(camera, drag(viewport_button::Right, 100.0f, 0.0f, true), dt);
		Check(Near(Distance(camera.Transform.GetTranslation(), pivot), 9.24f, 1e-3f), "Alt+RMB: 100 counts right dollies 1 m in");
		controller.Update(camera, drag(viewport_button::Right, 100000.0f, 0.0f, true), dt);
		Check(Distance(camera.Transform.GetTranslation(), pivot) > 0.0f, "... and never through the pivot");

		controller.Update(camera, drag(viewport_button::Right, -200.0f, 0.0f, true), dt);
		const float orbitDistance = Distance(camera.Transform.GetTranslation(), pivot);
		SViewportNavigationInput orbitWheel = drag(viewport_button::Left, 0.0f, 0.0f, true);
		orbitWheel.Wheel = -1.0f;
		controller.Update(camera, orbitWheel, dt);
		Check(Near(Distance(camera.Transform.GetTranslation(), pivot), orbitDistance + 0.96f, 1e-3f) && Near(Distance(controller.GetLookAt(), pivot), 0.0f),
			"the wheel during an orbit dollies away from the same pivot");

		const Vector3f before = camera.Transform.GetTranslation();
		const Vector3f offset = controller.GetLookAt() - before;
		controller.Update(camera, drag(viewport_button::Middle, 40.0f, 25.0f, true), dt);
		const Vector3f offsetAfter = controller.GetLookAt() - camera.Transform.GetTranslation();
		Check(Distance(camera.Transform.GetTranslation(), before) > 0.4f && Near(Distance(offset, offsetAfter), 0.0f, 1e-4f), "Alt+MMB tracks camera and pivot together");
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
		Check(Distance(controller.GetVelocity(), Vector3f(0.0f, 0.0f, 0.0f)) == 0.0f && Distance(stopped, camera.Transform.GetTranslation()) == 0.0f,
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
		Check(Near(Distance(controller.GetLookAt(), Vector3f(5.0f, 0.0f, 10.24f)), 0.0f), "a camera moved by something else keeps its pivot ahead");
	}
}

void CEditorSmokeTest::Update (CEditor& Editor, CEngine& Engine)
{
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
		void (*Run) (CEditorSmokeTest& Test, CEditor& Editor, CEngine& Engine);
	};
	static const SStep steps[] =
	{
		{ 2u, "camera controller", [] (CEditorSmokeTest& T, CEditor&, CEngine&) { T.CheckCameraController(); } },
		// The asset registry's initial scan was complete before the first BuildWorld; the Assets panel lists what a
		// query of it matches (read-only, nothing here writes).
		{ 3u, "asset registry", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G) { T.CheckAssetRegistry(E, G); } },
		{ 6u, "Assets panel", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G) { T.CheckAssetsPanel(E, G); } },
		// The Data Browser's view model lists what the registry answers for type:frt.Texture, with the type's columns (open or
		// not: its state, not ImGui's, is checked).
		{ 7u, "Data Browser", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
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
			const bool bSame = bRan && view != nullptr && view->GetError().IsEmpty() && view->GetShownRevision() == registry->GetRevision()
				&& matched.has_value() && view->GetMatched() == *matched
				&& view->GetFetchedCount() == std::min(*matched, assets::CDataView::PageRows);
			T.Check(bSame && view->FindColumn("Width").has_value(), FString::Format("the Data Browser shows {} of {} record(s) of {} with a Width column",
				view != nullptr ? view->GetFetchedCount() : 0u, view != nullptr ? view->GetMatched() : 0u, DataBrowserQuery));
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
		} },
		{ 10u, "Data Browser sort", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			if (G.GetAssetRegistry() == nullptr)
			{
				return;
			}
			CDataBrowserPanel& browser = E.GetDataBrowser();
			const assets::CDataView* view = browser.GetView();
			T.Check(view != nullptr && view->GetSortColumn().View() == "Width" && view->IsSortDescending() && view->GetError().IsEmpty(),
				FString::Format("the open Data Browser kept a saved view's sort (Width descending) through its table's first draws: '{}'{}",
					view != nullptr ? view->GetSortColumn() : FString(), view != nullptr && view->IsSortDescending() ? " descending" : ""));
			browser.bOpen = false;
		} },
		// The Asset problems panel lists what `validate` does (and comes to the front for a capture); its "Go to" queries
		// the Assets panel, checked two frames later.
		{ 8u, "Asset problems panel", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G) { T.CheckProblemsPanel(E, G); } },
		{ 12u, "Asset problems capture", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			T.CheckProblemsDrawn(E);
			T.Capture(G, "00_asset_problems");
		} },
		{ 13u, "Asset problems Go to", [] (CEditorSmokeTest& T, CEditor& E, CEngine&) { T.GoToProblem(E); } },
		{ 15u, "Asset problems Go to listed", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G) { T.CheckProblemsGoTo(E, G); } },
		// Blank's data (M6 piece L6): its scene and table are resident after BuildEditWorld, held as BuildWorld holds them; the
		// inspector shows the scene, read-only in place (the scratch copy's writer may edit it, below). A project without
		// Blank's scene skips these.
		{ 16u, "Blank's data", [] (CEditorSmokeTest& T, CEditor&, CEngine& G)
		{
			SDataSmoke& data = GetDataSmoke();
			assets::CAssetRegistry* registry = G.GetAssetRegistry();
			const std::optional<assets::SRecordId> record = registry != nullptr ? registry->Live().Find(assets::GetIdOf(BlankSceneAsset))
				: std::nullopt;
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
			T.Check(sceneRow.State == assets::EAssetState::Ready && shapesRow.State == assets::EAssetState::Ready && sceneRow.PublicRefs >= 1u
				&& shapesRow.PrivateRefs >= 1u && sceneRow.Pins == 0u && shapesRow.Pins == 0u,
				FString::Format("Blank's scene and table are resident after BuildEditWorld: {} (public {}, private {}), {} (public {}, private {})",
					sceneRow.Name, sceneRow.PublicRefs, sceneRow.PrivateRefs, shapesRow.Name, shapesRow.PublicRefs, shapesRow.PrivateRefs));
		} },
		{ 17u, "inspector: Blank's scene", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			const SDataSmoke& data = GetDataSmoke();
			if (!data.bScene)
			{
				return;
			}
			const assets::CRegistryView& view = G.GetAssetRegistry()->Live();
			const std::optional<assets::SRecordId> record = view.Find(assets::GetIdOf(BlankSceneAsset));
			const std::optional<SInspectorTarget> target = record.has_value() ? MakeInspectorTarget(view, *record) : std::nullopt;
			T.Check(target.has_value(), FString::Format("the inspector can show {}", data.ScenePath));
			if (target.has_value())
			{
				E.GetInspector().Open(*target);
			}
		} },
		{ 20u, "inspector shows Blank's scene", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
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
				(void)access->ForEachField("", [&] (const reflect::SReflectedField& Field) { fields += fields.IsEmpty() ? Field.Path : ", " + Field.Path; });
			}
			const std::optional<float> y = access != nullptr ? ReadVectorY(access->Read(EditedField)) : std::nullopt;
			const std::optional<float> payloadY = ReadPayloadY(G, assets::GetIdOf(BlankSceneAsset), EditedField);
			const bool bWriter = G.GetAssetRegistry()->IsWriter();
			T.Check(inspector.bOpen && document != nullptr && inspector.GetTarget().Id == data.SceneId && access->IsReadOnly() == !bWriter
				&& fields == "CameraTranslation, Shapes" && y.has_value() && y == payloadY,
				FString::Format("the inspector shows {} {} with its fields {} (CameraTranslation's y {}, as in the payload)", data.ScenePath,
					bWriter ? "editable (the scratch copy's writer)" : "read-only", fields, y.has_value() ? FString::Format("{}", *y) : FString("none")));
			T.Capture(G, "22_inspector");
		} },
		{ 21u, "inspector closed", [] (CEditorSmokeTest&, CEditor& E, CEngine&)
		{
			if (GetDataSmoke().bScene)
			{
				E.GetInspector().bOpen = false;
			}
		} },
		// The inspector over a material (M7 decision 26): Blank's Floor, read-only in place (the scratch copy's writer may
		// edit it); a project without it skips these.
		{ 22u, "inspector: Blank's Floor material", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G) { T.OpenFloorMaterial(E, G); } },
		{ 25u, "inspector shows Blank's Floor material", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G) { T.CheckFloorMaterial(E, G); } },
		{ 26u, "inspector closed again", [] (CEditorSmokeTest& T, CEditor& E, CEngine&)
		{
			if (T.FloorMaterial.IsValid())
			{
				E.GetInspector().bOpen = false;
			}
		} },
		{ 30u, "docked", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			T.Check(E.GetViewport(EViewportTarget::Scene).GetFrame().bVisible, "the Scene view is visible");
			T.Check(!E.GetViewport(EViewportTarget::Game).GetFrame().bVisible, "the Game view is a background tab");
			T.Capture(G, "01_docked");
			E.Execute(EEditorCommand::ToggleMaximize, EViewportTarget::Game);
		} },
		// Transitions are captured on their first frame too: a glitch lasts exactly one.
		{ 31u, "maximize, first frame", [] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.Capture(G, "02_maximize_first_frame"); } },
		{ 60u, "maximized", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			T.Check(E.GetMaximizedViewport() == &E.GetViewport(EViewportTarget::Game), "the Game view is maximized");
			T.Check(E.GetViewport(EViewportTarget::Game).GetFrame().bVisible, "the maximized Game view is visible");
			T.Check(!E.GetViewport(EViewportTarget::Scene).GetFrame().bVisible, "the covered Scene view is not rendered");
			T.Capture(G, "03_maximized");
			E.Execute(EEditorCommand::ToggleMaximize, EViewportTarget::Game);
		} },
		{ 61u, "restore, first frame", [] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.Capture(G, "04_restore_first_frame"); } },
		{ 80u, "restored", [] (CEditorSmokeTest& T, CEditor& E, CEngine&)
		{
			T.Check(E.GetMaximizedViewport() == nullptr, "nothing is maximized");
			T.Check(E.GetViewport(EViewportTarget::Game).GetFrame().bVisible, "the Game tab is selected");
			E.Execute(EEditorCommand::ToggleFullscreen, EViewportTarget::Scene);
		} },
		{ 82u, "fullscreen, first frame", [] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.Capture(G, "05_fullscreen_first_frame"); } },
		{ 120u, "fullscreen", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			T.Check(E.IsFullscreen() && G.GetWindow()->IsImmersive(), "the Scene view is fullscreen");
			const graphics::CRenderView& view = E.GetViewport(EViewportTarget::Scene).GetView();
			const graphics::CRenderer& renderer = *G.GetRenderer();
			T.Check(view.GetDisplayWidth() == renderer.GetBackBufferWidth() && view.GetDisplayHeight() == renderer.GetBackBufferHeight(),
				"the fullscreen view covers the whole back buffer");
			T.Capture(G, "06_fullscreen");
			E.Execute(EEditorCommand::ToggleFullscreen);
		} },
		{ 121u, "windowed, first frame", [] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.Capture(G, "07_windowed_first_frame"); } },
		{ 150u, "windowed", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			T.Check(!E.IsFullscreen() && !G.GetWindow()->IsImmersive(), "the window is back to normal");
			T.Check(E.GetViewport(EViewportTarget::Scene).GetFrame().bVisible, "the Scene tab is selected again");
			T.Capture(G, "08_windowed");
			T.EditWorldHash = HashWorld(E.GetEditWorld());
			// V22: every slot as the first Play finds it; each Stop must leave it so.
			GetDataSmoke().BeforePlay = SnapshotSlots(G);
			E.Execute(EEditorCommand::Play);
		} },
		{ 151u, "play, first frame", [] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.Capture(G, "09_play_first_frame"); } },
		{ 190u, "playing", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			const CPlaySession& play = E.GetPlaySession();
			T.Check(play.IsPlaying() && !play.IsPaused(), "playing");
			T.Check(&E.GetActiveWorld() == play.GetWorld() && play.GetWorld() != &E.GetEditWorld(), "the viewports show the session's copy");
			T.Check(E.GetViewport(EViewportTarget::Game).GetFrame().bVisible && E.GetViewport(EViewportTarget::Game).GetFrame().bFocused,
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
		} },
		{ 200u, "paused", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			const CPlaySession& play = E.GetPlaySession();
			T.Check(play.IsPlaying() && play.IsPaused(), "paused");
			SDataSmoke& data = GetDataSmoke();
			if (data.bScene)
			{
				const ui::SLoadedAssetRow shapes = DescribeAsset(G, assets::GetIdOf(BlankShapesAsset));
				T.Check(shapes.PublicRefs == data.ShapesPublicBefore + 1u && shapes.State == assets::EAssetState::Ready && HasSet(G, "Play"),
					FString::Format("the session's set holds {}: its public refs rose by exactly 1 ({} -> {})", shapes.Name,
						data.ShapesPublicBefore, shapes.PublicRefs));
			}
			data.DuringPlay = SnapshotSlots(G);
			T.PausedFrames = play.GetWorld()->Clock.SimulatedFrames;
			E.Execute(EEditorCommand::Step);
		} },
		{ 210u, "stepped", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			const CPlaySession& play = E.GetPlaySession();
			T.Check(play.IsPaused() && play.GetWorld()->Clock.SimulatedFrames == T.PausedFrames + 1u, "Step advanced exactly one frame");
			T.Capture(G, "11_paused");
			E.Execute(EEditorCommand::Stop);
		} },
		{ 211u, "stop, first frame", [] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.Capture(G, "12_stop_first_frame"); } },
		{ 240u, "stopped", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			T.Check(!E.GetPlaySession().IsPlaying() && &E.GetActiveWorld() == &E.GetEditWorld(), "back in edit mode");
			T.Check(HashWorld(E.GetEditWorld()) == T.EditWorldHash, "Stop left the edit world exactly as Play found it");
			{
				const SDataSmoke& data = GetDataSmoke();
				const FString slots = SnapshotSlots(G);
				T.Check(slots == data.BeforePlay, FString::Format("{}: every slot's counts and state are as before the first Play ({})", "after the first Stop",
					CompareSnapshots(data.BeforePlay, slots)));
				T.Check(!HasSet(G, "Play"), FString::Format("{}: no session set holds an asset", "after the first Stop"));
			}
			T.Capture(G, "13_stopped");
			E.Execute(EEditorCommand::ToggleMaximize, EViewportTarget::Game);
		} },
		// Closing a maximized viewport (here as the View menu does) must hand the editor back.
		{ 260u, "close while maximized", [] (CEditorSmokeTest& T, CEditor& E, CEngine&)
		{
			T.Check(E.GetMaximizedViewport() == &E.GetViewport(EViewportTarget::Game), "the Game view is maximized");
			E.GetViewport(EViewportTarget::Game).bOpen = false;
		} },
		{ 262u, "closed", [] (CEditorSmokeTest& T, CEditor& E, CEngine&)
		{
			T.Check(E.GetMaximizedViewport() == nullptr, "closing the maximized viewport restores the editor");
			T.Check(E.GetViewport(EViewportTarget::Scene).GetFrame().bVisible, "the Scene view shows again");
			E.GetViewport(EViewportTarget::Game).bOpen = true;
			E.Execute(EEditorCommand::ToggleMaximize, EViewportTarget::Scene);
		} },
		// Play while another viewport fills the editor: the Game view takes its place.
		{ 280u, "play over a maximized Scene view", [] (CEditorSmokeTest& T, CEditor& E, CEngine&)
		{
			T.Check(E.GetMaximizedViewport() == &E.GetViewport(EViewportTarget::Scene), "the Scene view is maximized");
			E.Execute(EEditorCommand::Play);
		} },
		{ 290u, "play again: the session's set preloads", [] (CEditorSmokeTest&, CEditor& E, CEngine& G)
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
		} },
		{ 300u, "playing maximized", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			const SViewportFrame& game = E.GetViewport(EViewportTarget::Game).GetFrame();
			T.Check(E.GetMaximizedViewport() == &E.GetViewport(EViewportTarget::Game), "the Game view took the maximized place");
			T.Check(game.bVisible && game.bFocused, "... visible and focused");
			T.Capture(G, "14_playing_maximized");
			SDataSmoke& data = GetDataSmoke();
			if (data.bScene)
			{
				const ui::SLoadedAssetRow shapes = DescribeAsset(G, assets::GetIdOf(BlankShapesAsset));
				T.Check(shapes.PublicRefs == data.ShapesPublicBefore + 1u && shapes.State == assets::EAssetState::Ready && HasSet(G, "Play"),
					FString::Format("the session's set holds {}: its public refs rose by exactly 1 ({} -> {})", shapes.Name,
						data.ShapesPublicBefore, shapes.PublicRefs));
			}
			const FString slots = SnapshotSlots(G);
			T.Check(slots == data.DuringPlay, FString::Format("every slot's counts and state at the same point of the second Play are the first's ({})",
				CompareSnapshots(data.DuringPlay, slots)));
			E.Execute(EEditorCommand::Stop);
		} },
		{ 320u, "done", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			T.Check(!E.GetPlaySession().IsPlaying() && HashWorld(E.GetEditWorld()) == T.EditWorldHash, "stopped, edit world unchanged");
			{
				const SDataSmoke& data = GetDataSmoke();
				const FString slots = SnapshotSlots(G);
				T.Check(slots == data.BeforePlay, FString::Format("{}: every slot's counts and state are as before the first Play ({})", "after the second Stop",
					CompareSnapshots(data.BeforePlay, slots)));
				T.Check(!HasSet(G, "Play"), FString::Format("{}: no session set holds an asset", "after the second Stop"));
			}
		} },
		// ---- input bindings, end to end ----
		{ 330u, "shipped bindings", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			const CEditorInput& input = E.GetInput();
			T.Check(input.HasDefaults() && input.GetProblems().empty(), "the shipped input config reads without problems");
			T.Check(input.GetShortcutText(EEditorCommand::TogglePlay) == "Ctrl+P" && input.GetShortcutText(EEditorCommand::ExitFullscreen) == "Escape",
				"TogglePlay is Ctrl+P, ExitFullscreen is Escape");
			T.InputGeneration = input.GetGeneration();
			// Overrides are re-read when the file watcher reports them: on for these steps, and for the
			// overrides' directory alone - the run may be in the engine checkout, whose shaders, materials
			// and input a developer may be editing meanwhile.
			T.WatchFiles(G, true, { T.OutputDir });
			const assets::CFileWatcherService* watcher = G.GetFileWatcher();
			T.Check(watcher != nullptr && watcher->GetStats().Roots == 1u, "... watching the overrides' directory and nothing else");
			PostCtrlP(G, true);
		} },
		{ 335u, "Ctrl+P", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			T.Check(E.GetPlaySession().IsPlaying(), "a posted Ctrl+P starts play");
			PostCtrlP(G, false);
		} },
		{ 338u, "Ctrl+P again", [] (CEditorSmokeTest&, CEditor&, CEngine& G) { PostCtrlP(G, true); } },
		{ 343u, "Ctrl+P stopped", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			T.Check(!E.GetPlaySession().IsPlaying(), "... and stops it");
			PostCtrlP(G, false);
			T.WriteInputOverrides("[Commands]\nTogglePlay=F5\n");
			T.FlushWatcher(G, T.OutputDir, "the override written");
		} },
		{ 400u, "user override", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			const CEditorInput& input = E.GetInput();
			T.Check(input.GetGeneration() > T.InputGeneration && input.GetShortcutText(EEditorCommand::TogglePlay) == "F5",
				"an override written while the editor runs is picked up");
			T.InputGeneration = input.GetGeneration();
			PostKey(G, VK_F5, 0x3F, false, true);
		} },
		{ 403u, "F5", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			T.Check(E.GetPlaySession().IsPlaying(), "the overriding chord plays");
			PostKey(G, VK_F5, 0x3F, false, false);
			PostKey(G, VK_F5, 0x3F, false, true);
		} },
		{ 406u, "F5 again", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			T.Check(!E.GetPlaySession().IsPlaying(), "... and stops");
			PostKey(G, VK_F5, 0x3F, false, false);
			PostCtrlP(G, true);
		} },
		{ 409u, "Ctrl+P unbound", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			T.Check(!E.GetPlaySession().IsPlaying(), "the overridden chord no longer plays");
			PostCtrlP(G, false);
			T.WriteInputOverrides("[Commands]\nTogglePlay=Bogus\n[Nonsense]\nX=1\n");
			T.FlushWatcher(G, T.OutputDir, "the bad override written");
		} },
		{ 470u, "bad override", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			const CEditorInput& input = E.GetInput();
			T.Check(input.GetGeneration() > T.InputGeneration && input.GetProblems().size() == 2u && input.GetChords(EEditorCommand::TogglePlay).empty(),
				"an unreadable chord and an unknown section are reported, and the binding is dropped");
			T.InputGeneration = input.GetGeneration();
			std::error_code ec;
			std::filesystem::remove(T.OutputDir / "EditorInput.ini", ec);
			T.FlushWatcher(G, T.OutputDir, "the override removed");
		} },
		{ 530u, "override removed", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			const CEditorInput& input = E.GetInput();
			T.Check(input.GetGeneration() > T.InputGeneration && input.GetProblems().empty() && input.GetShortcutText(EEditorCommand::TogglePlay) == "Ctrl+P",
				"removing the override restores the shipped binding");
			T.WatchFiles(G, false);
			E.Execute(EEditorCommand::ResetLayout);
		} },
		{ 550u, "keyboard navigation", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			T.Check(E.GetViewport(EViewportTarget::Scene).GetFrame().bFocused, "the Scene view has focus");
			T.CameraStart = E.GetSceneCamera().Transform.GetTranslation();
			PostKey(G, VK_UP, 0x48, true, true);
		} },
		{ 580u, "Up held", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			const Vector3f moved = E.GetSceneCamera().Transform.GetTranslation() - T.CameraStart;
			const Vector3f forward = E.GetSceneCamera().GetLookDirection();
			T.Check(moved.x * forward.x + moved.y * forward.y + moved.z * forward.z > 0.2f, "Up moves the focused Scene camera forward, no mouse button needed");
			T.ReleaseSpeed = Distance(E.GetSceneCameraController().GetVelocity(), Vector3f(0.0f, 0.0f, 0.0f));
			PostKey(G, VK_UP, 0x48, true, false);
		} },
		{ 640u, "Up released", [] (CEditorSmokeTest& T, CEditor& E, CEngine&)
		{
			const float speed = Distance(E.GetSceneCameraController().GetVelocity(), Vector3f(0.0f, 0.0f, 0.0f));
			T.Check(T.ReleaseSpeed > 1.0f && speed < T.ReleaseSpeed * 0.5f, "released, it slows down");
		} },
		// A second at the very least, even at 250 frames per second.
		{ 900u, "Up stopped", [] (CEditorSmokeTest& T, CEditor& E, CEngine&)
		{
			T.Check(Distance(E.GetSceneCameraController().GetVelocity(), Vector3f(0.0f, 0.0f, 0.0f)) == 0.0f, "... and comes to a stop");
		} },
		// ---- game module hot reload: a build stood in for by a newer write time ----
		{ 910u, "rebuild in edit mode", [] (CEditorSmokeTest& T, CEditor& E, CEngine&)
		{
			T.GameReloads = E.GetGameReloads();
			T.EditEntities = E.GetEditWorld().GetEntities().Count();
			T.TouchGameBuild(E);
		} },
		{ 915u, "reloaded in edit mode", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			if (!T.bCanReload)
			{
				return;
			}
			T.Check(E.GetGameReloads() == T.GameReloads + 1u && E.GetGameModule().IsLoaded(), "a newer build of the game module is loaded");
			T.Check(E.GetEditWorld().GetEntities().Count() == T.EditEntities, "... and has built the edit world again");
			T.ArmMaterialEntriesCheck(G, "a module reload in edit mode");
			T.Capture(G, "15_reloaded");
			E.Execute(EEditorCommand::Play);
		} },
		{ 945u, "rebuild while playing", [] (CEditorSmokeTest& T, CEditor& E, CEngine&)
		{
			if (!T.bCanReload)
			{
				return;
			}
			const CPlaySession& play = E.GetPlaySession();
			T.Check(play.IsPlaying() && play.GetWorld()->Clock.SimulatedFrames > 0u, "the reloaded game plays");
			T.GameReloads = E.GetGameReloads();
			T.TouchGameBuild(E);
		} },
		{ 950u, "reloaded while playing", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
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
		} },
		{ 980u, "playing after a reload", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			if (!T.bCanReload)
			{
				return;
			}
			const CPlaySession& play = E.GetPlaySession();
			T.Check(play.IsPlaying() && play.GetWorld()->Clock.SimulatedFrames > 0u, "play starts again on the new build");
			T.Capture(G, "17_playing_after_reload");
			E.Execute(EEditorCommand::Stop);
		} },
		{ 1000u, "stopped after a reload", [] (CEditorSmokeTest& T, CEditor& E, CEngine&)
		{
			if (T.bCanReload)
			{
				T.Check(!E.GetPlaySession().IsPlaying(), "stopped");
			}
		} },
		// Text beyond ASCII in the editor's own widgets: the Editor panel's entity combo and name
		// field show the selected entity's name. A project whose names are all ASCII skips this.
		// A capture is of the frame it is asked in: the next selection waits a frame.
		{ 1010u, "entity names beyond ASCII", [] (CEditorSmokeTest& T, CEditor& E, CEngine&) { T.SelectNamedEntity(E, 0u); } },
		{ 1020u, "first such name", [] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.CaptureNamedEntity(G, 0u, "18_entity_name_1"); } },
		{ 1021u, "second such name", [] (CEditorSmokeTest& T, CEditor& E, CEngine&) { T.SelectNamedEntity(E, 1u); } },
		{ 1030u, "second such name, shown", [] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.CaptureNamedEntity(G, 1u, "19_entity_name_2"); } },
		{ 1031u, "third such name", [] (CEditorSmokeTest& T, CEditor& E, CEngine&) { T.SelectNamedEntity(E, 2u); } },
		{ 1040u, "third such name, shown", [] (CEditorSmokeTest& T, CEditor&, CEngine& G) { T.CaptureNamedEntity(G, 2u, "20_entity_name_3"); } },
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
		{ 1090u, "Data Browser table", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			if (!T.bCanEditFiles)
			{
				return;
			}
			assets::CAssetRegistry* registry = G.GetAssetRegistry();
			const std::filesystem::path file = paths::GetProjectContentDir() / FStringView(SmokeTableName).ToPath();
			FString error;
			T.Check(platform::WriteFileAtomic(file, FStringView(SmokeTableText), true, &error),
				FString::Format("{} written to Content/{}", SmokeTableName, error.IsEmpty() ? FString() : ": " + error));
			const std::optional<FString> mountPath = registry->GetMounts().ToMountPath(file);
			const FString scanned[] = { mountPath.value_or(FString()) };
			T.Check(mountPath.has_value() && registry->ScanPathsSynchronous(scanned, 30.0), FString::Format("the registry scanned {}", SmokeTableName));
			bool bType001 = false;
			if (mountPath.has_value())
			{
				registry->Live().ForEachDiagnosticAt(mountPath->View(), [&] (assets::EProblemSource, const SDiagnostic& Problem)
				{
					bType001 = bType001 || Problem.Code == assets::Type001;
				});
			}
			CDataBrowserPanel& browser = E.GetDataBrowser();
			browser.SetQuery(SmokeTableQuery);
			browser.bOpen = true;
			const bool bRan = browser.RefreshNow(G);
			const assets::CDataView* view = browser.GetView();
			T.Check(bType001 && bRan && view != nullptr && view->GetError().IsEmpty() && view->GetMatched() == SmokeTableRows
				&& view->GetFetchedCount() == SmokeTableRows,
				FString::Format("the Data Browser lists {} row(s) of {}, a table whose $rowType is not registered (TYPE001: {})",
					view != nullptr ? view->GetMatched() : 0u, SmokeTableQuery, bType001 ? "yes" : "no"));
		} },
		{ 1095u, "Data Browser drawn", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
		{
			if (!T.bCanEditFiles)
			{
				return;
			}
			CDataBrowserPanel& browser = E.GetDataBrowser();
			T.Check(browser.GetDrawnRows() == SmokeTableRows, FString::Format("the open Data Browser drew {} row(s)", browser.GetDrawnRows()));
			T.Capture(G, "21_data_browser");
			browser.bOpen = false;
		} },
		// The inspector edits Blank's scene (M6 piece L6, V19's smoke half), stepped every frame by UpdateDataEdits: an unsaved
		// edit shows in the payload, survives a module reload, and Undo restores it; Redo and Save write the canonical file.
		{ 1100u, "inspector edits", [] (CEditorSmokeTest& T, CEditor& E, CEngine& G)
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
			const std::optional<std::filesystem::path> file = G.GetAssetRegistry()->GetMounts().FromMountPath(data.ScenePath);
			data.File = file.value_or(std::filesystem::path());
			data.FileText = ReadFileText(data.File);
			const bool bTemplate = data.FileText.Contains(CameraLines[0]);
			data.From = bTemplate ? 0u : 1u;
			const bool bKnown = bTemplate || data.FileText.Contains(CameraLines[1]);
			T.Check(bKnown, FString::Format("{} holds one of the two camera lines the edits toggle between ('{}')", data.ScenePath, CameraLines[0]));
			if (!bKnown)
			{
				return;
			}
			const assets::CRegistryView& view = G.GetAssetRegistry()->Live();
			const std::optional<assets::SRecordId> record = view.Find(assets::GetIdOf(BlankSceneAsset));
			if (const std::optional<SInspectorTarget> target = record.has_value() ? MakeInspectorTarget(view, *record) : std::nullopt)
			{
				E.GetInspector().Open(*target);
			}
			data.Step = SDataSmoke::EStep::AwaitDocument;
			data.Deadline = platform::MakeDeadline(DataEditTimeoutSeconds);
		} },
		// The inspector edits a material (M7 decision 26), stepped every frame by UpdateMaterialInspectorEdit once the scene's
		// edits are done: an unsaved edit of its roughness shows in the live material, Undo restores it, Redo and Save write
		// the canonical file.
		{ 1110u, "inspector edits a material", [] (CEditorSmokeTest& T, CEditor&, CEngine&) { T.BeginMaterialInspectorEdit(); } },
	};

	// Hitches: the longest frame between two steps goes into the log with the next step.
	LongestFrameMs = (std::max)(LongestFrameMs, Engine.GetClock().GetDeltaSeconds() * 1000.0f);
	if (MetaStep == EMetaStep::AwaitProvider || MetaStep == EMetaStep::AwaitMeta)
	{
		UpdateMetaCreation(Engine);
	}
	UpdateMaterialReload(Engine);
	UpdateMaterialEntriesCheck(Engine);
	SDataSmoke& data = GetDataSmoke();
	const bool bDataEdits = data.Step != SDataSmoke::EStep::Idle && data.Step != SDataSmoke::EStep::Done;
	if (bDataEdits)
	{
		UpdateDataEdits(Editor, Engine, [this] (bool bPassed, FStringView What) { Check(bPassed, What); }, [&] { TouchGameBuild(Editor); });
	}
	UpdateMaterialInspectorEdit(Editor, Engine);
	while (NextStep < std::size(steps) && frame >= steps[NextStep].Frame)
	{
		const SStep& step = steps[NextStep++];
		Log(FString::Format("step: {} (frame {}, longest frame since the last step {:.1f} ms)", step.Name, frame, LongestFrameMs));
		LongestFrameMs = 0.0f;
		step.Run(*this, Editor, Engine);
	}

	// Done: quit once the captures are on disk and nothing is awaited.
	const bool bAwaiting = MetaStep == EMetaStep::AwaitProvider || MetaStep == EMetaStep::AwaitMeta
		|| (data.Step != SDataSmoke::EStep::Idle && data.Step != SDataSmoke::EStep::Done) || bAwaitingMaterialReload
		|| (InspectorEditStep != EInspectorEditStep::Idle && InspectorEditStep != EInspectorEditStep::Done) || !EntriesCheckAfter.IsEmpty();
	if (NextStep == std::size(steps) && !bFinished && !bAwaiting && !Engine.GetRenderer()->HasPendingCaptures())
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
			Check(scene.State == assets::EAssetState::Ready && scene.PublicRefs == 1u && residency.Contains("set World: holds it")
				&& !HasSet(Engine, "Play"), FString::Format("at exit only the edit world's set holds {} (public {}): it drops to the soft cache "
				"with the world, and the exit barrier releases its payload", scene.Name, scene.PublicRefs));
		}
		// Glyphs are rasterised as text first needs them: the atlas grows with what the run drew.
		const ImTextureData* atlas = ImGui::GetIO().Fonts->TexData;
		Log(FString::Format("UI font atlas: {}x{}", atlas->Width, atlas->Height));
		Log(Failures == 0u ? "PASSED" : FString::Format("FAILED: {} check(s)", Failures));
		Engine.RequestQuit(Failures == 0u ? 0 : 2);
	}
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
	Check(registry->IsInitialScanComplete() && report.bComplete, FString::Format("registry: {} records, initial scan {:.0f} ms",
		registry->Live().GetRecordCount(), report.TotalMs));
	// Recorded by the first BuildWorld itself: a scan that completes by this frame anyway (the Demo's takes less than
	// the window's start-up) proves nothing about the wait before it.
	Check(Editor.WasInitialScanCompleteAtFirstBuildWorld(), "the initial scan was complete when the first BuildWorld ran");
	Check(registry->Exists(assets::SAssetId {}) == assets::EExists::No, "the registry answers Exists with Yes or No once its scan is complete");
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
	Editor.GetAssetsPanel().SetQuery(AssetsPanelQuery);
}

void CEditorSmokeTest::CheckAssetsPanel (CEditor& Editor, CEngine& Engine)
{
	assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr)
	{
		return;
	}
	// What the registry itself answers, against what the panel shows (its tab may be behind Stats: its state, not
	// ImGui's, is checked).
	std::vector<assets::SRecordId> records;
	const std::optional<uint32> matched = registry->Live().RunText(AssetsPanelQuery, records);
	const CAssetsPanel& panel = Editor.GetAssetsPanel();
	Check(panel.GetError().IsEmpty() && panel.GetShownRevision() == registry->GetRevision(), "the Assets panel ran its query on the current revision");
	Check(matched.has_value() && panel.GetResultCount() == *matched && panel.GetShownCount() == std::min(*matched, CAssetsPanel::DefaultLimit),
		FString::Format("the Assets panel shows {} of {} record(s) of {}", panel.GetShownCount(), panel.GetResultCount(), AssetsPanelQuery));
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
	panel.RefreshNow(Engine);
	const std::shared_ptr<const assets::CRegistryView> view = registry->Acquire();
	std::vector<SDiagnostic> expected;
	assets::RunValidation(*view, assets::MakeProblemListOptions(*registry), expected);
	const std::vector<assets::SProblemEntry>& entries = panel.GetEntries();
	bool bSame = panel.GetShownRevision() == view->GetRevision() && entries.size() == expected.size();
	for (size_t i = 0u; bSame && i < entries.size(); ++i)
	{
		bSame = entries[i].Problem == expected[i];
	}
	const assets::SValidationCounts counts = assets::CountValidation(expected);
	panel.SetFilter(assets::SProblemFilter {});
	// The panel's options, which are validate's but for the providers: the lifecycle's, none where no lifecycle runs.
	const size_t providers = assets::MakeProblemListOptions(*registry).Providers.size();
	Check(bSame, FString::Format("the Asset problems panel lists {} problem(s) in {} asset(s), as RunValidation does with its options "
		"({} error(s), {} warning(s), {} info; {} mount(s) ask a VCS)", entries.size(), panel.GetGroups().size(), counts.Errors, counts.Warnings,
		counts.Infos, providers));
	if (!bSame)
	{
		for (const SDiagnostic& problem : expected)
		{
			Log(FString::Format("  validate: {} {} {}", FormatDiagnosticCode(problem.Code), problem.Subject, problem.Message));
		}
		for (const assets::SProblemEntry& entry : entries)
		{
			Log(FString::Format("  panel:    {} {} {}", FormatDiagnosticCode(entry.Problem.Code), entry.Problem.Subject, entry.Problem.Message));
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
	const auto engine = std::find_if(registry->GetMounts().GetMounts().begin(), registry->GetMounts().GetMounts().end(),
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
		const FString command = FString::Format("\"{}\" assets fix --engine", FString::FromPath((engine->OwnerRoot / "FRT.bat").make_preferred()));
		const auto copy = std::find_if(fixIts.begin(), fixIts.end(), [] (const assets::SProblemFixIt& Fix) { return Fix.Kind == assets::EProblemFixKind::Copy; });
		Check(copy != fixIts.end() && copy->Text == command && std::count_if(fixIts.begin(), fixIts.end(),
			[] (const assets::SProblemFixIt& Fix) { return Fix.Kind == assets::EProblemFixKind::Copy; }) == 1,
			FString::Format("a META001 on /{} offers {}", engine->Name, copy != fixIts.end() ? copy->Text : FString("no command")));
	}
	// Every host's registry runs the meta lifecycle (CEngine::StartUp): the writer's repairs /Project, a reader's only
	// reports (its META001 and the rest), so a metaless file is a problem in a read-only editor too.
	assets::CAssetRepairs* repairs = registry->GetRepairs();
	if (!registry->IsWriter())
	{
		Check(offered > 0u && enabled == 0u, FString::Format("the read-only editor offers {} fix-it(s) and none it could apply", offered));
		Check(repairs != nullptr && repairs->GetWriter() == nullptr && repairs->GetWriterOf(assets::ProjectMountId) == nullptr,
			"the read-only registry runs the meta lifecycle, reporting only");
	}
	else
	{
		Check(repairs != nullptr && repairs->GetWriterOf(assets::ProjectMountId) != nullptr,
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
	const size_t ofCode = static_cast<size_t>(std::count_if(entries.begin(), entries.end(),
		[&] (const assets::SProblemEntry& Entry) { return Entry.Problem.Code == entries.front().Problem.Code; }));
	Check(shown == ofCode, FString::Format("the Asset problems panel filtered by code {} shows its {} problem(s)", filter.Code.IsEmpty() ? "(none)" : filter.Code, ofCode));
	panel.SetFilter(assets::SProblemFilter {});

	// "Go to" an entry with a record if there is one, else the first.
	uint32 target = 0u;
	for (uint32 i = 0u; i < entries.size(); ++i)
	{
		if (!entries[i].Type.IsEmpty())
		{
			target = i;
			break;
		}
	}
	GoToEntry = entries[target];   // the entry itself: a later list may hold it at another index
	GoToQuery = assets::MakeGoToQuery(entries[target]);
	bGoToListsSomething = !entries[target].Type.IsEmpty() || entries[target].bFolder;   // an orphan meta's folder may hold none
}

void CEditorSmokeTest::GoToProblem (CEditor& Editor)
{
	if (!GoToQuery.IsEmpty())
	{
		Editor.GetProblemsPanel().GoTo(Editor.GetAssetsPanel(), GoToEntry);
	}
}

void CEditorSmokeTest::CheckProblemsDrawn (CEditor& Editor)
{
	const CAssetProblemsPanel& panel = Editor.GetProblemsPanel();
	if (panel.GetEntries().empty())
	{
		return;
	}
	Check(panel.GetRowsDrawn() > 0u, FString::Format("the Asset problems panel drew {} row(s) of {} group(s) last frame", panel.GetRowsDrawn(),
		panel.GetGroups().size()));
}

void CEditorSmokeTest::CheckProblemsGoTo (CEditor& Editor, CEngine& Engine)
{
	assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr || GoToQuery.IsEmpty())
	{
		return;
	}
	const CAssetsPanel& assets = Editor.GetAssetsPanel();
	Check(assets.GetQuery() == GoToQuery && assets.GetError().IsEmpty() && (assets.GetResultCount() > 0u || !bGoToListsSomething),
		FString::Format("the Asset problems panel's Go to lists {} record(s) in the Assets panel ({})", assets.GetResultCount(), GoToQuery));
	// Back to what the Assets panel showed.
	Editor.GetAssetsPanel().SetQuery(AssetsPanelQuery);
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
