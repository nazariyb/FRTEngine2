#include "InspectorPanel.h"

#include <algorithm>
#include <utility>

#include "imgui.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Browsing/PickerQuery.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/DocumentWriters.h"
#include "Assets/Registry/DataView.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/VcsStatusTable.h"
#include "Engine/AssetStage.h"
#include "Engine/Engine.h"
#include "Platform/Timestamp.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/TypeRegistry.h"
#include "UI/ImGuiString.h"
#include "Unicode/DisplayText.h"

#include "EditorContext.h"
#include "EditorDialogs.h"
#include "EditorPanels.h"


namespace frt::editor
{
namespace
{
const ImVec4 ErrorColor(1.0f, 0.45f, 0.35f, 1.0f);
const ImVec4 ReadOnlyColor(1.0f, 0.8f, 0.2f, 1.0f);
const ImVec4 DirtyColor(1.0f, 0.75f, 0.35f, 1.0f);


// The mailbox: whoever selects asks here, and the inspector makes it the selection at its next Draw (main thread).
struct SInspectRequest
{
	bool bPending = false;
	std::optional<SInspectorTarget> Target;   // resolved by the panel that asked
	FString Path;                             // else a mount path the inspector resolves
	FString Field;                            // within Target: SelectionEntry_D::Path
};


SInspectRequest GRequest;
assets::SAssetId GInspected;

[[nodiscard]] const reflect::STypeInfo* TypeInfoOf (reflect::TypeId Type) noexcept
{
	return reflect::CTypeRegistry::Get().Get(Type);
}

// A Material.Legacy record (asset-manager M7 decision 26): its record type is frt.Material, a data asset, so it is listed
// and opens - read-only, CDataDocument says why - though its file is a `.frtmat.yml`, not a `.frt` document.
[[nodiscard]] bool IsLegacyMaterialRecord (const assets::SAssetData& Data) noexcept
{
	return Data.Type == reflect::core_types::Get().Material
		&& Data.MountPath.View().EndsWith<ESearchCase::IgnoreCaseAscii>(".frtmat.yml");
}
}


FString SInspectorTarget::GetRecordPath () const
{
	return RowKey.IsEmpty() ? MountPath : FString::Format("{}#{}", MountPath, RowKey);
}

std::optional<SInspectorTarget> MakeInspectorTarget (const assets::CRegistryView& View, assets::SRecordId Record)
{
	assets::SAssetData data;
	if (!View.GetRecord(Record, data))
	{
		return std::nullopt;
	}
	const reflect::STypeInfo* info = TypeInfoOf(data.Type);
	SInspectorTarget target;
	target.Id = data.Id;
	target.Type = data.Type;
	if (Record.IsSubEntry())
	{
		assets::SAssetData owner;
		if (info == nullptr || info->Role != reflect::ETypeRole::TableRow
			|| !View.GetRecord(View.GetOwner(Record), owner))
		{
			return std::nullopt;
		}
		target.MountPath = owner.MountPath;
		target.RowKey = data.Name;
		target.bCsv = !assets::IsDocumentPath(owner.MountPath);
		return target;
	}
	if (info == nullptr || info->Role != reflect::ETypeRole::DataAsset
		|| !(assets::IsDocumentPath(data.MountPath) || IsLegacyMaterialRecord(data)))
	{
		return std::nullopt;
	}
	target.MountPath = data.MountPath;
	return target;
}

void InspectRecord (const assets::CRegistryView& View, assets::SRecordId Record)
{
	if (std::optional<SInspectorTarget> target = MakeInspectorTarget(View, Record))
	{
		GRequest = SInspectRequest { true, std::move(target), {}, {} };
	}
}

void InspectPath (FStringView MountPath)
{
	GRequest = SInspectRequest { true, std::nullopt, FString(MountPath), {} };
}

bool IsInspected (const assets::SAssetId& Id) noexcept
{
	return GInspected.IsValid() && GInspected == Id;
}


const assets::CMountTable* CEditorDocumentHost::GetMounts ()
{
	const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	return registry != nullptr ? &registry->GetMounts() : nullptr;
}

assets::SDocumentWriteAccess CEditorDocumentHost::GetWriteAccess (FStringView MountPath)
{
	assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr)
	{
		return { nullptr, "there is no asset registry here" };
	}
	assets::CAssetRepairs* repairs = registry->GetRepairs();
	if (!registry->IsWriter() || repairs == nullptr)
	{
		return {
			nullptr,
			Engine.GetConfig().Get("Assets", "ReadOnly", false)
				? FString("this process is read-only (-Assets:ReadOnly=1, or a scripted run)")
				: FString("a guest: another process owns the project and writes it")
		};
	}
	const assets::CMountTable& mounts = registry->GetMounts();
	const std::optional<std::filesystem::path> path = mounts.FromMountPath(MountPath);
	const assets::SMount* mount = path.has_value() ? mounts.FindContaining(*path) : nullptr;
	assets::CAssetWriter* writer = mount != nullptr ? repairs->GetWriterOf(mount->Id) : nullptr;
	if (writer == nullptr)
	{
		return {
			nullptr,
			FString::Format(
				"this process does not write {} (its owner root's mounts only)",
				mount != nullptr ? FString::Format("/{}", mount->Name) : unicode::ToDisplayText(MountPath))
		};
	}
	if (repairs->IsWorking())
	{
		return { nullptr, {}, true };
	}
	return { writer, {} };
}

jobs::CWorkerPool* CEditorDocumentHost::GetWorkerPool ()
{
	return &Engine.GetWorkerPool();
}

void CEditorDocumentHost::BeforeWrite (const assets::SAssetOp& Op)
{
	assets::CFileWatcherService* watcher = Engine.GetFileWatcher();
	const assets::CMountTable* mounts = GetMounts();
	if (watcher == nullptr || mounts == nullptr)
	{
		return;
	}
	assets::ForEachExpectedWrite(Op, [&] (FStringView MountPath, const hash::SContentHash& Hash, uint64 Size)
	{
		if (const std::optional<std::filesystem::path> path = mounts->FromMountPath(MountPath))
		{
			watcher->ExpectWrite(*path, Hash, Size, platform::MakeDeadline(10.0));
		}
	});
}

void CEditorDocumentHost::AfterWrite (const assets::SAssetOp& Op)
{
	if (assets::CAssetRegistry* registry = Engine.GetAssetRegistry())
	{
		for (const assets::SAssetOpStep& step : Op.Steps)
		{
			(void)registry->RequestAnalyze(step.Path);
		}
	}
}


CRegistryReferenceResolver::CRegistryReferenceResolver (const EditorContext_H& Context, FStringView Object)
	: Engine(Context.Engine)
{
	Host.Object = FString(Object);
	Host.View = Context.View.get();
	Host.State = &Context.State;
	Host.FindPicture = [&panels = Context.Panels] (const assets::SAssetId& Asset)
	{
		return panels.Thumbnails.Find(Asset);
	};
	Host.ShowTarget = [&panels = Context.Panels] (const assets::SAssetId& Asset) { panels.OpenAsset({ Asset, {} }); };
	Host.ShowInBrowser = [&panels = Context.Panels] (const assets::SAssetId& Asset)
	{
		panels.ShowInBrowser({ Asset, {} });
	};
	const assets::CAssetRegistry* const registry = Context.Engine.GetAssetRegistry();
	Host.bScanning = registry != nullptr && !registry->IsInitialScanComplete();
	Host.VcsStatus = Context.VcsStatus;
}

bool CRegistryReferenceResolver::DrawCell (const ui::ReferenceCell_D& Cell, assets::SArchiveRef& Out) const
{
	return ui::DrawReferenceCell(*this, Host, Cell, Out);
}

bool CRegistryReferenceResolver::Resolve (
	FStringView Text,
	reflect::TypeId Target,
	bool bRow,
	assets::SArchiveRef& Out,
	FString& OutError) const
{
	const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr || !registry->IsInitialScanComplete())
	{
		OutError = "the asset registry is not ready";
		return false;
	}
	const assets::CRegistryView& view = registry->Live();
	std::optional<assets::SRecordId> record;
	SDiagnostic error;
	if (Text.StartsWith('/'))
	{
		record = view.FindByPath(Text, &error);
	}
	else if (Text.Contains(':'))
	{
		record = view.FindPrimaryText(Text);
	}
	else
	{
		OutError = "type a mount path (/Project/...), Alias:Name or DataTable:Name#Row";
		return false;
	}
	if (!record.has_value())
	{
		OutError = error.Message.IsEmpty() ? FString::Format("nothing is at {}", Text) : error.Message;
		return false;
	}
	assets::SAssetData data;
	(void)view.GetRecord(*record, data);
	const reflect::STypeInfo* target = TypeInfoOf(Target);
	const reflect::STypeInfo* found = TypeInfoOf(data.Type);
	const bool bIsRow = record->IsSubEntry() && found != nullptr && found->Role == reflect::ETypeRole::TableRow;
	if (bRow != bIsRow)
	{
		OutError = bRow
			? FString::Format("{} is no table row (DataTable:Name#Row names one)", Text)
			: FString::Format("{} is a table row; this field takes an asset", Text);
		return false;
	}
	// Non-reflected assets (a texture, a model) have no reflected type to check here: the registry's REF003 says it later.
	if (target != nullptr && data.Type != reflect::InvalidTypeId && !view.IsOfType(*record, target->Name))
	{
		OutError = FString::Format(
			"{} is a {}, not a {}", Text, found != nullptr ? found->Name : FStringView("?"), target->Name);
		return false;
	}
	Out = assets::MakeReference(view, *record);
	return true;
}

FString CRegistryReferenceResolver::Describe (const assets::SArchiveRef& Ref) const
{
	const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr || !registry->IsInitialScanComplete())
	{
		return {};
	}
	const assets::CRegistryView& view = registry->Live();
	const std::optional<assets::SRecordId> record = view.Find(Ref.Id);
	assets::SAssetData data;
	if (!record.has_value() || !view.GetRecord(*record, data))
	{
		return {};
	}
	return data.MountPath;
}


CInspectorPanel::CInspectorPanel (CEngine& InEngine) noexcept
	: Engine(InEngine)
{}

CInspectorPanel::~CInspectorPanel () = default;

void CInspectorPanel::ShutDown ()
{
	CloseCsvView();
}

void CInspectorPanel::CloseCsvView ()
{
	if (CsvView != nullptr)
	{
		CsvView->CancelReads();   // queued reads dropped; running ones finish on their own state
	}
	CsvView.reset();
}

void CInspectorPanel::Open (const assets::SelectionEntry_D& Entry)
{
	const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr)
	{
		return;
	}
	const assets::CRegistryView& view = registry->Live();
	const std::optional<assets::SRecordId> record = view.Find(Entry.Asset);
	if (std::optional<SInspectorTarget> target = record.has_value() ? MakeInspectorTarget(view, *record) : std::nullopt)
	{
		GRequest = SInspectRequest { true, std::move(target), {}, Entry.Path };
	}
}

void CInspectorPanel::Open (const SInspectorTarget& NewTarget)
{
	GRequest = SInspectRequest { true, NewTarget, {}, {} };
}

void CInspectorPanel::SetTarget (const SInspectorTarget& NewTarget)
{
	if (!(NewTarget.Id == Target.Id && NewTarget.MountPath == Target.MountPath))
	{
		Target = NewTarget;
		bTargetChanged = true;
	}
}

void CInspectorPanel::FollowSelection (const assets::AssetSelection_T& Selection)
{
	const assets::SelectionEntry_D* const focused = Selection.GetFocused();
	if (std::optional<SInspectorTarget> asked = std::exchange(Asked, std::nullopt);
		asked.has_value() && focused != nullptr && focused->Asset == asked->Id)
	{
		SelectionRevision = Selection.GetRevision();
		SetTarget(*asked);
		bOpen = true;
		bFocusNextDraw = true;
		return;
	}
	const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (Selection.GetRevision() == SelectionRevision || registry == nullptr || !registry->IsInitialScanComplete())
	{
		return;
	}
	SelectionRevision = Selection.GetRevision();
	if (focused == nullptr || !focused->Asset.IsValid())
	{
		return;
	}
	const assets::CRegistryView& view = registry->Live();
	if (const std::optional<assets::SRecordId> record = view.Find(focused->Asset))
	{
		if (const std::optional<SInspectorTarget> target = MakeInspectorTarget(view, *record))
		{
			SetTarget(*target);
		}
	}
}

void CInspectorPanel::TakeRequests (assets::AssetSelection_T& Selection)
{
	if (!GRequest.bPending)
	{
		return;
	}
	const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (!GRequest.Target.has_value() && registry != nullptr && !registry->IsInitialScanComplete())
	{
		return;   // a path resolves once the registry has scanned: the request waits for it (a smoke step at start-up)
	}
	SInspectRequest request = std::move(GRequest);
	GRequest = {};
	if (!request.Target.has_value() && registry != nullptr)
	{
		const assets::CRegistryView& view = registry->Live();
		if (const std::optional<assets::SRecordId> record = view.FindByPath(request.Path))
		{
			request.Target = MakeInspectorTarget(view, *record);
		}
	}
	if (request.Target.has_value())
	{
		Selection.Select({ { request.Target->Id, std::move(request.Field) } });
		Asked = std::move(request.Target);
	}
}

void CInspectorPanel::Sync (assets::CDocumentSet& Documents)
{
	if (bTargetChanged)
	{
		Access.reset();
		CloseCsvView();
		OpenError.Clear();
		Problems.clear();
		ProblemsRevision = ~0ull;
		bTargetChanged = false;
	}
	if (!Target.IsValid() || Target.bCsv)
	{
		return;
	}
	// Its file may have been mended since: a new revision of the registry tries again.
	const assets::CAssetRegistry* const registry = Engine.GetAssetRegistry();
	if (const uint64 revision = registry != nullptr ? registry->Live().GetRevision() : 0u;
		std::exchange(OpenErrorRevision, revision) != revision)
	{
		OpenError.Clear();
	}
	assets::CDataDocument* document = Documents.Find(Target.Id);
	if (document == nullptr && OpenError.IsEmpty())
	{
		SDiagnostic problem;
		document = Documents.Open(Target.Id, Target.MountPath, &problem);
		if (document == nullptr)
		{
			OpenError = problem.Message.IsEmpty() ? FString("the document could not be opened") : problem.Message;
		}
	}
	if (document == nullptr)
	{
		Access.reset();
		return;
	}
	if (!Access.has_value() || Access->GetDocument() != document)
	{
		Access.reset();
		if (document->IsTable() != !Target.RowKey.IsEmpty()
			|| (document->IsTable() && document->FindRowKey(Target.Id.SubId).IsEmpty()))
		{
			OpenError =
				FString::Format("{} names nothing in its document", unicode::ToDisplayText(Target.GetRecordPath()));
			return;
		}
		Access.emplace(Documents, Target.Id, document->GetObjectType());
	}
}

void CInspectorPanel::ReconcileDocuments (assets::CDocumentSet& Documents)
{
	// Every open document, shown or not, at each registry revision and after any document changed (opened, edited, undone:
	// revisions are new at each change and never repeat, so the newest one and the count say it), so that coming back to a
	// document never shows the bytes its file had before a pull (CDocumentSet::ReconcileWithDisk). Not while requests wait:
	// a queued Revert or Save is about to change what the documents last read.
	const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr || !registry->IsInitialScanComplete() || Documents.HasPending()
		|| Documents.GetCount() == 0u)
	{
		return;
	}
	uint64 newest = 0u;
	for (const assets::CDataDocument* document : Documents.GetDocuments())
	{
		newest = std::max(newest, document->GetRevision());
	}
	if (registry->GetRevision() == ReconciledRevision && Documents.GetCount() == ReconciledCount
		&& newest == ReconciledDocumentRevision)
	{
		return;
	}
	ReconciledRevision = registry->GetRevision();
	ReconciledCount = Documents.GetCount();
	ReconciledDocumentRevision = newest;
	const assets::CRegistryView& view = registry->Live();
	(void)Documents.ReconcileWithDisk([&view] (FStringView MountPath)
	{
		assets::SFileData file;
		const std::optional<uint32> row = view.FindFile(MountPath);
		return row.has_value() && view.GetFile(*row, file) ? file.ContentHash : hash::SContentHash {};
	});
}

void CInspectorPanel::RefreshProblems ()
{
	const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr || !registry->IsInitialScanComplete() || registry->GetRevision() == ProblemsRevision)
	{
		return;
	}
	ProblemsRevision = registry->GetRevision();
	Problems.clear();
	const assets::CRegistryView& view = registry->Live();
	if (const std::optional<assets::SRecordId> record = view.FindByPath(Target.GetRecordPath()))
	{
		view.ForEachDiagnostic(*record, [this] (const SDiagnostic& Problem) { Problems.push_back(Problem); });
	}
	if (Access.has_value())
	{
		if (assets::CDataDocument* document = Access->GetDocument())
		{
			document->SetRecordProblems(Problems);
		}
	}
}

/**
 * What the inspector says above a material document's fields when the document names a base: (asset-manager M9a decision 63:
 * C9's documents are the first with one) - "values not set here come from <base mount path>#<label>; greyed values show C++
 * defaults, not the base's, until M11", the base's file as the registry's View names its GUID now (the reference's path hint
 * without a record), its label the reference's sub. The inspector reads no base: layer before M11, so a value the document
 * leaves out shows SMaterial's default greyed, not what the base gives it. Empty for any other document, and for a base: the
 * Material builder reads as no base (`null`, `$asset: null`) or refuses (not a reference, a row: DATA009; a sub-asset named by
 * its native id or by a label other than a model's `material:` entry: BUILD001), read as the builder reads it
 * (reflect::ReadAssetRefNode). DescribeMaterialBaseOf reads a document's tree from its Root. The editor's smoke test
 * checks the line through these functions (EditorSmokeTest.cpp declares them) and GetDrawnMaterialBase.
 */
FString DescribeMaterialBaseOf (reflect::HDataNode Root, const assets::CRegistryView* View)
{
	assets::SArchiveRef base;
	if (Root.FindChild("$type").GetText() != FStringView("frt.Material")
		|| !reflect::ReadAssetRefNode(Root.FindChild("base"), base) || base.IsNull() || base.IsRow())
	{
		return {};
	}
	if (base.Id.SubId != 0u && !base.Sub.View().StartsWith(FStringView("material:")))
	{
		// BUILD001 (MaterialBuilder.cpp's ReadBaseReference, its MaterialSubPrefix rule): a sub-asset named by its native id, or by
		// a label that is not a model's material: entry, is no base the builder takes (cross-piece review G5-1).
		return {};
	}
	FString path = base.Path;
	assets::SAssetData data;
	if (const std::optional<assets::SRecordId> record =
		View != nullptr ? View->Find(assets::SAssetId { base.Id.Guid, 0u }) : std::nullopt;
		record.has_value() && View->GetRecord(*record, data))
	{
		path = data.MountPath;
	}
	if (!base.Sub.IsEmpty())
	{
		path = FString::Format("{}#{}", path, base.Sub);   // a model's material: entry
	}
	return FString::Format(
		"values not set here come from {}; greyed values show C++ defaults, not the base's, until M11", path);
}

FString DescribeMaterialBase (const assets::CDataDocument& Document, const assets::CRegistryView* View)
{
	return DescribeMaterialBaseOf(Document.GetTree().GetRoot(), View);
}


namespace
{
// What DrawHeader last drew above a document's fields (M9a decision 63's line; empty: none), and for which document: what the
// smoke test reads (GetDrawnMaterialBase), so the line on screen is checked, not only DescribeMaterialBase's answer.
const assets::CDataDocument* GDrawnBaseDocument = nullptr;
FString GDrawnBase;
}


FString GetDrawnMaterialBase (const assets::CDataDocument& Document)
{
	return &Document == GDrawnBaseDocument ? GDrawnBase : FString();
}

void CInspectorPanel::Revert (const EditorContext_H& Context, const assets::CDataDocument& Document)
{
	const assets::SAssetId id = Document.GetId();
	if (!Document.IsDirty())
	{
		Context.Documents.RequestRevert(id);
		return;
	}
	EditorDialog_D dialog;
	dialog.Title = FString::Format(
		"Throw away the unsaved changes in {}?",
		unicode::ToDisplayText(assets::GetMountPathLeaf(Document.GetMountPath())));
	dialog.Buttons = { { "Revert", {}, true }, { "Cancel" } };
	Context.Dialogs.Ask(std::move(dialog), [&documents = Context.Documents, id] (const EditorDialog_D&, uint32 Button)
	{
		if (Button == 0u)
		{
			documents.RequestRevert(id);
		}
	});
}

void CInspectorPanel::DrawHeader (const EditorContext_H& Context, assets::CDataDocument& Document)
{
	const assets::CAssetRegistry* const registry = Engine.GetAssetRegistry();
	const FString base = DescribeMaterialBase(
		Document, registry != nullptr && registry->IsInitialScanComplete() ? &registry->Live() : nullptr);
	GDrawnBaseDocument = &Document;
	GDrawnBase.Clear();
	if (!base.IsEmpty())
	{
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextDisabled("%s", unicode::ToDisplayText(base).CStr());
		ImGui::PopTextWrapPos();
		GDrawnBase = base;
	}
	const reflect::HDataNode root = Document.GetTree().GetRoot();
	const FStringView type = root.FindChild("$type").GetText();
	ImGui::TextDisabled("$type");
	ImGui::SameLine();
	ui::TextUnformatted(type);
	if (Document.IsTable())
	{
		ImGui::SameLine();
		ImGui::TextDisabled("$rowType");
		ImGui::SameLine();
		ui::TextUnformatted(root.FindChild("$rowType").GetText());
	}
	ui::TextUnformatted(unicode::ToDisplayText(Target.GetRecordPath()));
	if (Document.IsDirty())
	{
		ImGui::SameLine();
		ImGui::PushStyleColor(ImGuiCol_Text, DirtyColor);
		ImGui::TextUnformatted("*");
		ImGui::PopStyleColor();
		if (ImGui::IsItemHovered())
		{
			ImGui::SetTooltip("Unsaved edits");
		}
	}
	if (Document.IsReadOnly())
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ReadOnlyColor);
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextUnformatted(FString::Format("Read-only: {}", Document.GetReadOnlyReason()).CStr());
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();
	}

	// As the panel appears, ImGui gives the keyboard to its first button that can be pressed, and one Enter too many would take
	// back what the last one made. A text cannot be pressed.
	ImGui::SetItemDefaultFocus();
	assets::AssetCommands_T* const commands = Context.Commands;
	ImGui::BeginDisabled(commands == nullptr || Document.IsReadOnly() || !Document.IsDirty());
	if (ImGui::Button("Save"))
	{
		assets::SAssetCommand save;
		save.Kind = assets::AssetCommandKind_E::Save;
		save.Items.push_back({ .Asset = Document.GetId() });
		commands->Submit(std::move(save));
	}
	ImGui::EndDisabled();
	ImGui::SameLine();
	// A read-only document can always be read again: what made it read-only may have gone since (a check-out the VCS
	// refused: the lock released, the server back), and Revert asks again (the next edit checks out anew).
	ImGui::BeginDisabled(!Document.IsDirty() && Document.GetUndoStack().empty() && !Document.IsReadOnly());
	if (ImGui::Button("Revert"))
	{
		Revert(Context, Document);
	}
	if (Document.IsReadOnly() && ImGui::IsItemHovered())
	{
		ImGui::SetTooltip("Read the file again, and ask again whether it can be written");
	}
	ImGui::EndDisabled();
	const auto drawStep = [] (const char* Label, const FString& What)
	{
		ImGui::SameLine();
		ImGui::BeginDisabled(What.IsEmpty());
		const bool bPressed = ImGui::Button(Label);
		if (!What.IsEmpty() && ImGui::IsItemHovered())
		{
			ImGui::SetTooltip("%s %s", Label, What.CStr());
		}
		ImGui::EndDisabled();
		return bPressed;
	};
	if (drawStep("Undo", commands != nullptr ? commands->DescribeUndo() : FString()))
	{
		commands->Undo();
	}
	if (drawStep("Redo", commands != nullptr ? commands->DescribeRedo() : FString()))
	{
		commands->Redo();
	}
	if (!Document.GetStatus().IsEmpty())
	{
		ImGui::PushStyleColor(
			ImGuiCol_Text, Document.IsStatusError() ? ErrorColor : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
		ImGui::PushTextWrapPos(0.0f);
		ui::TextUnformatted(Document.GetStatus());
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();
	}
}

void CInspectorPanel::DrawCsvRow ()
{
	ui::TextUnformatted(unicode::ToDisplayText(Target.GetRecordPath()));
	ImGui::PushStyleColor(ImGuiCol_Text, ReadOnlyColor);
	ImGui::PushTextWrapPos(0.0f);
	ImGui::TextUnformatted(
		"A CSV table is read-only here: edit its .csv file (the inspector edits CSV rows with M11).");
	ImGui::PopTextWrapPos();
	ImGui::PopStyleColor();
	assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr || !registry->IsInitialScanComplete())
	{
		return;
	}
	const assets::CRegistryView& view = registry->Live();
	const std::optional<assets::SRecordId> record = view.FindByPath(Target.GetRecordPath());
	if (!record.has_value())
	{
		ImGui::TextDisabled("The row is not in the registry (any more).");
		return;
	}
	if (CsvView == nullptr)
	{
		// Slow reads on the pool, as the Data Browser's, whose epoch tells the view a module barrier rebound the row's type.
		CsvView = std::make_unique<assets::CDataView>(Engine.GetDerivedDataCache(), &Engine.GetWorkerPool());
	}
	CsvView->SetQuery(assets::CDataView::MakeOpenQuery(view, *record));
	for (const assets::SDataColumn& column : CsvView->GetOptionalColumns())
	{
		if (column.Kind == assets::EDataColumnKind::Slow && !CsvView->IsColumnShown(column.Key.View()))
		{
			CsvView->ShowColumn(column.Key.View(), true);
		}
	}
	const assets::VcsStatusTable_T* const status = Engine.GetAssetStage()->GetVcsStatusTable();
	CsvView->SetVcsStatus(status != nullptr ? status->GetSnapshot() : nullptr);
	(void)CsvView->Update(view, &registry->GetMounts());
	if (CsvView->GetFetchedCount() == 0u)
	{
		return;
	}
	if (ImGui::BeginTable(
		"##csv", 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg))
	{
		const std::vector<assets::SDataColumn>& columns = CsvView->GetColumns();
		for (uint32 c = 0u; c < columns.size(); ++c)
		{
			if (columns[c].Kind == assets::EDataColumnKind::System)
			{
				continue;
			}
			ImGui::TableNextRow();
			ImGui::TableSetColumnIndex(0);
			ui::TextUnformatted(columns[c].Key);
			ImGui::TableSetColumnIndex(1);
			ui::TextUnformatted(CsvView->FormatCell(view, 0u, c));
		}
		ImGui::EndTable();
	}
}

void CInspectorPanel::Execute (EEditorCommand Command, const EditorContext_H& Context)
{
	(void)Command;
	(void)Context;
}

void CInspectorPanel::Draw (const EditorContext_H& Context)
{
	FollowSelection(Context.Selection);
	TakeRequests(Context.Selection);
	GInspected = Target.Id;
	ReconcileDocuments(Context.Documents);
	bFocused = false;
	if (!bOpen)
	{
		bWasVisible = false;
		return;
	}
	Sync(Context.Documents);
	if (bFocusNextDraw)
	{
		// A selection brings a hidden tab forward; one already on screen keeps the focus where it is.
		if (!bWasVisible)
		{
			ImGui::SetNextWindowFocus();
		}
		bFocusNextDraw = false;
	}
	ImGui::SetNextWindowSize(ImVec2(440.0f, 560.0f), ImGuiCond_FirstUseEver);
	const bool bVisible = ImGui::Begin(Name, &bOpen);
	bFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
	bWasVisible = bVisible;
	if (bVisible)
	{
		if (!Target.IsValid())
		{
			ImGui::TextDisabled("Select a data asset, or a row of a table, in the Data Browser.");
		}
		else if (Target.bCsv)
		{
			DrawCsvRow();
		}
		else if (!OpenError.IsEmpty())
		{
			ui::TextUnformatted(unicode::ToDisplayText(Target.GetRecordPath()));
			ImGui::PushStyleColor(ImGuiCol_Text, ErrorColor);
			ImGui::PushTextWrapPos(0.0f);
			ui::TextUnformatted(OpenError);
			ImGui::PopTextWrapPos();
			ImGui::PopStyleColor();
		}
		else if (assets::CDataDocument* document = Access.has_value() ? Access->GetDocument() : nullptr)
		{
			RefreshProblems();
			DrawHeader(Context, *document);
			ImGui::Separator();
			if (ImGui::BeginChild("##fields"))
			{
				const FString prefix = Target.RowKey.IsEmpty() ? FString() : FString::Format("Rows.{}.", Target.RowKey);
				const CRegistryReferenceResolver references(Context, Target.GetRecordPath());
				ui::SReflectedObjectOptions options;
				options.References = &references;
				options.Problems = Problems;
				options.ProblemPathPrefix = prefix;
				ui::DrawReflectedObject(*Access, options);
			}
			ImGui::EndChild();
		}
	}
	ImGui::End();
}
}
