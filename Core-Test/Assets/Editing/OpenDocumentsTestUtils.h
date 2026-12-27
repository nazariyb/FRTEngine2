#pragma once

// A project with a few weapons that are open in the editor, and the commands about them: a scratch tree, its registry with a
// lifecycle whose queue writes, a document set, a selection and AssetCommands_T, all as in the editor. A frame is what
// happens at the start of one of the editor's, and lasts until the operations are through. Dev builds only.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "Assets/Meta/AssetWriterTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSet.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Containers/Array.h"
#include "Assets/Registry/RegistryView.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Jobs/WorkerPool.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TypeDesc.h"
#include "Reflect/TypeRegistry.h"


namespace frt::test::documents
{
struct Weapon_D
{
	int32 Damage = 1;
	float Range = 2.5f;
	FString Name;
	TArray<int32> Levels;
};
}


FRT_DECLARE_TYPE(frt::test::documents::Weapon_D, "DocumentsTest.Weapon");


#if FRT_WITH_DEV_TOOLS
namespace frt::test::documents
{
// While it is true the queue works at somebody else's operation, and what comes after it waits.
class BusyQueue_T
{
public:
	~BusyQueue_T () { Release(); }

	BusyQueue_T& operator= (bool bBusy)
	{
		Release();
		if (bBusy)
		{
			Held = std::make_shared<Held_T>();
			assets::AssetOpRequest_D request;
			request.Mount = assets::ProjectMountId;
			request.Make = [held = Held] (
				const assets::CAssetWriter&,
				const assets::CRegistryView&,
				assets::SAssetOp&,
				std::vector<SDiagnostic>&)
			{
				held->bBegun.store(true);
				while (!held->bReleased.load())
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				return false;
			};
			(void)Repairs->SubmitOp(std::move(request));
			EXPECT_TRUE(Repairs->WaitForOps([this] { return Held->bBegun.load(); }, 60.0));
		}
		return *this;
	}

	[[nodiscard]] operator bool () const { return Held != nullptr; }

	assets::CAssetRepairs* Repairs = nullptr;

private:
	struct Held_T
	{
		std::atomic<bool> bBegun = false;
		std::atomic<bool> bReleased = false;
	};


	void Release ()
	{
		if (Held != nullptr)
		{
			Held->bReleased.store(true);
			Held.reset();
		}
	}

	std::shared_ptr<Held_T> Held;
};


class OpenDocuments_T final : public assets::IDataDocumentHost
{
public:
	// One weapon for each of Names: /Project/Зброя/<name>.frt with a Damage of 10.
	OpenDocuments_T (FStringView TreeName, std::initializer_list<FStringView> Names)
		: Tree(TreeName)
		, Types({ test::TypeDescOf<Weapon_D>() })
		, Pool(MakePoolDesc())
		, Documents(this)
	{
		EXPECT_TRUE(Types.IsRegistered());
		for (const FStringView name : Names)
		{
			const FString path = FString::Format("/Project/Зброя/{}.frt", name);
			assets::SAssetId id;
			id.Guid.Bytes[0] = 0x5e;
			id.Guid.Bytes[15] = static_cast<uint8>(Ids.size() + 1u);
			Tree.Write(path, "$type: DocumentsTest.Weapon\nDamage: 10\n");
			Tree.Write(FString::Format("{}.meta", path), test::meta::MakeMetaText(id.Guid));
			Ids.push_back(id);
		}
		std::error_code ec;
		std::filesystem::create_directories(Tree.Tree / "Кошик", ec);
		Tree.Vcs.SetTrashFolder(Tree.Tree / "Кошик");
		StartRegistry();
		for (const assets::SAssetId& id : Ids)
		{
			SDiagnostic problem;
			EXPECT_NE(Documents.Open(id, GetPath(id), &problem), nullptr) << problem.Message.CStr();
		}
		assets::AssetCommandsDesc_D desc;
		desc.Registry = Registry.get();
		desc.WorkerPool = &Pool;
		desc.Repairs = Registry->GetRepairs();
		desc.Documents = &Documents;
		desc.Selection = &Selection;
		desc.OpenFile = [this] (const std::filesystem::path& File)
		{
			OpenedFiles.push_back(FString::FromPath(File.filename()));
			return true;
		};
		Commands = std::make_unique<assets::AssetCommands_T>(desc);
		Select(0u);
	}

	~OpenDocuments_T ()
	{
		bBusy = false;
		Commands.reset();
		Documents.ShutDown();
		Registry->ShutDown();
	}

	virtual const assets::CMountTable* GetMounts () override { return &Tree.Mounts; }

	virtual assets::SDocumentWriteAccess GetWriteAccess (FStringView) override
	{
		return bBusy ? assets::SDocumentWriteAccess { nullptr, {}, true }
			: ReadOnlyReason.IsEmpty()
				? assets::SDocumentWriteAccess { Registry->GetRepairs()->GetWriterOf(assets::ProjectMountId), {} }
			: assets::SDocumentWriteAccess { nullptr, ReadOnlyReason };
	}

	virtual jobs::CWorkerPool* GetWorkerPool () override { return bCheckOutOnPool ? &Pool : nullptr; }

	[[nodiscard]] assets::CDataDocument& Get (uint32 Index) const { return *Documents.Find(Ids[Index]); }

	void Select (uint32 Index)
	{
		Selection.Select({ assets::SelectionEntry_D { Ids[Index], {} } });
		(void)Selection.ApplyPending();
	}

	// The commands take what became of the last frame's requests, then the documents this frame's: CEditor's order.
	void BeginFrame ()
	{
		if (!bBusy)
		{
			EXPECT_TRUE(Registry->GetRepairs()->WaitForOps(60.0));
		}
		Commands->Pump();
		(void)Documents.ApplyPending();
	}

	[[nodiscard]] static assets::SAssetCommand MakeEdit (
		const assets::SAssetId& Asset,
		FStringView Path,
		FStringView Value)
	{
		assets::SAssetCommand command;
		command.Target = Asset;
		command.Edit.FieldPath = FString(Path);
		EXPECT_TRUE(reflect::ParseYaml(Value, command.Edit.Value));
		return command;
	}

	// Sets the Damage of one, and waits until its document has it.
	void SetDamage (uint32 Index, FStringView Value)
	{
		const uint64 ticket = Commands->Submit(MakeEdit(Ids[Index], "Damage", Value));
		const assets::AssetCommandOutcome_D outcome = Commands->WaitFor(ticket);
		EXPECT_EQ(outcome.State, assets::AssetCommandState_E::Applied) << outcome.Text.CStr();
	}

	[[nodiscard]] uint64 Save (std::initializer_list<uint32> Indices)
	{
		assets::SAssetCommand command;
		command.Kind = assets::AssetCommandKind_E::Save;
		for (const uint32 index : Indices)
		{
			command.Items.push_back({ .Asset = Ids[index] });
		}
		return Commands->Submit(std::move(command));
	}

	// "24", as the open document has it.
	[[nodiscard]] FString GetDamage (uint32 Index) const { return FindDamage(GetText(Index)); }

	[[nodiscard]] FString GetDamageOnDisk (uint32 Index) const
	{
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Tree.Abs(Get(Index).GetMountPath()));
		return bytes.has_value()
			? FindDamage(FString(
				FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size()))))
			: FString("no file");
	}

	// Another program writes the file.
	void ChangeOnDisk (uint32 Index, FStringView Damage) const
	{
		Tree.Write(Get(Index).GetMountPath(), FString::Format("$type: DocumentsTest.Weapon\nDamage: {}\n", Damage));
	}

	test::meta::CWriterTree Tree;
	test::CScopedTestTypes Types;
	jobs::CWorkerPool Pool;
	assets::SLifecycleDesc Lifecycle;
	std::unique_ptr<assets::CAssetRegistry> Registry;
	assets::CDocumentSet Documents;
	assets::AssetSelection_T Selection;
	std::unique_ptr<assets::AssetCommands_T> Commands;
	std::vector<assets::SAssetId> Ids;
	std::vector<FString> OpenedFiles;   // with another program, which nobody started
	BusyQueue_T bBusy;                  // and a document's first edit finds no writer yet
	bool bCheckOutOnPool = false;       // a document's first edit waits for a worker, as in the editor
	FString ReadOnlyReason;             // empty: every file can be written

private:
	static jobs::SWorkerPoolDesc MakePoolDesc ()
	{
		jobs::SWorkerPoolDesc desc;
		desc.ThreadCount = 2u;   // one may be busy
		desc.Name = "Open Documents Test";
		return desc;
	}

	void StartRegistry ()
	{
		Tree.Writer.reset();   // the lifecycle has the one that writes
		Lifecycle.Providers = { { assets::ProjectMountId, &Tree.Vcs } };
		Lifecycle.ProjectSalt = "Documents";
		Lifecycle.bRepairs = true;
		assets::SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const assets::CMountTable>(Tree.Mounts);
		desc.Pool = &Pool;
		desc.bWriter = true;
		desc.bLoadSnapshots = false;
		desc.bSnapshotAtShutDown = false;
		desc.Lifecycle = &Lifecycle;
		Registry = std::make_unique<assets::CAssetRegistry>(desc);
		Registry->Start();
		EXPECT_TRUE(
			Registry->WaitForInitialScan(60.0) && Registry->GetRepairs()->Settle(assets::GetLifecycleNowMs(), 60.0));
		bBusy.Repairs = Registry->GetRepairs();
	}

	[[nodiscard]] FString GetPath (const assets::SAssetId& Asset) const
	{
		const std::shared_ptr<const assets::CRegistryView> view = Registry->Acquire();
		const std::optional<assets::SRecordId> record = view->Find(Asset);
		assets::SAssetData data;
		EXPECT_TRUE(record.has_value() && view->GetRecord(*record, data));
		return data.MountPath;
	}

	[[nodiscard]] FString GetText (uint32 Index) const
	{
		FString text;
		EXPECT_TRUE(Get(Index).Emit(text));
		return text;
	}

	[[nodiscard]] static FString FindDamage (const FString& Text)
	{
		const SStringSplit split = Text.View().SplitFirst("Damage: ");
		return split.bFound ? FString(split.Right.SplitFirst('\n').Left) : FString();
	}
};
}
#endif
