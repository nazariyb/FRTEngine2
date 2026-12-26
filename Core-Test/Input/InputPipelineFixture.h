#pragma once

// A scratch project of input documents for the tests that follow them through the engine: the registry over it, validation,
// the build service with a DDC of its own (never the machine's) and what a runtime loads through (InputDocumentsTest,
// CookInputTest).

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Input/FlyInputFiles.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/DataAssetType.h"
#include "Input/InputActionData.h"
#include "Input/InputMapEvaluator.h"
#include "Input/InputSystem.h"
#include "Input/PlatformInput.h"
#include "Jobs/WorkerPool.h"
#include "Platform/IoBackend.h"


namespace frt::test
{
// Its files have a meta each. The registry comes with Scan, the build service with StartService.
class CInputPipeline
{
public:
	explicit CInputPipeline (FStringView Name)
		: Tree(Name)
		, Pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u, .Name = "Input Documents Test" })
	{
		Tree.WriteEngineRules("FormatVersion: 1\n");
		Tree.WriteProjectRules("FormatVersion: 1\n");
	}

	~CInputPipeline ()
	{
		StopService();
		if (Registry)
		{
			Registry->ShutDown();
		}
	}

	CInputPipeline (const CInputPipeline&) = delete;
	CInputPipeline& operator= (const CInputPipeline&) = delete;

	void Write (FStringView Relative, FStringView Text, FStringView Guid) const
	{
		Tree.WriteProjectContent(Relative, Text);
		Tree.WriteProjectContent(
			FString::Format("{}.meta", Relative).View(), FString::Format("FormatVersion: 1\nGuid: {}\n", Guid).View());
	}

	void WriteFlyInput () const
	{
		for (const flyinput::SFlyInputFile& action : flyinput::Actions)
		{
			Write(FString::Format("Input/{}.frt", action.Name), action.Document, action.Guid);
		}
		Write(FString::Format("Input/{}.frt", flyinput::Map.Name), flyinput::Map.Document, flyinput::Map.Guid);
	}

	const assets::CRegistryView& Scan ()
	{
		assets::SAssetRegistryDesc desc;
		Mounts = std::make_shared<const assets::CMountTable>(Tree.Resolve());
		desc.Mounts = Mounts;
		desc.Pool = &Pool;
		Registry = std::make_unique<assets::CAssetRegistry>(std::move(desc));
		Registry->Start();
		EXPECT_TRUE(Registry->WaitForInitialScan(60.0));
		Settle();
		return Registry->Live();
	}

	void Settle ()
	{
		EXPECT_TRUE(WaitUntil([this]
		{
			Pool.PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60)));
	}

	void Rescan (FStringView MountPath)
	{
		const std::vector<FString> paths { FString(MountPath) };
		EXPECT_TRUE(Registry->ScanPathsSynchronous(paths, 60.0));
		Settle();
	}

	// The paths a query finds, sorted.
	[[nodiscard]] std::vector<FString> Query (FStringView Text) const
	{
		const assets::CRegistryView& view = Registry->Live();
		std::vector<assets::SRecordId> records;
		SDiagnostic error;
		EXPECT_TRUE(view.RunText(Text, records, &error).has_value())
			<< FString(Text).CStr() << ": " << error.Message.CStr();
		std::vector<FString> paths;
		for (const assets::SRecordId record : records)
		{
			assets::SAssetData data;
			EXPECT_TRUE(view.GetRecord(record, data));
			paths.emplace_back(data.MountPath);
		}
		std::sort(paths.begin(), paths.end());
		return paths;
	}

	// The validation's DATA010 results, over the whole project or limited to Paths.
	[[nodiscard]] std::vector<SDiagnostic> ValidateKinds (
		std::optional<std::vector<FString>> Paths = std::nullopt,
		bool bQuick = false) const
	{
		return ValidateFor(assets::Data010, std::move(Paths), bQuick);
	}

	// The validation's results of one code.
	[[nodiscard]] std::vector<SDiagnostic> ValidateFor (
		uint32 Code,
		std::optional<std::vector<FString>> Paths = std::nullopt,
		bool bQuick = false) const
	{
		assets::SValidateOptions options;
		options.Mounts = Mounts.get();
		options.Scope = { assets::ProjectMountId };
		options.Paths = std::move(Paths);
		options.bQuick = bQuick;
		std::vector<SDiagnostic> problems;
		assets::RunValidation(Registry->Live(), options, problems);
		std::erase_if(problems, [Code] (const SDiagnostic& Problem) { return Problem.Code != Code; });
		return problems;
	}

	[[nodiscard]] assets::SAssetId64 IdOf (FStringView MountPath) const
	{
		const assets::CRegistryView& view = Registry->Live();
		assets::SAssetData data;
		const std::optional<assets::SRecordId> record = view.FindByPath(MountPath);
		EXPECT_TRUE(record.has_value() && view.GetRecord(*record, data))
			<< FString(MountPath).CStr() << " has no record";
		return data.Id64;
	}

	void StartService ()
	{
		FString error;
		if (!Source)
		{
			ASSERT_TRUE(Ddc.Open(Tree.Tree.Root / FStringView("Кеш DDC 缓存").ToPath(), &error)) << error.CStr();
			Source = std::make_unique<assets::CDdcChunkSource>(Ddc.GetRoot());
			Backend = platform::CreateBlockingIoBackend();
			Dispatcher = std::make_unique<assets::CIoDispatcher>(*Backend, *Source, Pool, &Heap);
		}
		assets::SBuildServiceDesc desc;
		desc.Ddc = &Ddc;
		desc.Registry = Registry.get();
		desc.Pool = &Pool;
		desc.ChunkSource = Source.get();
		desc.Dispatcher = Dispatcher.get();
		desc.Heap = &Heap;
		desc.StateRoot = Tree.Tree.ProjectDir();
		desc.bWriter = true;
		Service = assets::CreateBuildService(desc, &error);
		ASSERT_NE(Service, nullptr) << error.CStr();
	}

	void StopService ()
	{
		Service.reset();
		if (Dispatcher)
		{
			Dispatcher->DrainForBarrier();
			(void)Dispatcher->DrainCompletions([] (assets::SIoGroupResult&) {});
		}
		Pool.CancelAllAndDrain();
	}

	// Id built, or found built. Its failure's text otherwise.
	[[nodiscard]] FString Build (assets::SAssetId64 Id)
	{
		(void)Service->Ensure(Id, assets::EBuildPriority::Background);
		(void)Service->PumpUntil([this] { return Service->IsIdle(); }, 60.0);
		FString why;
		if (Service->Ensure(Id, assets::EBuildPriority::Background) != assets::EEnsureResult::Ready)
		{
			(void)Service->GetFailure(Id, why);
			why = why.IsEmpty() ? FString("not ready") : why;
		}
		return why;
	}


	struct SKeyResult
	{
		bool bLoaded = false;   // the map, with every action it names
		uint32 Actions = 0u;
		input::SInputActionState State;
	};


	/**
	 * What a host makes of a key: a manager over Catalog, Io and Builds (null: a cooked host) loads the map a game names
	 * InputMap:<Map>, and an evaluator reads the frame in which Key goes down. Action's state in it.
	 */
	[[nodiscard]] SKeyResult PressKeyThroughMap (
		assets::ICatalog& Catalog,
		assets::CIoDispatcher& Io,
		assets::IBuildProvider* Builds,
		FStringView Map,
		input::KeyCode Key,
		FStringView Action)
	{
		SKeyResult result;
		assets::CSlotTable table { 1024u };
		table.StartUp();
		{
			assets::SStreamableDesc desc;
			desc.Catalog = &Catalog;
			desc.Dispatcher = &Io;
			desc.BuildProvider = Builds;
			desc.WorkerPool = &Pool;
			desc.Heap = &Heap;
			assets::CStreamableManager manager(desc);
			assets::SetDataTypesPool(&assets::GetCpuDataPool(manager));   // as the asset stage does
			const std::optional<assets::SAssetId64> id = Catalog.ResolvePrimary("InputMap", Map);
			EXPECT_TRUE(id.has_value()) << "no InputMap:" << FString(Map).CStr();
			if (id)
			{
				const assets::SLoadingPhaseScope phase = manager.BeginLoadingPhase("the input map");
				input::CInputMapEvaluator evaluator(
					manager.LoadNow(assets::TSoftAssetRef<input::SInputActionMapData> { *id }));
				input::CInputSystem device;
				device.Clear();
				device.SetDefaultWindow(7u);
				input::SKeyboardEventData event;
				event.Header.Window = 7u;
				event.Key = Key;
				event.Action = input::EInputAction::Pressed;
				input::CPlatformInputQueue::Enqueue(event);
				device.Update(1.0f / 60.0f);
				evaluator.Evaluate(&device);
				const input::SInputActionState* const state = evaluator.FindActionState(Action);
				EXPECT_NE(state, nullptr) << FString(Action).CStr();
				result.bLoaded = evaluator.GetMap().IsReady();
				result.Actions = static_cast<uint32>(evaluator.GetActionStates().size());
				result.State = state != nullptr ? *state : input::SInputActionState {};
				device.Clear();
			}
			(void)CStreamableTestAccess::Engine(manager).UnloadAll();
			Io.DrainForBarrier();
			(void)Io.DrainCompletions([] (assets::SIoGroupResult&) {});
			Pool.CancelAllAndDrain();
		}
		(void)Io.DrainCompletions([] (assets::SIoGroupResult&) {});
		assets::SetDataTypesPool(nullptr);
		EXPECT_EQ(table.ShutDown(), 0u) << "a slot is left";
		return result;
	}

	rules::CRulesTree Tree;
	jobs::CWorkerPool Pool;
	std::shared_ptr<const assets::CMountTable> Mounts;
	std::unique_ptr<assets::CAssetRegistry> Registry;
	assets::CAssetHeap Heap;
	assets::CDerivedDataCache Ddc;
	std::unique_ptr<assets::CDdcChunkSource> Source;
	std::unique_ptr<platform::IIoBackend> Backend;
	std::unique_ptr<assets::CIoDispatcher> Dispatcher;
	std::unique_ptr<assets::CBuildService> Service;
};
}
