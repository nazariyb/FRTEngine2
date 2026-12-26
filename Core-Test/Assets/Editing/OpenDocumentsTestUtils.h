#pragma once

// A project with a few weapons that are open in the editor, and the commands about them: a scratch tree with a writer, its
// document set, a selection and AssetCommands_T, all as in the editor but for the registry, which no command about an open
// document asks. A frame is what happens at the start of one of the editor's. Dev builds only.

#include <initializer_list>
#include <memory>
#include <utility>
#include <vector>

#include "Assets/Meta/AssetWriterTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSet.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"
#include "Containers/Array.h"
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
			SDiagnostic problem;
			EXPECT_NE(Documents.Open(id, path, &problem), nullptr) << problem.Message.CStr();
			Ids.push_back(id);
		}
		assets::AssetCommandsDesc_D desc;
		desc.WorkerPool = &Pool;
		desc.Documents = &Documents;
		desc.Selection = &Selection;
		Commands = std::make_unique<assets::AssetCommands_T>(desc);
		Select(0u);
	}

	virtual const assets::CMountTable* GetMounts () override { return &Tree.Mounts; }

	virtual assets::SDocumentWriteAccess GetWriteAccess (FStringView) override
	{
		return bBusy ? assets::SDocumentWriteAccess { nullptr, {}, true }
			: ReadOnlyReason.IsEmpty() ? assets::SDocumentWriteAccess { Tree.Writer.get(), {} }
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
	assets::CDocumentSet Documents;
	assets::AssetSelection_T Selection;
	std::unique_ptr<assets::AssetCommands_T> Commands;
	std::vector<assets::SAssetId> Ids;
	bool bBusy = false;             // the writer is not there yet
	bool bCheckOutOnPool = false;   // a document's first edit waits for a worker, as in the editor
	FString ReadOnlyReason;         // empty: every file can be written

private:
	static jobs::SWorkerPoolDesc MakePoolDesc ()
	{
		jobs::SWorkerPoolDesc desc;
		desc.ThreadCount = 1u;
		desc.Name = "Open Documents Test";
		return desc;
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
