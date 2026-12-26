#include "Assets/Tools/ExternalTools.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

#include "Asserts.h"
#include "Assets/Tools/BlenderTool.h"
#include "Assets/Tools/ToolBridge.h"
#include "Log/Log.h"


/**
 * CExternalTools (see ExternalTools.h): the code list, each tool's located state under one mutex, and the tools
 * themselves - Blender's CBlenderTool (Assets/Tools/BlenderTool.h) over the tool-independent bridge, or the test seam's
 * IExternalTool in its place. Both are asked the same way: GetStatus locates once (IExternalTool::Locate: a few stats and
 * small files, never a start), a Run or EnsureIdentity whose answer names another identity updates the status, and one
 * that did not succeed locates again - so a start failure (decision 18), which the tool's locate answers from then on,
 * reaches GetStatus at once. A change of availability, reason, executable, identity or script hash bumps the generation;
 * a first locate does not.
 */
namespace frt::assets
{
namespace
{
// The code list (invariant 11; decision 13): v1 has Blender alone, deterministic. Its exporter writes no date, iterates
// insertion-ordered dicts and a set of attribute names that PYTHONHASHSEED=0 pins (decision 19), and sorts objects by a
// case-insensitive natural key (io_scene_gltf2's tree.py: "Cube" and "cube", "Bolt1" and "Bolt01" tie). Ties among the objects
// of an instanced collection's child collections keep the order of a set of Blender structs, which hash by pointer, and no
// environment variable pins that: two processes can export such a file differently. --determinism-check catches it per file
// (BUILD002 and its verdict line); bDeterministic stays true, as v1's store is local only.
constexpr SExternalToolInfo ToolInfos[] = {
	{ "Blender", "BlenderExe", true },
};
}


struct CExternalTools::SImpl
{
	// One tool's located state: Status is its snapshot once bLocated.
	struct SToolState
	{
		SExternalToolInfo Info;
		bool bLocated = false;
		SToolStatus Status;
	};


	mutable std::mutex Mutex;
	SToolSettings Settings;
	std::vector<SToolState> Tools;   // the code list's, in its order, then the seam's tool when it is not one of them
	std::atomic<uint64> Generation { 0u };
	uint64 Locates = 0u;                     // locate passes (the other counters are the bridges')
	std::unique_ptr<CBlenderTool> Blender;   // the code list's Blender; never replaced, so its address is stable
#if FRT_WITH_DEV_TOOLS
	IExternalTool* TestTool = nullptr;
	std::optional<SToolLocatorRoots> LocatorRoots;
#endif

	SImpl ()
		: Blender(std::make_unique<CBlenderTool>())
	{
		ResetTools();
		PushBlenderConfig(false);
	}

	void ResetTools ()
	{
		Tools.clear();
		for (const SExternalToolInfo& info : ToolInfos)
		{
			Tools.push_back(SToolState { info, false, {} });
		}
	}

	[[nodiscard]] static bool SameName (FStringView A, FStringView B) noexcept
	{
		return SStringEqualIgnoreCase()(A, B);
	}

	// Blender's locate reads the settings and, in tests, the locator's seam (Mutex held). bRetryStart: a host's Configure or
	// Reconfigure, after which a tool that could not start is tried again (decision 18).
	void PushBlenderConfig (bool bRetryStart)
	{
		SBlenderLocateConfig config;
		config.ExplicitExe = Settings.BlenderExe;
		config.Processes = (std::max)(Settings.BlenderProcesses, 1u);
		config.IdleExitSec = Settings.IdleExitSec;
		config.TimeoutSec = Settings.TimeoutSec;
		config.DdcRoot = Settings.DdcRoot;
#if FRT_WITH_DEV_TOOLS
		if (LocatorRoots)
		{
			// Exactly the test's roots (request 9): empty ones find nothing, never the platform's.
			config.Roots = SToolSearchRoots { LocatorRoots->ProgramFiles, LocatorRoots->SteamRoot };
			config.ExeOverride = LocatorRoots->ExeOverride;
			config.PrependArguments = LocatorRoots->PrependArguments;
			config.Versions = LocatorRoots->Versions;
		}
#endif
		Blender->SetLocateConfig(std::move(config), bRetryStart);
	}

	// The test seam's tool when it is the tool named Name (dev builds), else null.
	[[nodiscard]] IExternalTool* FindTestTool (FStringView Name) const noexcept
	{
#if FRT_WITH_DEV_TOOLS
		if (TestTool != nullptr && SameName(TestTool->GetInfo().Name, Name))
		{
			return TestTool;
		}
#endif
		(void)Name;
		return nullptr;
	}

	// The tool named Name: the seam's when it is that tool, else the code list's own; null for no tool.
	[[nodiscard]] IExternalTool* FindTool (FStringView Name) const noexcept
	{
		if (IExternalTool* const tool = FindTestTool(Name))
		{
			return tool;
		}
		return SameName(Name, FStringView(Blender->GetInfo().Name)) ? Blender.get() : nullptr;
	}

	[[nodiscard]] SToolState* FindState (FStringView Name) noexcept
	{
		const auto state = std::find_if(
			Tools.begin(), Tools.end(), [Name] (const SToolState& Tool) { return SameName(Tool.Info.Name, Name); });
		return state != Tools.end() ? &*state : nullptr;
	}

	// State's status as a locate finds it now (Mutex held).
	[[nodiscard]] SToolStatus Locate (const SToolState& State)
	{
		++Locates;
		SToolStatus status;
		status.Info = State.Info;
		status.ProcessLimit = SameName(State.Info.Name, "Blender") ? (std::max)(Settings.BlenderProcesses, 1u) : 1u;
		IExternalTool* const tool = FindTool(State.Info.Name);
		if (tool == nullptr)
		{
			status.Reason = FString::Format("no external tool is named '{}'", State.Info.Name);
			return status;
		}
		SToolIdentity identity;
		FString reason;
		status.bAvailable = tool->Locate(identity, reason);
		status.Exe = identity.Exe;
		status.ScriptHash = identity.ScriptHash;   // whatever the answer (IExternalTool::Locate)
		status.Reason = status.bAvailable ? FString() : std::move(reason);
		if (status.bAvailable && !identity.Version.IsEmpty())
		{
			status.Identity = std::move(identity);
		}
		return status;
	}

	// Status becomes State's snapshot (Mutex held). A first locate changes nothing; after that a change of availability,
	// reason, executable, identity or script hash bumps the generation.
	void Publish (SToolState& State, SToolStatus Status)
	{
		const bool bChanged = State.bLocated
			&& (Status.bAvailable != State.Status.bAvailable || Status.Reason != State.Status.Reason
				|| Status.Exe != State.Status.Exe || Status.Identity != State.Status.Identity
				|| Status.ScriptHash != State.Status.ScriptHash);
		Status.Generation = bChanged ? Generation.fetch_add(1u, std::memory_order_acq_rel) + 1u
			: State.bLocated ? State.Status.Generation
			: Generation.load(std::memory_order_acquire);
		State.Status = std::move(Status);
		State.bLocated = true;
	}

	// Every tool located before is located again now (Mutex held): Reconfigure and a changed seam.
	void Relocate ()
	{
		for (SToolState& state : Tools)
		{
			if (state.bLocated)
			{
				Publish(state, Locate(state));
			}
		}
	}

	// Whether Identity, which a process of Tool reported, may become the status's (Mutex held): the seam's always (S0's
	// seam); the code list's tool's only when it names the executable the status located - a request of an executable a
	// Reconfigure replaced while it ran says nothing of the new one (decision 38).
	[[nodiscard]] bool IsCurrentIdentity (
		FStringView Name,
		const IExternalTool* Tool,
		const SToolState& State,
		const SToolIdentity& Identity) const
	{
		return FindTestTool(Name) == Tool || Identity.Exe == State.Status.Exe;
	}

	// After Tool answered Result (Mutex held): another identity than the status's updates it; a Run that did not succeed
	// locates again, so a start failure the tool now answers reaches the status.
	void AfterRun (FStringView Name, const IExternalTool* Tool, EBuildResult Result, const SToolIdentity& Identity)
	{
		SToolState* const state = FindState(Name);
		if (state == nullptr || !state->bLocated || FindTool(Name) != Tool)
		{
			return;   // never located, or the seam changed meanwhile
		}
		if (Result != EBuildResult::Ok && Result != EBuildResult::Cancelled)
		{
			Publish(*state, Locate(*state));
		}
		else if (!Identity.Version.IsEmpty() && state->Status.bAvailable && state->Status.Identity != Identity
			&& IsCurrentIdentity(Name, Tool, *state, Identity))
		{
			SToolStatus next = state->Status;
			next.Identity = Identity;
			next.Exe = Identity.Exe;
			next.ScriptHash = Identity.ScriptHash;
			Publish(*state, std::move(next));
		}
	}

#if FRT_WITH_DEV_TOOLS
	// The seam's tool has a state of its own when the code list does not name it (Mutex held).
	void AddTestToolState ()
	{
		if (TestTool != nullptr && FindState(TestTool->GetInfo().Name) == nullptr)
		{
			Tools.push_back(SToolState { TestTool->GetInfo(), false, {} });
		}
	}

	// The seam's own state goes when it is not one of the code list's (Mutex held).
	void RemoveTestToolState () { Tools.resize(std::size(ToolInfos)); }
#endif
};


CExternalTools::CExternalTools ()
	: Impl(std::make_unique<SImpl>())
{}

// Never joins or waits (see the class comment): a bridge that was not shut down leaves its processes to their jobs.
CExternalTools::~CExternalTools () = default;

CExternalTools& CExternalTools::Get ()
{
	static CExternalTools tools;
	return tools;
}

std::span<const SExternalToolInfo> CExternalTools::GetToolInfos () noexcept
{
	return ToolInfos;
}

void CExternalTools::Configure (const SToolSettings& Settings)
{
	const std::lock_guard lock(Impl->Mutex);
	Impl->Settings = Settings;
	Impl->PushBlenderConfig(true);
}

void CExternalTools::Reconfigure (const SToolSettings& Settings)
{
	const std::lock_guard lock(Impl->Mutex);
	Impl->Settings = Settings;
	Impl->PushBlenderConfig(true);
	Impl->Relocate();
}

SToolStatus CExternalTools::GetStatus (FStringView Name)
{
	const std::lock_guard lock(Impl->Mutex);
	SImpl::SToolState* const state = Impl->FindState(Name);
	if (state == nullptr)
	{
		SToolStatus unknown;
		unknown.Reason = FString::Format("no external tool is named '{}'", Name);
		unknown.Generation = Impl->Generation.load(std::memory_order_acquire);
		return unknown;
	}
	if (!state->bLocated)
	{
		Impl->Publish(*state, Impl->Locate(*state));
	}
	return state->Status;
}

uint64 CExternalTools::GetGeneration () const noexcept
{
	return Impl->Generation.load(std::memory_order_acquire);
}

std::optional<SToolIdentity> CExternalTools::EnsureIdentity (FStringView Name)
{
	const SToolStatus status = GetStatus(Name);
	if (!status.bAvailable)
	{
		return std::nullopt;
	}
	if (status.Identity.has_value())
	{
		return status.Identity;
	}
	IExternalTool* tool = nullptr;
	bool bSeam = false;
	{
		const std::lock_guard lock(Impl->Mutex);
		tool = Impl->FindTool(Name);
		bSeam = tool != nullptr && tool == Impl->FindTestTool(Name);
	}
	if (tool == nullptr)
	{
		return std::nullopt;
	}
	SToolIdentity identity;
	FString reason;
	const bool bStarted = tool->EnsureIdentity(identity, reason);
	const std::lock_guard lock(Impl->Mutex);
	SImpl::SToolState* const state = Impl->FindState(Name);
	if (state == nullptr || Impl->FindTool(Name) != tool)
	{
		return bStarted ? std::optional<SToolIdentity>(std::move(identity)) : std::nullopt;   // the seam changed meanwhile
	}
	if (bStarted && !Impl->IsCurrentIdentity(Name, tool, *state, identity))
	{
		return identity;   // a process of an executable a Reconfigure replaced meanwhile: true, but not the status's
	}
	if (bStarted)
	{
		SToolStatus next = state->Status;
		next.Identity = identity;
		next.Exe = identity.Exe;
		next.ScriptHash = identity.ScriptHash;
		Impl->Publish(*state, std::move(next));
		return identity;
	}
	if (bSeam)
	{
		// The seam's tool could not say: it is unavailable with its reason, as S0's stub answered.
		SToolStatus next = state->Status;
		next.bAvailable = false;
		next.Reason = std::move(reason);
		Impl->Publish(*state, std::move(next));
	}
	else
	{
		// The bridge's start failure is its locate's answer from now on; an abort's is not one (the tool stays available).
		// A reason the status does not carry - the tool stays available: no scratch directory, a busy bridge - goes to the
		// log, so the caller's IMP010, which only the status can word, is not the only trace of it.
		SToolStatus next = Impl->Locate(*state);
		if (next.bAvailable && !reason.IsEmpty())
		{
			log::Warning(log::Assets, "{}'s identity could not be had: {}", state->Info.Name, reason);
		}
		Impl->Publish(*state, std::move(next));
	}
	return std::nullopt;
}

EBuildResult CExternalTools::Run (const SToolRequest& Request, SToolResult& Out)
{
	IExternalTool* tool = nullptr;
	bool bSeam = false;
	{
		const std::lock_guard lock(Impl->Mutex);
		tool = Impl->FindTool(Request.Tool);
		bSeam = tool != nullptr && tool == Impl->FindTestTool(Request.Tool);
	}
	if (tool == nullptr)
	{
		Out = SToolResult {};
		Out.Log = DescribeToolUnavailable(GetStatus(Request.Tool));
		return EBuildResult::Failed;
	}
	if (!bSeam)
	{
		// A tool of the code list runs only once located available: a queued request after a start failure fails fast with
		// the IMP010 text (decision 18). The seam's tool is asked as it is (S0's seam).
		const SToolStatus status = GetStatus(Request.Tool);
		if (!status.bAvailable)
		{
			Out = SToolResult {};
			Out.Log = DescribeToolUnavailable(status);
			return EBuildResult::Failed;
		}
	}
	const EBuildResult result = tool->Run(Request, Out);
	const std::lock_guard lock(Impl->Mutex);
	Impl->AfterRun(Request.Tool, tool, result, Out.Identity);
	return result;
}

void CExternalTools::AbortRunning ()
{
	IExternalTool* tool = nullptr;
	{
		const std::lock_guard lock(Impl->Mutex);
#if FRT_WITH_DEV_TOOLS
		tool = Impl->TestTool;
#endif
	}
	if (tool != nullptr)
	{
		tool->Abort();
	}
	Impl->Blender->Abort();
}

void CExternalTools::Shutdown ()
{
	IExternalTool* tool = nullptr;
	{
		const std::lock_guard lock(Impl->Mutex);
#if FRT_WITH_DEV_TOOLS
		tool = Impl->TestTool;
#endif
	}
	if (tool != nullptr)
	{
		tool->Abort();
		tool->Shutdown();
	}
	Impl->Blender->Shutdown();
}

SExternalToolCounters CExternalTools::GetCounters () const
{
	SExternalToolCounters counters = Impl->Blender->GetBridge().GetCounters();
	const std::lock_guard lock(Impl->Mutex);
	counters.Locates = Impl->Locates;
	return counters;
}

#if FRT_WITH_DEV_TOOLS
void CExternalTools::SetToolForTest (IExternalTool* Tool)
{
	const std::lock_guard lock(Impl->Mutex);
	if (Impl->TestTool != nullptr && Tool != nullptr
		&& SImpl::SameName(Impl->TestTool->GetInfo().Name, Tool->GetInfo().Name))
	{
		Impl->TestTool = Tool;   // the same tool's stand-in: its state stays, located again below
	}
	else
	{
		Impl->RemoveTestToolState();
		Impl->TestTool = Tool;
		Impl->AddTestToolState();
	}
	Impl->Relocate();
}

void CExternalTools::SetLocatorRootsForTest (std::optional<SToolLocatorRoots> Roots)
{
	const std::lock_guard lock(Impl->Mutex);
	Impl->LocatorRoots = std::move(Roots);
	Impl->PushBlenderConfig(true);
	Impl->Relocate();   // a tool located before is located again in the new roots, as S0's seam did
}

uint32 CExternalTools::KillProcessesForTest ()
{
	return Impl->Blender->GetBridge().KillProcesses();
}

void CExternalTools::ResetForTest ()
{
	Shutdown();
	ResetToolBridgeTestHooks();
	const std::lock_guard lock(Impl->Mutex);
	Impl->TestTool = nullptr;
	Impl->LocatorRoots.reset();
	Impl->Settings = SToolSettings {};
	Impl->ResetTools();
	Impl->Locates = 0u;
	Impl->Blender->GetBridge().ResetCounters();
	Impl->PushBlenderConfig(true);
	Impl->Generation.fetch_add(1u, std::memory_order_acq_rel);
}
#endif


FString DescribeToolUnavailable (const SToolStatus& Status)
{
	if (Status.bAvailable)
	{
		return FString();
	}
	if (!Status.Reason.IsEmpty())
	{
		return Status.Reason;
	}
	if (FStringView(Status.Info.Name).IsEmpty())
	{
		return FString("the external tool is not available");
	}
	return FString::Format(
		"{} not found: set `[Tools] {}=` in `Local/UserSettings.ini`", Status.Info.Name, Status.Info.ExeSetting);
}
}
