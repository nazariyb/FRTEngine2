#include "EditorSmokeTest.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

#include "EnginePaths.h"
#include "Window.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Browsing/BrowserActions.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSet.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/ProblemList.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Engine/AssetStage.h"
#include "Engine/Automation.h"
#include "Engine/Engine.h"
#include "Graphics/Model.h"
#include "Graphics/Render/MaterialData.h"
#include "Graphics/Render/Renderer.h"
#include "Graphics/Render/Scene/GpuGeometryPool.h"
#include "Graphics/Render/Scene/GpuScene.h"
#include "Hash/StableHash.h"
#include "Input/InputSystem.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/DataTreeYaml.h"
#include "UI/Assets/AssetBrowser.h"
#include "UI/Assets/AssetPane.h"
#include "UI/Assets/AssetPicker.h"
#include "UI/Assets/NameField.h"

#include "imgui.h"
#include "imgui_internal.h"   // which tab is in front

#include "Editor.h"
#include "EditorContext.h"
#include "EditorDialogs.h"
#include "EditorPanels.h"


namespace frt::editor
{
namespace
{
using assets::AssetCommandKind_E;
using assets::AssetCommandState_E;
using assets::SAssetCommand;
using assets::SAssetData;
using assets::SAssetId;
using assets::SelectionEntry_D;
using assets::SRecordId;

// Everything that the steps make is in this folder, which goes again at their end: the next run finds the project as this
// one did.
constexpr FStringLiteral kRunFolder = "/Project/SmokeBrowser";
constexpr FStringLiteral kMaterialType = "frt.Material";

// What the steps need of the project, by the GUIDs of its metas; a project without them skips the steps.
constexpr FStringLiteral kSponzaGuid = "6a206175ca79435082bc96b57a22904d";
// A texture that Sponza.gltf names by its path, and one of its materials by its GUID.
constexpr FStringLiteral kSponzaTextureGuid = "a7410b977f4d437f8619d3d91421fa2e";
constexpr FStringLiteral kDuckGuid = "38cc1301eff24814951eedafd5800f8d";
// A material that Duck.gltf's meta puts into one of the model's slots.
constexpr FStringLiteral kDuckMaterialGuid = "a5737728d59f41aa91114cc08654f84b";

// Building a model again, and loading what it changes.
constexpr double kBuildSeconds = 120.0;

// Two pictures of one pixel, a red and a blue one: two files of the same name are told apart by their bytes.
constexpr uint8 kRedPng[] = {
	0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
	0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4,
	0x89, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x44, 0x41, 0x54, 0x78, 0xDA, 0x63, 0x38, 0x21, 0x27, 0xF7,
	0x1F, 0x00, 0x04, 0xBA, 0x02, 0x04, 0xE1, 0x09, 0x0D, 0xD7, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
	0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82
};
constexpr uint8 kBluePng[] = {
	0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
	0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4,
	0x89, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x44, 0x41, 0x54, 0x78, 0xDA, 0x63, 0x90, 0xB3, 0x39, 0xF1,
	0x1F, 0x00, 0x03, 0xC0, 0x02, 0x22, 0xA3, 0xB8, 0x6B, 0xAB, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
	0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82
};


// ---------------- Keys and the mouse ----------------


// A key as Windows names it in a message, and as the engine does.
struct WindowKey_D
{
	uint32 Virtual = 0u;
	input::KeyCode Code = input::KeyCode::Unknown;
	bool bExtended = false;
};


constexpr WindowKey_D kControl { VK_CONTROL, input::KeyCode::LeftCtrl };
constexpr WindowKey_D kDown { VK_DOWN, input::KeyCode::ArrowDown, true };
constexpr WindowKey_D kEnter { VK_RETURN, input::KeyCode::Enter };
constexpr WindowKey_D kEscape { VK_ESCAPE, input::KeyCode::Escape };
constexpr WindowKey_D kDelete { VK_DELETE, input::KeyCode::Delete, true };
constexpr WindowKey_D kF2 { VK_F2, input::KeyCode::F2 };
constexpr WindowKey_D kF { 'F', input::KeyCode::F };
constexpr WindowKey_D kT { 'T', input::KeyCode::T };
constexpr WindowKey_D kZ { 'Z', input::KeyCode::Z };

// The editor's own window gets the messages that a person's keyboard and mouse would send it. Never SendInput: that types
// into whatever window of the desktop is in front.
void PostKey (HWND hWindow, const WindowKey_D& Key, bool bDown)
{
	LPARAM data = 1 | (static_cast<LPARAM>(::MapVirtualKeyW(Key.Virtual, MAPVK_VK_TO_VSC)) << 16);
	data |= Key.bExtended ? LPARAM(1) << 24 : 0;
	data |= bDown ? 0 : (LPARAM(1) << 30) | (LPARAM(1) << 31);
	::PostMessageW(hWindow, bDown ? WM_KEYDOWN : WM_KEYUP, Key.Virtual, data);
}

// Ctrl also in what this thread alone takes for the keyboard's state (GetKeyState), which a posted message leaves as it is:
// a letter would be typed otherwise, where it is to be a command.
void PostControl (HWND hWindow, bool bDown)
{
	BYTE keys[256] = {};
	if (::GetKeyboardState(keys))
	{
		keys[VK_CONTROL] = keys[VK_LCONTROL] = bDown ? 0x80 : 0;
		(void)::SetKeyboardState(keys);
	}
	PostKey(hWindow, kControl, bDown);
}

// Windows sees that its own cursor is not over the window and says at once that the mouse has left, but only once, until it
// is told to look again. So that is taken out, and the pointer stays where it was put.
void PointAt (HWND hWindow, ImVec2 Where, bool bButton)
{
	const ImVec2 origin = ImGui::GetMainViewport()->Pos;
	const LPARAM at = MAKELPARAM(static_cast<int>(Where.x - origin.x), static_cast<int>(Where.y - origin.y));
	::SendMessageW(hWindow, WM_MOUSEMOVE, bButton ? MK_LBUTTON : 0, at);
	MSG left;
	while (::PeekMessageW(&left, hWindow, WM_MOUSELEAVE, WM_MOUSELEAVE, PM_REMOVE))
	{}
}

[[nodiscard]] bool IsPointerAt (ImVec2 Where)
{
	const ImVec2 at = ImGui::GetIO().MousePos;
	return std::abs(at.x - Where.x) < 2.0f && std::abs(at.y - Where.y) < 2.0f;
}


// ---------------- Files ----------------

[[nodiscard]] bool IsAtOrBelow (FStringView Path, FStringView Folder)
{
	return Path == Folder || (Path.StartsWith(Folder) && Path.Len() > Folder.Len() && Path[Folder.Len()] == '/');
}

[[nodiscard]] SAssetId ParseId (FStringView Guid)
{
	return { assets::SGuid::Parse(Guid).value_or(assets::SGuid {}), 0u };
}


/**
 * The project's version control as it is, but for one thing: what the commands delete goes to the project's Local folder, not to
 * the Recycle Bin of whoever's PC the run is on. The asset writer calls it from its own thread; the rest is read once the
 * commands are over.
 */
class RunVcs_T final : public assets::IVcsProvider
{
public:
	RunVcs_T (assets::IVcsProvider& InReal, std::filesystem::path InTrash)
		: Real(InReal)
		, Trash(std::move(InTrash))
	{}

	virtual bool Detect (const FString& MountRoot) override { return Real.Detect(MountRoot); }
	virtual bool IsBusy () const override { return Real.IsBusy(); }
	virtual assets::SVcsResult CheckOut (std::span<const FString> Files) override { return Real.CheckOut(Files); }
	virtual assets::SVcsResult Add (std::span<const FString> Files) override { return Real.Add(Files); }
	virtual assets::SVcsResult Move (std::span<const assets::SVcsMove> Moves) override { return Real.Move(Moves); }

	virtual assets::SVcsResult Delete (std::span<const FString> Files) override
	{
		std::error_code ec;
		std::filesystem::create_directories(Trash, ec);
		for (const FString& file : Files)
		{
			const std::filesystem::path path = file.ToPath();
			const FString name = FString::Format("{}_{}", Deleted.load(), FString::FromPath(path.filename()));
			FString error;
			if (!platform::ReplaceFileAtomic(path, Trash / name.ToPath(), &error))
			{
				return { assets::EVcsError::Failed, std::move(error) };
			}
			++Deleted;
		}
		return {};
	}

	virtual assets::SVcsResult GetCommittedFacts (
		std::span<const FString> Files,
		std::vector<bool>& OutCommitted) override
	{
		return Real.GetCommittedFacts(Files, OutCommitted);
	}

	virtual assets::SVcsResult StatusOf (std::span<const FString> Files, std::vector<assets::SVcsStatus>& Out) override
	{
		return Real.StatusOf(Files, Out);
	}

	virtual assets::SVcsResult GetStaged (std::vector<FString>& OutFiles) override { return Real.GetStaged(OutFiles); }
	virtual bool IsRewritingTree () const override { return Real.IsRewritingTree(); }
	[[nodiscard]] virtual FStringView GetName () const override { return Real.GetName(); }

	[[nodiscard]] virtual FString GetRestoreCommand (const FString& File) const override
	{
		return Real.GetRestoreCommand(File);
	}

	[[nodiscard]] virtual FString GetAddCommand (const FString& File) const override
	{
		return Real.GetAddCommand(File);
	}

	[[nodiscard]] assets::IVcsProvider& GetReal () const noexcept { return Real; }
	[[nodiscard]] uint32 GetDeletedCount () const noexcept { return Deleted; }

private:
	assets::IVcsProvider& Real;
	std::filesystem::path Trash;
	std::atomic<uint32> Deleted = 0u;
};


// Files by name, each with its size and the time it was written.
using FileList_D = std::map<FString, std::pair<uint64, std::filesystem::file_time_type>>;

// Into Out every file below Folder, whose own name there is Name, but for those in the folders of it that Without names.
void AddFiles (
	const std::filesystem::path& Folder,
	FStringView Name,
	std::initializer_list<FStringView> Without,
	FileList_D& Out)
{
	std::error_code ec;
	for (std::filesystem::recursive_directory_iterator it(Folder, ec), end; !ec && it != end; it.increment(ec))
	{
		const FString path = FString::FromPath(it->path().lexically_relative(Folder), EPathStyle::Generic);
		if (it.depth() == 0 && std::ranges::find(Without, path.View()) != Without.end())
		{
			it.disable_recursion_pending();
		}
		else if (it->is_regular_file(ec))
		{
			Out[FString::Format("{}/{}", Name, path)] = { it->file_size(ec), it->last_write_time(ec) };
		}
	}
}

// What a run that writes nothing has to leave alone: the project but for what is built or kept for this PC only, what the
// editor remembers of it, and the engine's assets.
[[nodiscard]] FileList_D ListKeptFiles ()
{
	FileList_D files;
	AddFiles(paths::GetProjectDir(), "<project>", { "Binaries", "Intermediate", "Local", ".git", ".vs" }, files);
	AddFiles(paths::GetLocalDir() / "Editor", "<project>/Local/Editor", {}, files);
	AddFiles(paths::GetEngineContentDir(), "/Engine", { "Shaders" }, files);
	return files;
}

// Files by name, each with the hash of its bytes.
using ContentList_D = std::map<FString, hash::SContentHash>;

// The first few of them, and how many more there are.
[[nodiscard]] FString NameSome (std::span<const FString> Names)
{
	constexpr size_t named = 5u;
	FString text;
	for (const FString& name : Names.first(std::min(Names.size(), named)))
	{
		text.Append(text.IsEmpty() ? "" : ", ").Append(name);
	}
	return Names.size() > named ? text + FString::Format(" and {} more", Names.size() - named) : text;
}

// Which files are not in Now as they were in Before, and how. Empty: all are.
template <typename T>
[[nodiscard]] FString DescribeChanges (const std::map<FString, T>& Before, const std::map<FString, T>& Now)
{
	std::vector<FString> changes;
	for (const auto& [name, state] : Now)
	{
		const auto before = Before.find(name);
		if (before == Before.end() || before->second != state)
		{
			changes.push_back(name + (before == Before.end() ? " is new" : " was written"));
		}
	}
	for (const auto& [name, state] : Before)
	{
		if (!Now.contains(name))
		{
			changes.push_back(name + " is gone");
		}
	}
	return NameSome(changes);
}


// ---------------- The steps ----------------


/**
 * The Content Browser, the dialogs and the closing of the editor in a scripted run: what a person does with them, one step
 * after the other, each waiting for what it is about. Commands go the way that the panels send them (EditorDialogs_T::Open),
 * and a dialog gets its answer beforehand. Each part of it ends with one line of the log, "<part>: <what was found>", which
 * FRT.bat verify looks for.
 *
 * It lives as long as the steps do, which hold it.
 */
class BrowserSmoke_T : public std::enable_shared_from_this<BrowserSmoke_T>
{
public:
	BrowserSmoke_T (CEditorSmokeTest& InTest, CEditor& InEditor, CEngine& InEngine)
		: Test(InTest)
		, Editor(InEditor)
		, Engine(InEngine)
		, Registry(*InEngine.GetAssetRegistry())
		, Context(InEditor.MakeContext())
		, Commands(*Context.Commands)
	{}

	// What is only looked at: a run that writes nothing.
	void AddLooking ();
	// What changes files. bAll: every part of it; otherwise the parts whose files go another way without version control.
	void AddEditing (bool bAll);
	// The project has the assets that AddEditing works on.
	[[nodiscard]] bool HasAssets () const;

	// The folder that AddEditing makes and deletes is there already, with whatever somebody has put into it.
	[[nodiscard]] bool IsFolderTaken () const
	{
		return IsOnDisk(kRunFolder) || View().FindFolder(kRunFolder).has_value();
	}

	void Take (SmokeSequence_T& Sequence);

private:
	using Holds_T = std::function<bool()>;
	using Make_T = std::function<std::optional<SAssetCommand>()>;

	// ---- what is there ----
	[[nodiscard]] const assets::CRegistryView& View () const { return Registry.Live(); }
	[[nodiscard]] HWND GetWindow () const { return Engine.GetWindow()->GetHandle(); }
	[[nodiscard]] assets::CBuildService& GetBuilds () const { return *Engine.GetAssetStage()->GetBuildService(); }
	[[nodiscard]] const ui::AssetBrowser_T* GetBrowser () const { return Editor.GetContentBrowser().GetBrowser(); }
	// Empty: it is nowhere.
	[[nodiscard]] FString PathOf (const SAssetId& Asset) const;
	[[nodiscard]] SAssetId IdAt (FStringView MountPath) const;
	[[nodiscard]] std::filesystem::path FileOf (FStringView MountPath) const;
	[[nodiscard]] bool IsOnDisk (FStringView MountPath) const;
	[[nodiscard]] std::vector<uint8> ReadFile (FStringView MountPath) const;
	// Every file of the project's content as it is now.
	[[nodiscard]] ContentList_D ReadContent () const;
	// Of the assets below Folder, their paths behind it.
	[[nodiscard]] std::map<SAssetId, FString> ListAssets (FStringView Folder) const;
	// The browser drew the asset or the folder in the last frame.
	[[nodiscard]] bool IsDrawn (const SelectionEntry_D& Entry) const;
	[[nodiscard]] bool IsDrawn (const SAssetId& Asset) const { return IsDrawn(SelectionEntry_D { Asset, {} }); }
	[[nodiscard]] const graphics::SRenderModel* FindModel (const SAssetId& Model) const;
	// The model is on the screen as its files are now, and nothing is on its way any more.
	[[nodiscard]] bool IsModelDrawn (const SAssetId& Model) const;
	// Between what the problems panel lists and what `validate` finds now. Empty: they are the same.
	[[nodiscard]] FString CompareProblems () const;
	// Which of the model's slots shows Material; ~0u: none.
	[[nodiscard]] uint32 FindSlot (const SAssetId& Model, const SAssetId& Material) const;
	// Nothing is asked, planned, written or read any more.
	[[nodiscard]] bool IsQuiet () const;
	// The inspector is open, and shows the fields of the asset at Path.
	[[nodiscard]] bool IsInspected (FStringView Path) const;
	// All that a step may wait for, for the line of one that was not done in time.
	[[nodiscard]] FString DescribeState () const;

	// ---- steps ----
	void Do (
		FString Name,
		std::function<void()> Start,
		Holds_T Holds = {},
		std::function<void()> Finish = {},
		double Seconds = 30.0);
	// A command from a panel, until it is over and Holds. Answer: of the dialog that it has to ask; without one it may not ask.
	void Give (
		FString Name,
		Make_T Make,
		Holds_T Holds,
		std::optional<DialogAnswer_D> Answer = {},
		double Seconds = 30.0);
	// The same for a command that Undo takes back.
	void GiveForUndo (FString Name, Make_T Make, Holds_T Holds, std::optional<DialogAnswer_D> Answer = {});
	// The last command that is not taken back yet, until it is and Holds: every file of the project has the bytes then that it
	// had before the command.
	void Undo (FString Name, Holds_T Holds);
	// The browser goes to Folder, and draws what is there that Text finds.
	void GoTo (FString Name, FString Folder, FString Text, Holds_T Holds);
	void Press (FString Name, const WindowKey_D& Key, bool bControl, Holds_T Holds, std::function<void()> Finish = {});
	void Type (FString Name, FString Text, Holds_T Holds);
	void MoveTo (FString Name, std::function<std::optional<ImVec2>()> Where, Holds_T Holds = {});
	void Button (FString Name, bool bDown, Holds_T Holds = {}, std::function<void()> Finish = {});
	void Shoot (FStringLiteral Picture);
	// A picker of the run's own, drawn in every frame until it is closed, over the assets of Type.
	void OpenPicker (FString Name, reflect::TypeId Type, Holds_T Holds = {});
	void ClosePicker ();
	void DrawPicker ();
	// The inspector has the material open, with an edit that is not saved.
	void OpenAndEdit (FStringLiteral Part, std::function<SAssetId()> Asset);
	// Where a tile is taken hold of, or a folder's that something is dropped on.
	[[nodiscard]] std::function<std::optional<ImVec2>()> At (
		std::function<SelectionEntry_D()> Entry,
		float Right = 0.0f) const;

	// ---- the line of a part ----
	// What does not hold stands in the part's line in place of its facts.
	void Want (bool bHolds, FStringView What);
	// The project's content is what it was when it was last read into Before, which lets go of it. But: a file that may differ.
	void WantContentBefore (FStringView What, FStringView But = {});
	// The part ends with the last step.
	void Report (FStringLiteral Part, std::function<FString()> Facts);

	// ---- in every frame of a step ----
	// Drawn is what the editor writes in the frame that begins, its dialogs included, and also what has no room on the screen:
	// while ImGui copies words it leaves nothing out.
	void ReadFrame ();

	// ---- the parts ----
	void AddCreate ();
	void AddImport ();
	void AddRename ();
	void AddMove ();
	void AddReplace ();
	void AddDuplicate ();
	void AddProblems ();
	void AddKeys ();
	void AddDrag ();
	void AddKeysBesideDialogs ();
	void AddClosingRefused ();
	void AddClosingDiscards ();

	CEditorSmokeTest& Test;
	CEditor& Editor;
	CEngine& Engine;
	assets::CAssetRegistry& Registry;
	EditorContext_H Context;   // without what is of one frame alone
	assets::AssetCommands_T& Commands;
	std::vector<SmokeStep_D> Steps;
	FString Wrong;     // what did not hold since the last part ended
	FString Missing;   // what the step that runs still waits for, where the rest of DescribeState does not say it

	// ---- of the step that runs ----
	uint64 TicketBefore = 0u;
	uint64 Ticket = 0u;   // of the command that was given
	uint32 Stage = 0u;
	bool bButton = false;   // the mouse button is down

	// ---- what a part hands from one step to the next ----
	SAssetId Made;
	SAssetId Other;
	FString From;
	FString To;
	FString Written;   // into a file, by somebody else
	FString Drawn;
	uint64 PlanTicket = 0u;
	uint32 Slot = ~0u;
	uint64 Translated = 0u;
	std::map<SAssetId, FString> Listed;
	std::map<FString, std::vector<uint8>> Bytes;   // of files, by their mount path
	std::vector<ContentList_D> Before;             // of all that is to be put back, what was done last at the end
	std::vector<FString> Facts;
	FileList_D Files;
	std::unique_ptr<ui::AssetPicker_T> Picker;
	std::optional<ui::PickedAsset_D> Picked;
	RunVcs_T* Vcs = nullptr;
};


FString BrowserSmoke_T::PathOf (const SAssetId& Asset) const
{
	SAssetData data;
	const std::optional<SRecordId> record = Asset.IsValid() ? View().Find(Asset) : std::nullopt;
	return record && View().GetRecord(*record, data) ? data.MountPath : FString();
}

SAssetId BrowserSmoke_T::IdAt (FStringView MountPath) const
{
	SAssetData data;
	const std::optional<SRecordId> record = View().FindByPath(MountPath);
	return record && View().GetRecord(*record, data) ? data.Id : SAssetId {};
}

std::filesystem::path BrowserSmoke_T::FileOf (FStringView MountPath) const
{
	return Registry.GetMounts().FromMountPath(MountPath).value_or(std::filesystem::path());
}

bool BrowserSmoke_T::IsOnDisk (FStringView MountPath) const
{
	const std::filesystem::path file = FileOf(MountPath);
	return !file.empty() && platform::Stat(file).has_value();
}

std::vector<uint8> BrowserSmoke_T::ReadFile (FStringView MountPath) const
{
	return platform::ReadFileBytesUncached(FileOf(MountPath)).value_or(std::vector<uint8>());
}

ContentList_D BrowserSmoke_T::ReadContent () const
{
	ContentList_D content;
	const std::filesystem::path folder = FileOf("/Project");
	std::error_code ec;
	for (std::filesystem::recursive_directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
	{
		if (it->is_regular_file(ec))
		{
			const FString path = assets::MakeChildMountPath(
				"/Project", FString::FromPath(it->path().lexically_relative(folder), EPathStyle::Generic));
			content[path] = hash::HashContent(ReadFile(path));
		}
	}
	return content;
}

std::map<SAssetId, FString> BrowserSmoke_T::ListAssets (FStringView Folder) const
{
	std::map<SAssetId, FString> assets;
	View().ForEachRecord([&] (SRecordId Record)
	{
		SAssetData data;
		if (View().GetRecord(Record, data) && IsAtOrBelow(data.MountPath, Folder))
		{
			assets[data.Id] = FString(data.MountPath.View().RightChop(Folder.Len()));
		}
	});
	return assets;
}

bool BrowserSmoke_T::IsDrawn (const SelectionEntry_D& Entry) const
{
	const ui::AssetBrowser_T* const browser = GetBrowser();
	return browser != nullptr && browser->GetPane().FindItem(Entry).has_value();
}

const graphics::SRenderModel* BrowserSmoke_T::FindModel (const SAssetId& Model) const
{
	return static_cast<const graphics::SRenderModel*>(
		assets::detail::GetPayload(assets::detail::FindResident(assets::MakeAssetId64(Model))));
}

bool BrowserSmoke_T::IsModelDrawn (const SAssetId& Model) const
{
	const graphics::SRenderModel* const model = FindModel(Model);
	if (model == nullptr || !model->Mesh.Handle.IsValid())
	{
		return false;
	}
	graphics::CGpuScene& scene = Engine.GetRenderer()->GetScene();
	const assets::SGeometryPoolSlotState mesh = scene.GetGeometry().GetSlotState(model->Mesh.Handle);
	const graphics::SGeometryBuffers* const buffers = scene.GetGeometry().GetBuffers(model->Mesh.Handle);
	if (buffers == nullptr || !mesh.bPublished
		|| mesh.PublishedContentVersion != assets::detail::GetContentVersion(model->Mesh.Handle))
	{
		return false;
	}
	// In memory is not in the picture: an object of the world has to show it.
	const nvrhi::IBuffer* const vertices =
		buffers->Gpu.Buffers[static_cast<uint32>(graphics::EGeometryStream::Vertices)];
	return vertices != nullptr
		&& std::ranges::find(scene.GetDraws(), vertices, &graphics::SSceneDraw::VertexBuffer) != scene.GetDraws().end()
		&& scene.IsStreamingIdle() && Engine.GetAssets().GetStreamableManager().IsIdle() && GetBuilds().IsIdle();
}

uint32 BrowserSmoke_T::FindSlot (const SAssetId& Model, const SAssetId& Material) const
{
	const graphics::SRenderModel* const model = FindModel(Model);
	const assets::HAsset wanted = assets::detail::FindResident(assets::MakeAssetId64(Material));
	uint32 slot = 0u;
	if (model != nullptr && wanted.IsValid())
	{
		for (const assets::TAssetHandle<graphics::SMaterial>& material : model->Materials)
		{
			if (material.Handle == wanted)
			{
				return slot;
			}
			++slot;
		}
	}
	return ~0u;
}

FString BrowserSmoke_T::CompareProblems () const
{
	const CAssetProblemsPanel& panel = Editor.GetProblemsPanel();
	const FString who = FString::Format("the problems panel{}", panel.bOpen ? "" : ", which is closed,");
	if (panel.GetShownRevision() == CAssetProblemsPanel::NeverRan)
	{
		return who + " has no list yet";
	}
	if (panel.IsRefreshing() || panel.GetShownRevision() != View().GetRevision())
	{
		return FString::Format(
			"{} lists the registry's revision {}, not {}{}", who, panel.GetShownRevision(), View().GetRevision(),
			panel.IsRefreshing() ? ", and makes a new list" : "");
	}
	std::vector<SDiagnostic> found;
	assets::RunValidation(View(), assets::MakeProblemListOptions(Registry, Context.CodeUses, Context.VcsStatus), found);
	const std::vector<assets::SProblemEntry>& entries = panel.GetEntries();
	if (std::ranges::equal(entries, found, {}, &assets::SProblemEntry::Problem))
	{
		return {};
	}
	const auto name = [] (FStringView Who, const SDiagnostic& Problem)
	{
		return FString::Format(
			"{} has {} of {} ({})", Who, FormatDiagnosticCode(Problem.Code), Problem.Subject, Problem.Message);
	};
	std::vector<FString> differ;
	for (const SDiagnostic& problem : found)
	{
		if (std::ranges::find(entries, problem, &assets::SProblemEntry::Problem) == entries.end())
		{
			differ.push_back(name("only validate", problem));
		}
	}
	for (const assets::SProblemEntry& entry : entries)
	{
		if (std::ranges::find(found, entry.Problem) == found.end())
		{
			differ.push_back(name("only the panel", entry.Problem));
		}
	}
	return FString::Format(
		"{} lists {} problems, and validate {}: {}", who, entries.size(), found.size(),
		differ.empty() ? FString("the same ones in another order, or one of them twice") : NameSome(differ));
}

bool BrowserSmoke_T::IsQuiet () const
{
	const assets::CAssetRepairs* const repairs = Registry.GetRepairs();
	return !Context.Dialogs.IsOpen() && !Context.Dialogs.IsWorking() && Commands.CountCommands() == 0u
		&& !Context.Documents.HasPending() && (repairs == nullptr || !repairs->IsWorking()) && Registry.IsIdle()
		&& Registry.AreRecordsSettled();
}

bool BrowserSmoke_T::IsInspected (FStringView Path) const
{
	CInspectorPanel& inspector = Editor.GetInspector();
	return inspector.bOpen && inspector.GetAccess() != nullptr && inspector.GetTarget().Id == IdAt(Path);
}

FString BrowserSmoke_T::DescribeState () const
{
	const auto name = [this] (const SelectionEntry_D& Entry)
	{
		const FString path = PathOf(Entry.Asset);
		return !path.IsEmpty() ? path : !Entry.Path.IsEmpty() ? Entry.Path : FString("nothing");
	};
	const assets::CAssetRepairs* const repairs = Registry.GetRepairs();
	FString text = FString::Format(
		"{} command(s) under way, the last says '{}'", Commands.CountCommands(), Commands.GetStatus().Text);
	text.Append(Context.Dialogs.IsOpen() || Context.Dialogs.IsWorking() ? "; a dialog is open" : "")
		.Append(Context.Dialogs.HasAnswer() ? "; an answer to a dialog was not taken" : "")
		.Append(Context.Documents.HasPending() ? "; a document has something to do" : "")
		.Append(repairs != nullptr && repairs->IsWorking() ? "; the project's writer works" : "")
		.Append(!Registry.IsIdle() || !Registry.AreRecordsSettled() ? "; the registry works" : "")
		.Append(!GetBuilds().IsIdle() ? "; something is being built" : "")
		.Append(!Engine.GetRenderer()->GetScene().IsStreamingIdle() ? "; something is being loaded" : "")
		.Append(Engine.GetRenderer()->HasPendingCaptures() ? "; a picture is being written" : "");

	const ImGuiIO& io = ImGui::GetIO();
	text += ImGui::IsMousePosValid()
		? FString::Format("; the mouse is at {:.0f} {:.0f}", io.MousePos.x, io.MousePos.y)
		: FString("; the mouse is nowhere");
	text += FString::Format(
		"{}{}, the keyboard is in {}", ImGui::IsMouseDown(ImGuiMouseButton_Left) ? ", its button down" : "",
		ImGui::GetDragDropPayload() != nullptr ? ", with something dragged" : "",
		io.WantTextInput ? "a text field"
			: Editor.GetContentBrowser().HasFocus() ? "the browser"
			: "neither the browser nor a text field");
	if (const ui::AssetBrowser_T* const browser = GetBrowser())
	{
		const ui::AssetPane_T& pane = browser->GetPane();
		text += FString::Format(
			"; the browser shows {} folder(s) and {} asset(s) of {} for '{}'", pane.GetFolderCount(),
			pane.GetAssetCount(), pane.GetShownSearch().Folder, pane.GetShownSearch().Text);
		text.Append(pane.GetError().IsEmpty() ? "" : ", with the error ").Append(pane.GetError());
	}
	const std::vector<SelectionEntry_D>& selected = Context.Selection.GetEntries();
	text += FString::Format(
		"; {} selected, first {}; the inspector shows {}", selected.size(),
		selected.empty() ? FString("nothing") : name(selected.front()),
		name({ Editor.GetInspector().GetTarget().Id, {} }));
	if (Picker != nullptr)
	{
		text += FString::Format("; the picker marks {}", name({ Picker->GetMarked(), {} }));
	}

	text += FString::Format("; the registry has in {}:", kRunFolder);
	for (const auto& [asset, path] : ListAssets(kRunFolder))
	{
		text.Append(" ").Append(path);
	}
	text += "; on the disk are there:";
	const std::filesystem::path folder = FileOf(kRunFolder);
	std::error_code ec;
	for (std::filesystem::recursive_directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
	{
		text.Append(" /").Append(FString::FromPath(it->path().lexically_relative(folder), EPathStyle::Generic));
	}
	text.Append(Missing.IsEmpty() ? "" : "; still missing: ").Append(Missing);
	return text.Append(Wrong.IsEmpty() ? "" : "; before that: ").Append(Wrong);
}


// ---------------- Steps ----------------

void BrowserSmoke_T::Do (
	FString Name,
	std::function<void()> Start,
	Holds_T Holds,
	std::function<void()> Finish,
	double Seconds)
{
	Steps.push_back({ std::move(Name), std::move(Start), std::move(Holds), std::move(Finish), Seconds });
}

void BrowserSmoke_T::Give (
	FString Name,
	Make_T Make,
	Holds_T Holds,
	std::optional<DialogAnswer_D> Answer,
	double Seconds)
{
	const auto start = [this, make = std::move(Make), Answer, Name]
	{
		TicketBefore = Commands.GetStatus().Ticket;
		Ticket = 0u;
		std::optional<SAssetCommand> command = make();
		Want(command.has_value(), FString::Format("{}: there is no such command", Name));
		if (command)
		{
			if (Answer)
			{
				Context.Dialogs.Answer(*Answer);
			}
			Context.Dialogs.Open(std::move(*command));
		}
	};
	const auto isOver = [this, holds = std::move(Holds)]
	{
		if (const uint64 ticket = Commands.GetStatus().Ticket; ticket != TicketBefore && ticket != 0u)
		{
			Ticket = ticket;
		}
		if (!IsQuiet())
		{
			return false;
		}
		const bool bApplied = Ticket != 0u && Commands.GetOutcome(Ticket).State == AssetCommandState_E::Applied;
		return !bApplied || !holds || holds();
	};
	const auto finish = [this, Name]
	{
		const assets::AssetCommandOutcome_D outcome = Commands.GetOutcome(Ticket);
		FString why = Ticket == 0u
			? FString("nothing was given: its dialog was cancelled, or it could not be planned")
			: outcome.Text;
		for (const SDiagnostic& problem : outcome.Problems)
		{
			why += "; " + problem.Message;
		}
		Want(Ticket != 0u && outcome.State == AssetCommandState_E::Applied, FString::Format("{}: {}", Name, why));
		if (Context.Dialogs.HasAnswer())
		{
			Want(false, FString::Format("{}: nothing was asked", Name));
			Context.Dialogs.ShutDown();   // or the next dialog takes the answer
		}
	};
	Do(Name, start, isOver, finish, Seconds);
}

void BrowserSmoke_T::GiveForUndo (FString Name, Make_T Make, Holds_T Holds, std::optional<DialogAnswer_D> Answer)
{
	const auto make = [this, make = std::move(Make)]
	{
		Before.push_back(ReadContent());
		return make();
	};
	Give(std::move(Name), make, std::move(Holds), std::move(Answer));
}

void BrowserSmoke_T::Undo (FString Name, Holds_T Holds)
{
	const auto start = [this] { Ticket = Commands.Undo(); };
	const auto isOver = [this, holds = std::move(Holds)]
	{
		return IsQuiet() && (Commands.GetOutcome(Ticket).State != AssetCommandState_E::Applied || holds());
	};
	const auto finish = [this, Name]
	{
		const assets::AssetCommandOutcome_D outcome = Commands.GetOutcome(Ticket);
		Want(
			Ticket != 0u && outcome.State == AssetCommandState_E::Applied,
			FString::Format("{}: {}", Name, Ticket == 0u ? FString("there is nothing to undo") : outcome.Text));
		WantContentBefore(Name);
	};
	Do(Name, start, isOver, finish);
}

void BrowserSmoke_T::GoTo (FString Name, FString Folder, FString Text, Holds_T Holds)
{
	const auto isThere = [this, Folder, Text, holds = std::move(Holds)]
	{
		const ui::AssetBrowser_T* const browser = GetBrowser();
		return browser != nullptr && browser->GetPane().GetShownSearch() == browser->GetSearch()
			&& browser->GetSearch().Folder == Folder && browser->GetSearch().Text == Text
			&& browser->GetPane().GetError().IsEmpty() && (!holds || holds());
	};
	Do(std::move(Name), [this, Folder, Text] { Editor.GetContentBrowser().GoTo(Folder, Text); }, isThere);
}

void BrowserSmoke_T::Press (
	FString Name,
	const WindowKey_D& Key,
	bool bControl,
	Holds_T Holds,
	std::function<void()> Finish)
{
	// Held until the engine has seen it: a key that goes down and up between two frames was never pressed.
	const auto start = [this, Key, bControl]
	{
		Stage = 0u;
		if (bControl)
		{
			PostControl(GetWindow(), true);
		}
		else
		{
			PostKey(GetWindow(), Key, true);
			Stage = 1u;
		}
	};
	const auto isOver = [this, Key, bControl, holds = std::move(Holds)]
	{
		const input::CInputSystem& input = Engine.GetInput();
		if (Stage == 0u && input.IsKeyDown(kControl.Code))
		{
			PostKey(GetWindow(), Key, true);
			Stage = 1u;
		}
		else if (Stage == 1u && input.IsKeyDown(Key.Code))
		{
			PostKey(GetWindow(), Key, false);
			if (bControl)
			{
				PostControl(GetWindow(), false);
			}
			Stage = 2u;
		}
		else if (Stage == 2u && !input.IsKeyDown(Key.Code) && !input.IsKeyDown(kControl.Code))
		{
			Stage = 3u;
		}
		return Stage == 3u && (!holds || holds());
	};
	Do(std::move(Name), start, isOver, std::move(Finish));
}

void BrowserSmoke_T::Type (FString Name, FString Text, Holds_T Holds)
{
	const auto start = [this, Text]
	{
		for (const char letter : Text)
		{
			::PostMessageW(GetWindow(), WM_CHAR, static_cast<WPARAM>(letter), 1);
		}
	};
	Do(std::move(Name), start, std::move(Holds));
}

void BrowserSmoke_T::MoveTo (FString Name, std::function<std::optional<ImVec2>()> Where, Holds_T Holds)
{
	const auto move = [this, where = std::move(Where)]
	{
		const std::optional<ImVec2> at = where();
		if (at && !IsPointerAt(*at))
		{
			PointAt(GetWindow(), *at, bButton);
			return false;
		}
		return at.has_value();
	};
	Do(std::move(Name), [move] { (void)move(); },
		[move, holds = std::move(Holds)] { return move() && (!holds || holds()); });
}

void BrowserSmoke_T::Button (FString Name, bool bDown, Holds_T Holds, std::function<void()> Finish)
{
	const auto start = [this, bDown]
	{
		const ImVec2 at = ImGui::GetIO().MousePos;
		const ImVec2 origin = ImGui::GetMainViewport()->Pos;
		bButton = bDown;
		::PostMessageW(
			GetWindow(), bDown ? WM_LBUTTONDOWN : WM_LBUTTONUP, bDown ? MK_LBUTTON : 0,
			MAKELPARAM(static_cast<int>(at.x - origin.x), static_cast<int>(at.y - origin.y)));
	};
	const auto isOver = [bDown, holds = std::move(Holds)]
	{
		return ImGui::IsMouseDown(ImGuiMouseButton_Left) == bDown && (!holds || holds());
	};
	Do(std::move(Name), start, isOver, std::move(Finish));
}

void BrowserSmoke_T::Shoot (FStringLiteral Picture)
{
	Do(FString::Format("{}", Picture), [this, Picture] { Test.Capture(Engine, Picture); },
		[this] { return !Engine.GetRenderer()->HasPendingCaptures(); });
}

std::function<std::optional<ImVec2>()> BrowserSmoke_T::At (std::function<SelectionEntry_D()> Entry, float Right) const
{
	return [this, entry = std::move(Entry), Right] () -> std::optional<ImVec2>
	{
		const ui::AssetBrowser_T* const browser = GetBrowser();
		const std::optional<ImVec4> rect = browser != nullptr ? browser->GetPane().FindItem(entry()) : std::nullopt;
		return rect
			? std::optional(ImVec2((rect->x + rect->z) * 0.5f + Right, rect->y + (rect->w - rect->y) * 0.3f))
			: std::nullopt;
	};
}

void BrowserSmoke_T::Want (bool bHolds, FStringView What)
{
	if (!bHolds)
	{
		Wrong.Append(Wrong.IsEmpty() ? "" : "; ").Append(What);
	}
}

void BrowserSmoke_T::WantContentBefore (FStringView What, FStringView But)
{
	ContentList_D now = ReadContent();
	const ContentList_D& before = Before.back();
	const auto mayDiffer = before.find(FString(But));
	if (mayDiffer != before.end() && now.contains(mayDiffer->first))
	{
		now[mayDiffer->first] = mayDiffer->second;
	}
	const FString changes = DescribeChanges(before, now);
	Want(changes.IsEmpty(), FString::Format("{}: the project's files are not as they were: {}", What, changes));
	Before.pop_back();
}

void BrowserSmoke_T::Report (FStringLiteral Part, std::function<FString()> Line)
{
	Steps.back().Finish = [this, Part, before = std::move(Steps.back().Finish), line = std::move(Line)]
	{
		if (before)
		{
			before();
		}
		// First, since it may find something wrong yet.
		const FString facts = line();
		Test.Check(Wrong.IsEmpty(), FString::Format("{}: {}", Part, Wrong.IsEmpty() ? facts : Wrong));
		Wrong = FString();
	};
}

void BrowserSmoke_T::Take (SmokeSequence_T& Sequence)
{
	for (SmokeStep_D& step : Steps)
	{
		// Its first function holds what all of them work with. One of the two runs in every frame.
		step.Start = [self = shared_from_this(), start = std::move(step.Start)]
		{
			self->DrawPicker();
			if (start)
			{
				start();
			}
		};
		step.IsDone = [this, isDone = std::move(step.IsDone)]
		{
			DrawPicker();
			return !isDone || isDone();
		};
		step.Describe = [this] { return DescribeState(); };
		Sequence.Add(std::move(step));
	}
	Steps.clear();
}

void BrowserSmoke_T::DrawPicker ()
{
	if (Picker == nullptr || !Picker->IsOpen())
	{
		return;
	}
	const EditorContext_H context = Editor.MakeContext();
	ui::AssetPickerHost_H host;
	host.View = context.View.get();
	host.State = &context.State;
	host.FindPicture = [&panels = context.Panels] (const SAssetId& Asset) { return panels.Thumbnails.Find(Asset); };
	host.VcsStatus = context.VcsStatus;
	if (std::optional<ui::PickedAsset_D> picked = Picker->Draw(host))
	{
		Picked = std::move(picked);
	}
}

void BrowserSmoke_T::OpenPicker (FString Name, reflect::TypeId Type, Holds_T Holds)
{
	const auto open = [this, Type]
	{
		ui::AssetPickerSetup_D setup;
		setup.Request.Target = Type;
		setup.bCentered = true;
		Picked.reset();
		Picker = std::make_unique<ui::AssetPicker_T>();
		Picker->Open(std::move(setup));
	};
	Do(std::move(Name), open,
		[this, holds = std::move(Holds)] { return Picker->GetMarked().IsValid() && (!holds || holds()); });
}

void BrowserSmoke_T::ClosePicker ()
{
	Do("browser: the picker is closed", [this] { Picker.reset(); });
}


// ---------------- Looking ----------------

void BrowserSmoke_T::AddLooking ()
{
	const auto pane = [this] () -> const ui::AssetPane_T& { return GetBrowser()->GetPane(); };
	const auto isFirstDrawn = [this, pane] { return pane().GetCount() != 0u && IsDrawn(pane().GetEntry(0u)); };
	Do("browser look: the files are listed", [this] { Files = ListKeptFiles(); });
	GoTo("browser look: the project's folder is drawn", "/Project", "", isFirstDrawn);
	Do("browser look: its picture", [this, pane]
	{
		Facts.push_back(FString::Format("{} folder(s)", pane().GetFolderCount()));
		Test.Capture(Engine, "BrowserFolder.png");
	}, [this] { return !Engine.GetRenderer()->HasPendingCaptures(); });
	GoTo("browser look: its materials are drawn", "/Project", "type:frt.Material", isFirstDrawn);
	OpenPicker("browser look: the picker of any asset is drawn", reflect::InvalidTypeId);
	Do("browser look: a material is noted", [this, pane]
	{
		Facts.push_back(FString::Format("{} material(s)", pane().GetAssetCount()));
		// The first that is not open already: what is picked is to be opened.
		for (uint32 i = 0u; i < pane().GetCount() && !Made.IsValid(); ++i)
		{
			const SAssetId& asset = pane().GetEntry(i).Asset;
			Made = asset != Editor.GetInspector().GetTarget().Id ? asset : SAssetId {};
		}
		Want(Made.IsValid(), "there is no material that is not open already");
	});
	Shoot("BrowserPicker.png");
	OpenPicker(
		"browser look: the picker of a material is drawn", reflect::core_types::Get().Material,
		[this] { return View().IsOfType(*View().Find(Picker->GetMarked()), kMaterialType); });
	ClosePicker();
	// The one behind Ctrl+T, which nobody types in here.
	Do("browser look: the asset that is picked is open", [this]
	{
		Context.Dialogs.Answer({ .Button = "Open", .Picked = Made });
		Editor.Execute(EEditorCommand::OpenAsset);
	}, [this] { return !Context.Dialogs.IsOpen() && Editor.GetInspector().GetTarget().Id == Made && IsQuiet(); });
	Report("browser look", [this]
	{
		const FileList_D filesNow = ListKeptFiles();
		const FString changes = DescribeChanges(Files, filesNow);
		Want(!Registry.IsWriter(), "the run may write the project's files");
		Want(changes.IsEmpty(), FString::Format("the files are not as they were: {}", changes));
		return FString::Format(
			"{} and {} of /Project are drawn, two pickers are drawn, {} was picked and is open; none of the {} files of the "
			"project and the engine's content changed",
			Facts[0], Facts[1], PathOf(Made), filesNow.size());
	});
}


// ---------------- Editing ----------------

bool BrowserSmoke_T::HasAssets () const
{
	for (const FStringLiteral guid : { kSponzaGuid, kSponzaTextureGuid, kDuckGuid, kDuckMaterialGuid })
	{
		if (PathOf(ParseId(guid)).IsEmpty())
		{
			return false;
		}
	}
	return true;
}

void BrowserSmoke_T::AddEditing (bool bAll)
{
	Do("browser: what is deleted is kept from the Recycle Bin", [this]
	{
		Before.push_back(ReadContent());
		assets::CAssetRepairs& repairs = *Registry.GetRepairs();
		assets::IVcsProvider* const real = repairs.GetProvider(assets::ProjectMountId);
		Want(real != nullptr, "the project has no provider");
		if (real != nullptr)
		{
			// Never freed: after a step that failed the writer has it until the editor is gone, which is after this test.
			Vcs = new RunVcs_T(*real, paths::GetLocalDir() / "SmokeTest" / "Trash");
			repairs.SetProvider(assets::ProjectMountId, Vcs);
		}
	}, [this]
	{
		return IsQuiet() && Registry.GetRepairs()->AreProvidersSettled() && IsModelDrawn(ParseId(kSponzaGuid))
			&& IsModelDrawn(ParseId(kDuckGuid));
	}, {}, kBuildSeconds);
	Give("browser: a folder for the run", []
	{
		SAssetCommand command;
		command.Kind = AssetCommandKind_E::NewFolder;
		command.Items.emplace_back().To = FString(kRunFolder);
		return command;
	}, [this] { return View().FindFolder(kRunFolder).has_value(); });
	GoTo("browser: it is shown", FString(kRunFolder), "", {});
	if (bAll)
	{
		AddCreate();
		AddImport();
	}
	AddRename();
	AddMove();
	AddReplace();
	AddDuplicate();
	if (bAll)
	{
		AddProblems();
		AddKeys();
		AddDrag();
		AddKeysBesideDialogs();
		AddClosingRefused();
	}
	Give("browser clean-up: the run's folder is deleted", []
	{
		SAssetCommand command;
		command.Kind = AssetCommandKind_E::Delete;
		command.Items.emplace_back().From = FString(kRunFolder);
		return command;
	}, [this] { return !View().FindFolder(kRunFolder) && !IsOnDisk(kRunFolder); },
		DialogAnswer_D { .Button = "Delete" });
	Report("browser clean-up", [this]
	{
		const FString meta = PathOf(ParseId(kDuckMaterialGuid)) + ".meta";
		WantContentBefore("after all of it", meta);
		Registry.GetRepairs()->SetProvider(assets::ProjectMountId, &Vcs->GetReal());
		return FString::Format(
			"{} is gone, every other file is as it was before the first step but {}, and the {} files that its commands "
			"deleted are in the project's Local folder",
			kRunFolder, meta, Vcs->GetDeletedCount());
	});
	if (bAll)
	{
		AddClosingDiscards();
	}
}

void BrowserSmoke_T::AddCreate ()
{
	constexpr FStringLiteral made = "/Project/SmokeBrowser/M_Made.frt";
	constexpr FStringLiteral renamed = "/Project/SmokeBrowser/M_Renamed.frt";
	GiveForUndo(
		"browser create: a material", [made] { return assets::MakeCreateCommand(made, kMaterialType); }, [this, made]
	{
		Made = IdAt(made);
		return Made.IsValid() && IsOnDisk(made) && IsDrawn(Made);
	});
	GiveForUndo(
		"browser create: it is renamed",
		[this] { return assets::MakeRenameCommand(View(), { Made, {} }, "M_Renamed.frt"); }, [this, made, renamed]
	{
		return PathOf(Made) == renamed && IsOnDisk(renamed) && !IsOnDisk(made) && IsDrawn(Made);
	});
	Undo("browser create: undone, it has its old name", [this, made, renamed]
	{
		return PathOf(Made) == made && IsOnDisk(made) && !IsOnDisk(renamed) && IsDrawn(Made);
	});
	GiveForUndo("browser create: it is deleted", [this]
	{
		SAssetCommand command;
		command.Kind = AssetCommandKind_E::Delete;
		command.Items.emplace_back().Asset = Made;
		return command;
	}, [this, made]
	{
		return PathOf(Made).IsEmpty() && !IsOnDisk(made) && !IsOnDisk(FString::Format("{}.meta", made))
			&& !IsDrawn(Made);
	}, DialogAnswer_D { .Button = "Delete" });
	Undo(
		"browser create: undone, it is there again",
		[this, made] { return PathOf(Made) == made && IsOnDisk(made) && IsDrawn(Made); });
	Undo("browser create: undone again, it is not there", [this, made]
	{
		return PathOf(Made).IsEmpty() && !IsOnDisk(made) && !IsDrawn(Made) && ListAssets(kRunFolder).empty();
	});
	Report("browser create", [made, renamed]
	{
		return FString::Format(
			"{} was made, renamed to {} with its GUID kept, deleted, and is gone after three undos, each of which put every "
			"file back",
			made, assets::GetMountPathLeaf(renamed));
	});
}

void BrowserSmoke_T::AddImport ()
{
	constexpr FStringLiteral taken = "/Project/SmokeBrowser/T_Taken.png";
	constexpr FStringLiteral beside = "/Project/SmokeBrowser/T_Taken_1.png";
	constexpr FStringLiteral fresh = "/Project/SmokeBrowser/T_Fresh.png";
	const std::filesystem::path outside = Test.GetOutputDir() / "Import";
	const std::filesystem::path red = outside / "First" / "T_Taken.png";
	const std::filesystem::path blue = outside / "Second" / "T_Taken.png";
	const std::filesystem::path other = outside / "Second" / "T_Fresh.png";
	GiveForUndo("browser import: a texture", [this, red, blue, other]
	{
		Want(
			platform::WriteFileBytes(red, kRedPng) && platform::WriteFileBytes(blue, kBluePng)
				&& platform::WriteFileBytes(other, kBluePng),
			"the files to import could not be written");
		return assets::MakeImportCommand(std::span(&red, 1u), kRunFolder);
	}, [this, taken] { return IsDrawn(IdAt(taken)); });
	DialogAnswer_D answer;
	answer.Button = "Import";
	answer.Lines.push_back(
		{ .Subject = FString::FromPath(blue, EPathStyle::Generic), .Proposed = "Keep both, as T_Taken_1.png" });
	GiveForUndo("browser import: two more, one with a name that is taken", [blue, other]
	{
		const std::filesystem::path files[] = { blue, other };
		return assets::MakeImportCommand(files, kRunFolder);
	}, [this, beside, fresh] { return IsDrawn(IdAt(beside)) && IsDrawn(IdAt(fresh)); }, answer);
	Do("browser import: what is there now", [this, taken, beside, fresh]
	{
		const auto has = [this] (FStringView Path, std::span<const uint8> Content)
		{
			Want(
				std::ranges::equal(ReadFile(Path), Content) && IsOnDisk(FString::Format("{}.meta", Path)),
				FString::Format("{} has not the bytes that were imported, or no meta", Path));
		};
		has(taken, kRedPng);
		has(beside, kBluePng);
		has(fresh, kBluePng);
	});
	Undo("browser import: undone, the two are not there", [this, taken, beside, fresh]
	{
		return IsDrawn(IdAt(taken)) && !IdAt(beside).IsValid() && !IdAt(fresh).IsValid() && !IsOnDisk(beside)
			&& !IsOnDisk(fresh);
	});
	Undo(
		"browser import: undone again, the first is not there",
		[this, taken] { return !IdAt(taken).IsValid() && !IsOnDisk(taken) && ListAssets(kRunFolder).empty(); });
	Report("browser import", []
	{
		return FString(
			"of two files the one with a taken name stands beside the first as T_Taken_1.png, T_Taken.png kept its bytes, "
			"and both are gone after an undo, all else as it was");
	});
}

void BrowserSmoke_T::AddRename ()
{
	const SAssetId texture = ParseId(kSponzaTextureGuid);
	const SAssetId model = ParseId(kSponzaGuid);
	const auto rename = [this, texture]
	{
		return assets::MakeRenameCommand(View(), { texture, {} }, "T_SmokeBrowser.jpg");
	};
	Do("browser rename: the plan for a texture that a model names by its path", [this, texture, rename]
	{
		From = PathOf(texture);
		const std::optional<SAssetCommand> command = rename();
		PlanTicket = command ? Commands.RequestPlan(*command) : 0u;
	}, [this] { return PlanTicket == 0u || Commands.GetPlan(PlanTicket) != nullptr; }, [this, model]
	{
		const assets::AssetCommandPlan_D* const plan = Commands.GetPlan(PlanTicket);
		Facts.clear();
		for (const assets::AssetUse_D& use : plan != nullptr ? plan->Uses : std::vector<assets::AssetUse_D>())
		{
			if (use.Kind == assets::AssetUseKind_E::Path)
			{
				Facts.push_back(use.UserPath);
			}
		}
		Want(
			Facts.size() == 1u && Facts.front() == PathOf(model),
			FString::Format("{} file(s) are named as using it by its path, not {} alone", Facts.size(), PathOf(model)));
	});
	GiveForUndo("browser rename: it is renamed all the same", rename, [this, texture]
	{
		const FString to = PathOf(texture);
		return assets::GetMountPathLeaf(to) == "T_SmokeBrowser.jpg" && IsOnDisk(to) && !IsOnDisk(From);
	}, DialogAnswer_D { .Button = "Rename anyway" });
	Give("browser rename: the model is built again", [this, model]
	{
		Translated = GetBuilds().GetCounters().Translated;
		SAssetCommand command;
		command.Kind = AssetCommandKind_E::Rebuild;
		command.Items.emplace_back().Asset = model;
		return command;
	}, [this, model] { return IsModelDrawn(model); }, {}, kBuildSeconds);
	Shoot("BrowserRenamed.png");
	Do("browser rename: what the build says", [this, model, texture]
	{
		uint32 found = 0u;
		View().ForEachDependency(*View().Find(model), {}, {}, [&] (const assets::SDependencyView& Edge)
		{
			SAssetData target;
			found += Edge.To.IsValid() && View().GetRecord(Edge.To, target) && target.Id == texture ? 1u : 0u;
		});
		Want(found != 0u, FString::Format("the model does not find {} any more", assets::GetMountPathLeaf(From)));
		const uint64 translated = GetBuilds().GetCounters().Translated;
		Want(translated > Translated, "the model was not read again");
		Translated = translated - Translated;
		const std::vector<assets::SBuildStepProblem> problems = GetBuilds().GetProblems();
		Want(
			problems.empty(),
			FString::Format(
				"{} build step(s) have failed, first {}", problems.size(),
				problems.empty() || problems.front().Diagnostics.empty()
					? FString()
					: problems.front().Diagnostics.front()));
	});
	Undo(
		"browser rename: undone, it has its old name",
		[this, texture] { return PathOf(texture) == From && IsOnDisk(From) && IsModelDrawn(ParseId(kSponzaGuid)); });
	Report("browser rename", [this, model]
	{
		return FString::Format(
			"the plan for {} warned that {} names it by its path; renamed, the model was read {} time(s) more and is drawn, "
			"without BUILD001; undone, every file has its old bytes",
			assets::GetMountPathLeaf(From), Facts.empty() ? PathOf(model) : Facts.front(), Translated);
	});
}

void BrowserSmoke_T::AddMove ()
{
	const SAssetId model = ParseId(kDuckGuid);
	const auto flush = [this] (FStringView What) { Test.FlushWatcher(Engine, FileOf("/Project"), What); };
	const auto isAt = [this] (FStringView Folder, FStringView NotAt)
	{
		return View().FindFolder(Folder).has_value() && !View().FindFolder(NotAt) && !IsOnDisk(NotAt)
			&& ListAssets(Folder) == Listed;
	};
	Do("browser move: the file watcher is on", [this, model]
	{
		From = FString(assets::GetMountPathParent(PathOf(model)));
		To = assets::MakeChildMountPath(kRunFolder, assets::GetMountPathLeaf(From));
		Listed = ListAssets(From);
		Want(Listed.size() > 1u, "the folder has nothing to move");
		Test.WatchFiles(Engine, true, { paths::GetProjectDir() });
	});
	GiveForUndo("browser move: a folder", [this]
	{
		SAssetCommand command;
		command.Kind = AssetCommandKind_E::Move;
		assets::AssetCommandItem_D& item = command.Items.emplace_back();
		item.From = From;
		item.To = To;
		return command;
	}, [this, isAt] { return isAt(To, From) && IsDrawn(SelectionEntry_D { {}, To }); },
		DialogAnswer_D { .Button = "Move anyway" });   // the game's code names one of them by its path
	Do("browser move: the watcher tells of it, and nothing changes", [flush] { flush("the folder's move"); },
		[this, isAt, model] { return IsQuiet() && isAt(To, From) && IsModelDrawn(model); }, {}, kBuildSeconds);
	Undo("browser move: undone, it is back", [this, isAt] { return isAt(From, To); });
	Do("browser move: the watcher tells of that too", [flush] { flush("the folder's way back"); },
		[this, isAt, model] { return IsQuiet() && isAt(From, To) && IsModelDrawn(model); },
		[this] { Test.WatchFiles(Engine, false); }, kBuildSeconds);
	Report("browser move", [this]
	{
		return FString::Format(
			"{} with its {} assets went to {} and back by undo, each with its GUID and its bytes, while the file watcher was on",
			From, Listed.size(), To);
	});
}

void BrowserSmoke_T::AddReplace ()
{
	const SAssetId model = ParseId(kDuckGuid);
	const SAssetId material = ParseId(kDuckMaterialGuid);
	constexpr FStringLiteral copy = "/Project/SmokeBrowser/M_Slot.frt";
	const auto forAsset = [] (AssetCommandKind_E Kind, const SAssetId& Asset)
	{
		SAssetCommand command;
		command.Kind = Kind;
		command.Items.emplace_back().Asset = Asset;
		return command;
	};
	Give("browser replace: a copy of a material that a model shows", [this, material, model, copy, forAsset]
	{
		Slot = FindSlot(model, material);
		Want(Slot != ~0u, "the model does not show the material");
		Bytes[PathOf(material) + ".meta"] = ReadFile(PathOf(material) + ".meta");
		Before.push_back(ReadContent());
		SAssetCommand command = forAsset(AssetCommandKind_E::Duplicate, material);
		command.Items.back().To = FString(copy);
		return command;
	}, [this, copy]
	{
		Other = IdAt(copy);
		return Other.IsValid() && IsOnDisk(copy);
	});
	// The answer names the copy, which is there only now.
	Give("browser replace: the copy takes its place in all that refers to it", [this, material, forAsset]
	{
		Context.Dialogs.Answer({ .Button = "Replace", .Picked = Other });
		return forAsset(AssetCommandKind_E::ReplaceReferences, material);
	}, [this, model] { return IsModelDrawn(model) && FindSlot(model, Other) == Slot; }, {}, kBuildSeconds);
	// Once it is deleted, the loader knows it by this number alone, and says that what it had loaded is gone.
	Do("browser replace: the copy's number",
		[this] { Facts = { FString::Format("{:016x}", assets::MakeAssetId64(Other).Value) }; });
	Give(
		"browser replace: the copy is deleted, and the material takes its place",
		[forAsset, this] { return forAsset(AssetCommandKind_E::Delete, Other); }, [this, model, material, copy]
	{
		return !IsOnDisk(copy) && IsModelDrawn(model) && FindSlot(model, material) == Slot;
	}, DialogAnswer_D { .Button = "Replace and delete", .Picked = material }, kBuildSeconds);
	Shoot("BrowserReplaced.png");
	Give(
		"browser replace: the model's meta names it as it is now",
		[forAsset, model] { return forAsset(AssetCommandKind_E::RefreshReferences, model); },
		[this, model] { return IsModelDrawn(model); }, {}, kBuildSeconds);
	Give(
		"browser replace: the material forgets the copy's GUID",
		[forAsset, material] { return forAsset(AssetCommandKind_E::PruneAliases, material); },
		[this, model] { return IsModelDrawn(model); }, {}, kBuildSeconds);
	Report("browser replace", [this, model, material, copy]
	{
		const FString kept = FString::Format("  - {}\n", copy);
		const FString meta = PathOf(material) + ".meta";
		std::vector<uint8> now = ReadFile(meta);
		const auto line = std::ranges::search(now, FStringView(kept));
		Want(!line.empty(), FString::Format("{} does not keep the path of the copy", meta));
		now.erase(line.begin(), line.end());
		// An earlier run in the same project has left the line there already.
		std::vector<uint8>& before = Bytes[meta];
		const auto lineBefore = std::ranges::search(before, FStringView(kept));
		before.erase(lineBefore.begin(), lineBefore.end());
		Want(now == before, FString::Format("{} is not as it was, but for the path of the copy", meta));
		WantContentBefore("the model's meta and all else", meta);
		return FString::Format(
			"slot {} of {} showed a copy of {} ({}) that took its place, and the material again when the copy was deleted with "
			"\"Replace with\"; at the end the material's meta keeps the copy's path, and no other file is changed",
			Slot, PathOf(model), assets::GetMountPathLeaf(PathOf(material)), Facts.front());
	});
}

void BrowserSmoke_T::AddDuplicate ()
{
	const SAssetId model = ParseId(kDuckGuid);
	Give("browser duplicate: a folder", [this, model]
	{
		From = FString(assets::GetMountPathParent(PathOf(model)));
		To = assets::MakeChildMountPath(kRunFolder, "Copied");
		Listed = ListAssets(From);
		SAssetCommand command;
		command.Kind = AssetCommandKind_E::Duplicate;
		assets::AssetCommandItem_D& item = command.Items.emplace_back();
		item.From = From;
		item.To = assets::MakeChildMountPath(kRunFolder, assets::GetMountPathLeaf(From));
		return command;
	}, [this] { return ListAssets(To).size() == Listed.size() && IsDrawn(SelectionEntry_D { {}, To }); },
		DialogAnswer_D { .Button = "Duplicate", .Name = "Copied" }, kBuildSeconds);
	Report("browser duplicate", [this]
	{
		uint32 inside = 0u;
		uint32 outside = 0u;
		for (const auto& [asset, path] : ListAssets(To))
		{
			Want(!Listed.contains(asset), FString::Format("{}{} has the GUID of the original", To, path));
			View().ForEachDependency(*View().Find(asset), {}, {}, [&] (const assets::SDependencyView& Edge)
			{
				SAssetData target;
				const FString at = Edge.To.IsValid() && View().GetRecord(Edge.To, target)
					? target.MountPath
					: FString(Edge.TargetPath);
				Want(
					!IsAtOrBelow(at, From) && !IsAtOrBelow(Edge.TargetPath, From),
					FString::Format("{}{} still names {} ({})", To, path, at, Edge.FieldPath));
				++(IsAtOrBelow(at, To) ? inside : outside);
			});
		}
		Want(inside != 0u, "the copies name nothing at all");
		return FString::Format(
			"{} and its {} assets were copied to {}: {} references stay in the copy, {} go elsewhere and none to the original",
			From, Listed.size(), To, inside, outside);
	});
}

void BrowserSmoke_T::AddProblems ()
{
	constexpr FStringLiteral broken = "/Project/SmokeBrowser/M_Broken.frt";
	constexpr FStringLiteral mended = "/Project/SmokeBrowser/M_Mended.frt";
	Do("browser problems: a material whose texture is not there", [this, broken]
	{
		const FString text =
			"$type: frt.Material\n$version: 4\nalbedo:\n"
			"  texture: { $asset: 0123456789abcdef0123456789abcdef, path: /Project/SmokeBrowser/T_Gone.png }\n";
		const FString folder(kRunFolder);
		Want(
			platform::WriteFileText(FileOf(broken), text)
				&& Registry.ScanPathsSynchronous(std::span(&folder, 1u), 30.0),
			"the file could not be written and read");
	}, [this, broken] { return IsQuiet() && IdAt(broken).IsValid() && IsOnDisk(FString::Format("{}.meta", broken)); });
	// The panel refreshes its list by itself, but only while it is on the screen.
	Do("browser problems: the panel is in front, and draws the row of the broken material", [this]
	{
		CAssetProblemsPanel& panel = Editor.GetProblemsPanel();
		panel.bOpen = true;
		// Other rows would push it out of what the panel has room for.
		panel.SetFilter({ .Folder = FString(kRunFolder) });
		ImGui::SetWindowFocus(CAssetProblemsPanel::Name);
		Stage = 0u;
	}, [this, broken]
	{
		const CAssetProblemsPanel& panel = Editor.GetProblemsPanel();
		const bool bRead = std::exchange(Stage, 0u) != 0u;   // Drawn has the words of the last frame
		Missing = CompareProblems();
		if (!IsQuiet() || !Missing.IsEmpty())
		{
			return false;
		}
		if (bRead)
		{
			// The header of the file, and below it the line with the code.
			const uint32 file = Drawn.Find(assets::GetMountPathLeaf(broken));
			if (file != FStringView::NotFound && Drawn.View().Mid(file).Contains(FormatDiagnosticCode(assets::kRef001)))
			{
				return true;
			}
		}
		else
		{
			// The last frame was an ordinary one: it drew only the rows that have room on the screen.
			size_t rows = 0u;
			for (const assets::SProblemGroup& group : panel.GetGroups())
			{
				rows += 1u + group.Entries.size();
			}
			if (panel.GetRowsDrawn() < rows)
			{
				Missing = FString::Format(
					"room for the row of the broken material: the problems panel drew {} of {} rows",
					panel.GetRowsDrawn(), rows);
				return false;
			}
			Stage = 1u;
			ReadFrame();
		}
		Missing = "the row of the broken material among the words that the editor draws";
		return false;
	}, [this]
	{
		Facts = { FString::Format("{}", Editor.GetProblemsPanel().GetEntries().size()) };
		Editor.GetProblemsPanel().SetFilter({});
	});
	GoTo(
		"browser problems: the browser is on the screen, in another folder", "/Project", "",
		[this] { return GetBrowser()->GetPane().GetCount() != 0u; });
	Do("browser problems: it follows the panel to the material that opens", [this, broken]
	{
		CAssetProblemsPanel& panel = Editor.GetProblemsPanel();
		const std::vector<assets::SProblemEntry>& entries = panel.GetEntries();
		const auto entry = std::ranges::find(entries, FString(broken), &assets::SProblemEntry::Asset);
		if (entry != entries.end())
		{
			panel.GoTo(Editor.MakeContext(), *entry);
		}
	}, [this, broken]
	{
		Missing = "the folder of the broken material in the browser, and its fields in the inspector";
		return IsQuiet() && GetBrowser()->GetSearch().Folder == kRunFolder && IsDrawn(IdAt(broken))
			&& IsInspected(broken);
	});
	// Marks of a merge in the file, which somebody takes out in another program while the inspector says that it cannot read it.
	const auto write = [this, mended] (FStringView Text)
	{
		const FString folder(kRunFolder);
		Want(
			platform::WriteFileText(FileOf(mended), Text)
				&& Registry.ScanPathsSynchronous(std::span(&folder, 1u), 30.0),
			"the file could not be written and read");
	};
	Do("browser problems: another material", [write] { write("$type: frt.Material\n$version: 4\nroughness: 0.2\n"); },
		[this, mended] { return IsQuiet() && IdAt(mended).IsValid() && IsOnDisk(FString::Format("{}.meta", mended)); });
	Do("browser problems: the inspector cannot read it", [this, write, mended]
	{
		write("$type: frt.Material\n$version: 4\n<<<<<<< HEAD\nroughness: 0.2\n=======\nroughness: 0.7\n>>>>>>> x\n");
		Editor.GetInspector().Open(SelectionEntry_D { IdAt(mended), {} });
	}, [this, mended]
	{
		CInspectorPanel& inspector = Editor.GetInspector();
		return IsQuiet() && inspector.GetTarget().Id == IdAt(mended) && inspector.GetAccess() == nullptr;
	});
	Do("browser problems: the inspector reads it once it is mended",
		[write] { write("$type: frt.Material\n$version: 4\nroughness: 0.7\n"); }, [this, mended]
	{
		Missing = "the fields of the mended material in the inspector";
		return IsQuiet() && IsInspected(mended);
	}, [this] { Editor.GetInspector().bOpen = false; });
	GoTo("browser problems: the browser lists what has one", "/Project", "is:problem", [this, broken]
	{
		return IsQuiet() && IsDrawn(IdAt(broken))
			&& GetBrowser()->GetPane().GetData().GetShownRevision() == Registry.GetRevision();
	});
	Report("browser problems", [this, broken]
	{
		const assets::CRegistryView& view = View();
		const std::vector<assets::SProblemEntry> entries = assets::ListAssetProblems(
			view, assets::MakeProblemListOptions(Registry, Context.CodeUses, Context.VcsStatus));
		// The browser asks the registry, which does not know what only a whole validation finds (what version control says,
		// and the code).
		std::set<SAssetId> wanted;
		uint32 others = 0u;
		for (const assets::SProblemEntry& entry : entries)
		{
			bool bInRegistry = false;
			view.ForEachDiagnosticAt(entry.Problem.Subject, [&] (assets::EProblemSource, const SDiagnostic& Known)
			{
				bInRegistry = bInRegistry || Known == entry.Problem;
			});
			if (bInRegistry && entry.Id.IsValid() && IsAtOrBelow(entry.Asset, "/Project"))
			{
				wanted.insert({ entry.Id.Guid, 0u });
			}
			else
			{
				++others;
			}
		}
		std::set<SAssetId> listed;
		const ui::AssetPane_T& pane = GetBrowser()->GetPane();
		for (uint32 i = 0u; i < pane.GetCount(); ++i)
		{
			listed.insert({ pane.GetEntry(i).Asset.Guid, 0u });
		}
		std::vector<FString> differ;
		for (const SAssetId& asset : wanted)
		{
			if (!listed.contains(asset))
			{
				differ.push_back("without " + PathOf(asset));
			}
		}
		for (const SAssetId& asset : listed)
		{
			if (!wanted.contains(asset))
			{
				differ.push_back("with " + PathOf(asset));
			}
		}
		Want(
			listed == wanted,
			FString::Format(
				"the browser lists {} assets with a problem, and validate has {}: {}", listed.size(), wanted.size(),
				NameSome(differ)));
		return FString::Format(
			"the panel lists by itself the {} problem(s) that validate finds, and draws REF001 of {}; the browser's is:problem lists "
			"the {} asset(s) of /Project that have one ({} problem(s) are of no such asset)",
			Facts.front(), assets::GetMountPathLeaf(broken), listed.size(), others);
	});
}

void BrowserSmoke_T::AddKeys ()
{
	constexpr FStringLiteral first = "/Project/SmokeBrowser/M_Keys.frt";
	constexpr FStringLiteral second = "/Project/SmokeBrowser/M_Picked.frt";
	constexpr FStringLiteral typed = "/Project/SmokeBrowser/M_KeysTyped.frt";   // the search for the old name finds it too
	Give("browser keys: a material", [first] { return assets::MakeCreateCommand(first, kMaterialType); }, [this, first]
	{
		Made = IdAt(first);
		return Made.IsValid();
	});
	Give(
		"browser keys: another one", [second] { return assets::MakeCreateCommand(second, kMaterialType); },
		[this, second]
	{
		Other = IdAt(second);
		return Other.IsValid();
	});
	GoTo("browser keys: they are drawn", FString(kRunFolder), "", [this] { return IsDrawn(Made) && IsDrawn(Other); });
	MoveTo("browser keys: the mouse is on the second", At([this] { return SelectionEntry_D { Other, {} }; }));
	Button("browser keys: a click", true);
	Button(
		"browser keys: the second is selected, and the browser has the keyboard", false,
		[this] { return Editor.GetContentBrowser().HasFocus() && Context.Selection.IsSelected({ Other, {} }); });
	Press("browser keys: Ctrl+F goes to the search", kF, true, [] { return ImGui::GetIO().WantTextInput; });
	Type("browser keys: a name is typed there", "M_Keys", [this]
	{
		const ui::AssetPane_T& pane = GetBrowser()->GetPane();
		return pane.GetShownSearch().Text == "M_Keys" && pane.GetAssetCount() == 1u && IsDrawn(Made);
	});
	Press(
		"browser keys: Down goes to the tile", kDown, false,
		[this] { return GetBrowser()->GetPane().IsPaneFocused() && Context.Selection.IsSelected({ Made, {} }); });
	Press(
		"browser keys: F2 opens its name", kF2, false,
		[this] { return GetBrowser()->GetNameField().IsOpen() && ImGui::GetIO().WantTextInput; },
		[this] { Before.push_back(ReadContent()); });
	Type("browser keys: another name is typed", "M_KeysTyped", [this]
	{
		const ui::NameEdit_D* const edit = GetBrowser()->GetNameField().GetEdit();
		return edit != nullptr && edit->Stem == "M_KeysTyped";
	});
	Shoot("BrowserKeys.png");
	Press(
		"browser keys: Enter moves the file", kEnter, false,
		[this, first, typed] { return IsQuiet() && PathOf(Made) == typed && IsOnDisk(typed) && !IsOnDisk(first); });
	// The inspector has a button that takes back what was done last, and appears here.
	const auto closeInspector = [this]
	{
		Do("browser keys: the inspector is closed, and the tiles have the keyboard",
			[this] { Editor.GetInspector().bOpen = false; }, [this] { return GetBrowser()->GetPane().IsPaneFocused(); });
	};
	const auto enterTwice = [this, &closeInspector] (FStringView Path)
	{
		closeInspector();
		Press("browser keys: Enter opens it in the inspector", kEnter, false, [this, path = FString(Path)]
		{
			return IsQuiet() && IsInspected(path);
		}, [this] { Before.push_back(ReadContent()); });
		Press(
			"browser keys: Enter once more", kEnter, false, [this] { return IsQuiet(); },
			[this] { WantContentBefore("a second Enter"); });
		closeInspector();
	};
	enterTwice(typed);
	Press(
		"browser keys: Ctrl+Z brings it back", kZ, true,
		[this, first, typed] { return IsQuiet() && PathOf(Made) == first && IsOnDisk(first) && !IsOnDisk(typed); },
		[this] { WantContentBefore("Ctrl+Z"); });
	enterTwice(first);
	// The same where the inspector is open, a tab behind another one, and [Undo] was used last in it.
	Do("browser keys: the inspector is a tab behind", [this]
	{
		Editor.GetInspector().bOpen = true;
		Stage = 0u;
	}, [this]
	{
		// It comes to the front as it opens.
		if (++Stage == 5u)
		{
			ImGui::SetWindowFocus("Renderer");
		}
		return Stage > 10u && !ImGui::FindWindowByName(CInspectorPanel::Name)->DockTabIsVisible;
	}, []
	{
		ImGuiWindow* const inspector = ImGui::FindWindowByName(CInspectorPanel::Name);
		inspector->NavLastIds[ImGuiNavLayer_Main] = inspector->GetID("Undo");   // as a click on it leaves it
	});
	MoveTo("browser keys: the mouse is on the tile", At([this] { return SelectionEntry_D { Made, {} }; }));
	Button("browser keys: a click on it", true);
	Button(
		"browser keys: the tiles have the keyboard again", false,
		[this] { return GetBrowser()->GetPane().IsPaneFocused() && Context.Selection.IsSelected({ Made, {} }); });
	Press(
		"browser keys: Down, and the keys are used", kDown, false,
		[] { return ImGui::GetCurrentContext()->NavCursorVisible; });
	Press("browser keys: Enter brings the inspector to the front", kEnter, false, [this, first]
	{
		return IsQuiet() && IsInspected(first) && ImGui::FindWindowByName(CInspectorPanel::Name)->DockTabIsVisible;
	}, [this] { Before.push_back(ReadContent()); });
	Press(
		"browser keys: Enter once more, in it", kEnter, false, [this] { return IsQuiet(); },
		[this] { WantContentBefore("a second Enter in an inspector that was a tab behind"); });
	closeInspector();
	// As after a start with a saved layout, until the first click.
	Do("browser keys: no panel has the keyboard, and the browser gets no keys", [this]
	{
		ImGui::SetWindowFocus(nullptr);
		TicketBefore = Commands.GetStatus().Ticket;
	}, [this] { return Context.Panels.GetFocusedScope() == input::CommandScopeFlags_E::None; });
	Press("browser keys: Delete is nobody's", kDelete, false, [this] { return IsQuiet(); }, [this]
	{
		Want(Commands.GetStatus().Ticket == TicketBefore, "Delete was given to a panel without the keyboard");
	});
	Report("browser keys", [first, typed]
	{
		return FString::Format(
			"Ctrl+F, a name, Down, F2, a name and Enter moved {} to {}, and Ctrl+Z moved it back with its bytes", first,
			assets::GetMountPathLeaf(typed));
	});
}

void BrowserSmoke_T::AddDrag ()
{
	constexpr FStringLiteral box = "/Project/SmokeBrowser/Box";
	const auto tile = At([this] { return SelectionEntry_D { Made, {} }; });
	const auto folder = At([box] { return SelectionEntry_D { {}, FString(box) }; });
	const auto isDragged = [] { return ImGui::GetDragDropPayload() != nullptr; };
	// Until then a press at the place of the last one is a double click, which opens the asset, and nothing is dragged.
	const auto isPressNew = []
	{
		const ImGuiIO& io = ImGui::GetIO();
		return ImGui::GetTime() - io.MouseClickedTime[ImGuiMouseButton_Left] > io.MouseDoubleClickTime;
	};
	const auto drag = [&] (FString Way)
	{
		// Also the second time: the browser goes into a folder over which a drag has rested, as it may while a picture is written.
		GoTo(
			FString::Format("browser drag: both are drawn{}", Way), FString(kRunFolder), "",
			[this, box] { return IsDrawn(Made) && IsDrawn(SelectionEntry_D { {}, FString(box) }); });
		MoveTo(FString::Format("browser drag: the mouse is on the tile{}", Way), tile, isPressNew);
		Button(FString::Format("browser drag: it is taken hold of{}", Way), true);
		MoveTo(
			FString::Format("browser drag: it comes along{}", Way),
			At([this] { return SelectionEntry_D { Made, {} }; }, 14.0f), isDragged);
		MoveTo(FString::Format("browser drag: it is over the folder{}", Way), folder, isDragged);
	};
	Give("browser drag: a folder to drop on", [box]
	{
		SAssetCommand command;
		command.Kind = AssetCommandKind_E::NewFolder;
		command.Items.emplace_back().To = FString(box);
		return command;
	}, [this, box] { return View().FindFolder(box).has_value(); });
	drag("");
	Shoot("BrowserDrag.png");
	Press("browser drag: Esc lets go of it", kEscape, false, [isDragged] { return !isDragged(); });
	Do("browser drag: it is where it was", [this]
	{
		From = PathOf(Made);
		TicketBefore = Commands.GetStatus().Ticket;
		Stage = 0u;
	});
	// The pane learns of the button after this is asked, in the same frame, and a command that it gives then is under way in
	// the next: only from there on does nothing under way mean that nothing was given.
	Button(
		"browser drag: the mouse lets go, and nothing is moved", false, [this] { return ++Stage > 2u && IsQuiet(); },
		[this]
	{
		Want(
			Commands.GetStatus().Ticket == TicketBefore && PathOf(Made) == From
				&& assets::GetMountPathParent(From) == kRunFolder && IsOnDisk(From),
			FString::Format("after Esc it was moved all the same, to {}", PathOf(Made)));
	});
	drag(" again");
	Button("browser drag: dropped, it is in the folder", false, [this, box]
	{
		To = assets::MakeChildMountPath(box, assets::GetMountPathLeaf(From));
		return IsQuiet() && PathOf(Made) == To && IsOnDisk(To) && !IsOnDisk(From);
	});
	Report(
		"browser drag",
		[this] { return FString::Format("{} stayed where it was after Esc, and is {} after the drop", From, To); });
}

void BrowserSmoke_T::AddKeysBesideDialogs ()
{
	// Where Delete means something: a key that goes nowhere would leave the file alone too.
	const auto canDelete = [this]
	{
		return IsDrawn(Other) && Editor.GetContentBrowser().HasFocus() && Context.Selection.IsSelected({ Other, {} });
	};
	GoTo(
		"browser dialog: the browser is drawn and has the keyboard", FString(kRunFolder), "",
		[this] { return IsDrawn(Other) && Editor.GetContentBrowser().HasFocus(); });
	Do("browser dialog: one is open", [this]
	{
		// Busy: it waits for something, so that no answer closes it before the key comes.
		EditorDialog_D dialog;
		dialog.Title = "A question of the scripted run";
		dialog.Text = "Delete does nothing while this is open.";
		dialog.Buttons = { { "Close" } };
		dialog.bBusy = true;
		Context.Selection.Select({ { Other, {} } });
		TicketBefore = Commands.GetStatus().Ticket;
		Context.Dialogs.Ask(std::move(dialog), [] (const EditorDialog_D&, uint32) {});
	}, [this] { return Context.Dialogs.IsOpen() && Context.Selection.IsSelected({ Other, {} }); });
	Shoot("BrowserDialog.png");
	Press("browser dialog: Delete is pressed", kDelete, false, {});
	Do("browser dialog: it is taken away", [this]
	{
		Want(
			Context.Dialogs.IsOpen() && !Context.Dialogs.IsWorking() && Commands.CountCommands() == 0u
				&& Commands.GetStatus().Ticket == TicketBefore,
			"Delete gave a command beside the dialog");
		Context.Dialogs.ShutDown();
	}, [this, canDelete] { return IsQuiet() && canDelete(); }, [this]
	{
		Want(IsOnDisk(PathOf(Other)), "the selected asset is gone");
		Context.Dialogs.SetAttended(true);   // the next dialog stays until it was read
	});
	Press(
		"browser dialog: Delete is pressed once more, and asks", kDelete, false,
		[this] { return Context.Dialogs.IsOpen(); });
	Do("browser dialog: it asks about the selected asset", [this] { Drawn.Clear(); }, [this]
	{
		const FString title = FString::Format("Delete 1 asset: {}", assets::GetMountPathLeaf(PathOf(Other)));
		const bool bAsked = Drawn.Contains(title);
		Missing = bAsked ? FString() : FString::Format("a dialog '{}'", title);
		if (!bAsked)
		{
			ReadFrame();
		}
		return bAsked;
	}, [this]
	{
		Context.Dialogs.Answer({ .Button = "Cancel" });
		Context.Dialogs.SetAttended(false);
	});
	Do("browser dialog: \"Cancel\" keeps it", {}, [this] { return IsQuiet() && !Context.Dialogs.HasAnswer(); }, [this]
	{
		Want(
			Commands.GetStatus().Ticket == TicketBefore && IsOnDisk(PathOf(Other)),
			"the asset was deleted after \"Cancel\"");
	});
	Report("browser dialog", [this]
	{
		return FString::Format(
			"Delete left {} alone while a dialog was open; without one it asked, and \"Cancel\" kept the file",
			PathOf(Other));
	});

	const auto isOpen = [this] (const SAssetId& Asset)
	{
		return Editor.GetInspector().GetTarget().Id == Asset && Editor.GetInspector().GetAccess() != nullptr;
	};
	Do("browser open: the dialogs wait for keys", [this]
	{
		Want(Editor.GetInspector().GetTarget().Id != Made, "the asset was open already");
		Context.Dialogs.SetAttended(true);
	});
	Press(
		"browser open: Ctrl+T opens the picker, whose field has the keyboard", kT, true,
		[this] { return Context.Dialogs.GetAssetToOpen().IsOpen() && ImGui::GetIO().WantTextInput; });
	Type(
		"browser open: a name is typed in it", "M_Keys",
		[this] { return Context.Dialogs.GetAssetToOpen().GetMarked() == Made; });
	Shoot("BrowserOpen.png");
	Press(
		"browser open: Enter opens what is marked", kEnter, false,
		[this, isOpen] { return !Context.Dialogs.GetAssetToOpen().IsOpen() && isOpen(Made) && IsQuiet(); },
		[this] { Context.Dialogs.SetAttended(false); });
	Report("browser open", [this]
	{
		return FString::Format("Ctrl+T, a name and Enter in the editor's own picker opened {}", PathOf(Made));
	});
}

void BrowserSmoke_T::OpenAndEdit (FStringLiteral Part, std::function<SAssetId()> Asset)
{
	const auto find = [this, Asset] { return Context.Documents.Find(Asset()); };
	Do(FString::Format("{}: a material is open", Part), [this, Asset] { Context.Panels.OpenAsset({ Asset(), {} }); },
		[this, Asset, find]
	{
		const assets::CDataDocument* const document = find();
		return document != nullptr && !document->IsReadOnly() && Editor.GetInspector().GetTarget().Id == Asset()
			&& Editor.GetInspector().GetAccess() != nullptr && IsQuiet();
	});
	Do(FString::Format("{}: it has an edit that is not saved", Part), [this]
	{
		reflect::SReflectedEdit edit;
		edit.FieldPath = "roughness";
		Want(
			reflect::ParseYaml("0.375", edit.Value) && Editor.GetInspector().GetAccess()->RequestEdit(edit),
			"the edit was not taken");
	}, [this, find] { return find() != nullptr && find()->IsDirty() && IsQuiet(); });
}

void BrowserSmoke_T::ReadFrame ()
{
	// ImGui copies the words of a whole frame, but only to the clipboard, which is the user's: for this once they go to Drawn.
	struct Clipboard_D
	{
		FString* Text = nullptr;
		void (*SetText)(ImGuiContext*, const char*) = nullptr;
		void* UserData = nullptr;
	};
	static Clipboard_D gClipboard;
	ImGuiPlatformIO& io = ImGui::GetPlatformIO();
	gClipboard = { &Drawn, io.Platform_SetClipboardTextFn, io.Platform_ClipboardUserData };
	Drawn.Clear();
	io.Platform_SetClipboardTextFn = [] (ImGuiContext*, const char* Text)
	{
		*gClipboard.Text = FString(Text);
		ImGui::GetPlatformIO().Platform_SetClipboardTextFn = gClipboard.SetText;
		ImGui::GetPlatformIO().Platform_ClipboardUserData = gClipboard.UserData;
	};
	ImGui::LogToClipboard(0);
}

void BrowserSmoke_T::AddClosingRefused ()
{
	OpenAndEdit("browser closing", [this] { return Other; });
	Do("browser closing: somebody else changes the file", [this]
	{
		const std::vector<uint8> bytes = ReadFile(PathOf(Other));
		Written = FString(FStringView(reinterpret_cast<const char*>(bytes.data()), static_cast<uint32>(bytes.size())))
			+ "metallic: 0.25\n";
		Want(platform::WriteFileText(FileOf(PathOf(Other)), Written), "the file could not be written");
	});
	Do("browser closing: \"Save and close\", then \"Cancel\"", [this]
	{
		Stage = 0u;
		TicketBefore = Commands.GetStatus().Ticket;
		Context.Dialogs.Answer({ .Button = "Save and close" });
		Context.Dialogs.Answer({ .Button = "Cancel" });
		Editor.Execute(EEditorCommand::Exit);
	}, [this]
	{
		// A dialog that is open once the save is over is the second one. It is gone again after two frames, and in the first
		// of them it is not visible yet, since a new window has no size.
		if (Stage < 2u && Commands.GetStatus().Ticket != TicketBefore && Commands.CountCommands() == 0u
			&& Context.Dialogs.IsOpen() && ++Stage == 2u)
		{
			Test.Capture(Engine, "BrowserClosing.png");
			ReadFrame();
		}
		return Stage == 2u && IsQuiet() && !Engine.GetRenderer()->HasPendingCaptures();
	});
	Do("browser closing: the document takes the file's version", [this]
	{
		const assets::CDataDocument* const document = Context.Documents.Find(Other);
		const uint64 ticket = Commands.GetStatus().Ticket;
		const assets::AssetCommandOutcome_D outcome = Commands.GetOutcome(ticket);
		Facts = { outcome.Problems.empty() ? outcome.Text : outcome.Problems.front().Message };
		Want(
			ticket != TicketBefore && outcome.State != AssetCommandState_E::Applied
				&& Facts.front().Contains("changed on disk"),
			FString::Format("the save was not refused for the file's new bytes: {}", Facts.front()));
		// The dialog's words are the last of the frame. The line about the commands, which says the reason too, comes before.
		const uint32 title = Drawn.Find("Save changes before closing?");
		const FStringView dialog = title != FStringView::NotFound ? Drawn.View().Mid(title) : FStringView();
		Want(
			dialog.Contains(PathOf(Other)) && dialog.Contains(Facts.front()),
			FString::Format("the dialog that came again does not name the file with the reason: {}", dialog));
		Want(document != nullptr && document->IsDirty(), "the edit is lost");
		Want(
			platform::ReadFileText(FileOf(PathOf(Other)), ETextFileEncoding::Raw) == Written,
			"the file was written all the same");
		Context.Documents.RequestRevert(Other);
	}, [this] { return IsQuiet() && !Context.Documents.Find(Other)->IsDirty(); });
	Report("browser closing", [this]
	{
		return FString::Format(
			"\"Save and close\" could not save {} ({}), so the dialog came again; after \"Cancel\" the editor is open",
			PathOf(Other), Facts.front());
	});
}

void BrowserSmoke_T::AddClosingDiscards ()
{
	const SAssetId material = ParseId(kDuckMaterialGuid);
	Do("browser discard: the file as it is",
		[this, material] { Bytes[PathOf(material)] = ReadFile(PathOf(material)); });
	OpenAndEdit("browser discard", [material] { return material; });
	Report("browser discard", [this, material]
	{
		Want(ReadFile(PathOf(material)) == Bytes[PathOf(material)], "the file has the edit already");
		return FString::Format(
			"{} is open with an edit that is not saved: \"Discard all and close\" is to end the run", PathOf(material));
	});
	SmokeStep_D close;
	close.Name = "browser discard: the editor closes and saves nothing";
	close.Start = [this]
	{
		Context.Dialogs.Answer({ .Button = "Discard all and close" });
		Editor.Execute(EEditorCommand::Exit);
	};
	close.bClosesEditor = true;
	Steps.push_back(std::move(close));
}
}


void CEditorSmokeTest::AddBrowserSteps (CEditor& Editor, CEngine& Engine)
{
	// These steps are all that a run with SmokeTestBrowser does: one that has none of them has tested nothing.
	const auto skip = [this] (FStringView Why)
	{
		if (bBrowserOnly)
		{
			Check(false, FString::Format("browser: {}", Why));
		}
		else
		{
			Log(FString::Format("  skip  browser: {}", Why));
		}
	};
	const assets::CAssetRegistry* const registry = Engine.GetAssetRegistry();
	if (registry == nullptr || Editor.MakeContext().Commands == nullptr)
	{
		skip("the project has no assets to work on");
		return;
	}
	if (bBrowserOnly)
	{
		// A scripted run starts with a fresh layout, and nothing has brought a panel to the front yet.
		const ImGuiWindow* const window = ImGui::FindWindowByName(ContentBrowserPanel_T::kName);
		Check(window != nullptr && window->DockTabIsVisible, "browser: the editor starts with its tab in front");
	}
	const auto browser = std::make_shared<BrowserSmoke_T>(*this, Editor, Engine);
	if (!registry->IsWriter() && bEditFiles)
	{
		Check(
			false,
			"browser: the run is to edit files and may not: it is not the project's writer, or the project or the shaders "
			"([Render] ShaderRoot) are the engine checkout's");
	}
	else if (!registry->IsWriter())
	{
		browser->AddLooking();
	}
	else if (!browser->HasAssets())
	{
		skip("this project has not the models that the steps rename, move and copy");
	}
	else if (browser->IsFolderTaken())
	{
		Check(
			false,
			FString::Format(
				"browser: {} is there already, of a run that did not end or somebody's own; the steps make it and delete "
				"it with all that is in it, so they do not begin",
				kRunFolder));
	}
	else
	{
		std::error_code ec;
		browser->AddEditing(std::filesystem::exists(paths::GetProjectDir() / ".git", ec));
	}
	browser->Take(Sequence);
}
}
