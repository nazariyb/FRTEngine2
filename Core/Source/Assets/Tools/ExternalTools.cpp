#include "Assets/Tools/ExternalTools.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

#include "Asserts.h"


/**
 * The stub of CExternalTools (M9c's stage 0): the code list, DescribeToolUnavailable, the dev seam SetToolForTest and
 * ResetForTest are complete; locating, the bridge, the identity cache and the counters arrive with piece T, which replaces
 * the rest of this file. Until then every tool of the code list answers unavailable ("external tools arrive with piece T"),
 * and a tool a test sets through the seam is located, asked and run through its own IExternalTool.
 */
namespace frt::assets
{
namespace
{
// The code list (invariant 11; decision 13): v1 has Blender alone. Its exporter writes no date, sorts objects by name and
// iterates insertion-ordered dicts, and the one set it iterates is pinned by PYTHONHASHSEED=0 (decision 19): deterministic.
constexpr SExternalToolInfo ToolInfos[] = {
	{ "Blender", "BlenderExe", true },
};

constexpr FStringLiteral NotYetReason = "external tools arrive with piece T";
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
	std::vector<SToolState> Tools;              // the code list's, in its order, then the seam's tool when it is not one of them
	std::atomic<uint64> Generation { 0u };
	SExternalToolCounters Counters;
#if FRT_WITH_DEV_TOOLS
	IExternalTool* TestTool = nullptr;
	std::optional<SToolLocatorRoots> LocatorRoots;
#endif

	SImpl ()
	{
		ResetTools();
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

	[[nodiscard]] SToolState* FindState (FStringView Name) noexcept
	{
		const auto state = std::find_if(Tools.begin(), Tools.end(), [Name] (const SToolState& Tool) { return SameName(Tool.Info.Name, Name); });
		return state != Tools.end() ? &*state : nullptr;
	}

	// State's status as a locate finds it now (Mutex held): through the seam's tool, else the stub's answer.
	[[nodiscard]] SToolStatus Locate (const SToolState& State)
	{
		SToolStatus status;
		status.Info = State.Info;
		status.ProcessLimit = SameName(State.Info.Name, "Blender") ? (std::max)(Settings.BlenderProcesses, 1u) : 1u;
		if (IExternalTool* const tool = FindTestTool(State.Info.Name))
		{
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
		status.Reason = FString(NotYetReason);
		return status;
	}

	// Status becomes State's snapshot (Mutex held). A first locate changes nothing; after that a change of availability,
	// reason, identity or script hash bumps the generation.
	void Publish (SToolState& State, SToolStatus Status)
	{
		const bool bChanged = State.bLocated && (Status.bAvailable != State.Status.bAvailable || Status.Reason != State.Status.Reason
			|| Status.Exe != State.Status.Exe || Status.Identity != State.Status.Identity || Status.ScriptHash != State.Status.ScriptHash);
		Status.Generation = bChanged ? Generation.fetch_add(1u, std::memory_order_acq_rel) + 1u
			: State.bLocated ? State.Status.Generation : Generation.load(std::memory_order_acquire);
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
	void RemoveTestToolState ()
	{
		Tools.resize(std::size(ToolInfos));
	}
#endif
};


CExternalTools::CExternalTools ()
	: Impl(std::make_unique<SImpl>())
{
}

// Never joins or waits (see the class comment): the stub runs no process.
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
}

void CExternalTools::Reconfigure (const SToolSettings& Settings)
{
	const std::lock_guard lock(Impl->Mutex);
	Impl->Settings = Settings;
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
	{
		const std::lock_guard lock(Impl->Mutex);
		tool = Impl->FindTestTool(Name);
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
	if (state == nullptr || Impl->FindTestTool(Name) != tool)
	{
		return bStarted ? std::optional<SToolIdentity>(std::move(identity)) : std::nullopt;   // the seam changed meanwhile
	}
	SToolStatus next = state->Status;
	if (bStarted)
	{
		next.Identity = identity;
		next.Exe = identity.Exe;
	}
	else
	{
		next.bAvailable = false;
		next.Reason = std::move(reason);
	}
	Impl->Publish(*state, std::move(next));
	return bStarted ? std::optional<SToolIdentity>(std::move(identity)) : std::nullopt;
}

EBuildResult CExternalTools::Run (const SToolRequest& Request, SToolResult& Out)
{
	IExternalTool* tool = nullptr;
	{
		const std::lock_guard lock(Impl->Mutex);
		tool = Impl->FindTestTool(Request.Tool);
	}
	if (tool == nullptr)
	{
		const SToolStatus status = GetStatus(Request.Tool);
		Out.Log = status.bAvailable ? FString(NotYetReason) : DescribeToolUnavailable(status);
		return EBuildResult::Failed;
	}
	const EBuildResult result = tool->Run(Request, Out);
	const std::lock_guard lock(Impl->Mutex);
	SImpl::SToolState* const state = Impl->FindState(Request.Tool);
	if (state == nullptr || !state->bLocated || Impl->FindTestTool(Request.Tool) != tool)
	{
		return result;
	}
	if (result != EBuildResult::Ok && result != EBuildResult::Cancelled)
	{
		// A fake's start failure answers unavailable from now on: it reaches GetStatus as the bridge's would.
		Impl->Publish(*state, Impl->Locate(*state));
	}
	else if (!Out.Identity.Version.IsEmpty() && state->Status.bAvailable && state->Status.Identity != Out.Identity)
	{
		SToolStatus next = state->Status;
		next.Identity = Out.Identity;
		next.Exe = Out.Identity.Exe;
		Impl->Publish(*state, std::move(next));
	}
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
}

SExternalToolCounters CExternalTools::GetCounters () const
{
	const std::lock_guard lock(Impl->Mutex);
	return Impl->Counters;
}

#if FRT_WITH_DEV_TOOLS
void CExternalTools::SetToolForTest (IExternalTool* Tool)
{
	const std::lock_guard lock(Impl->Mutex);
	if (Impl->TestTool != nullptr && Tool != nullptr && SImpl::SameName(Impl->TestTool->GetInfo().Name, Tool->GetInfo().Name))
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
	Impl->Relocate();
}

uint32 CExternalTools::KillProcessesForTest ()
{
	return 0u;   // the stub runs no process
}

void CExternalTools::ResetForTest ()
{
	Shutdown();
	const std::lock_guard lock(Impl->Mutex);
	Impl->TestTool = nullptr;
	Impl->LocatorRoots.reset();
	Impl->Settings = SToolSettings {};
	Impl->ResetTools();
	Impl->Counters = SExternalToolCounters {};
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
	return FString::Format("{} not found: set `[Tools] {}=` in `Local/UserSettings.ini`", Status.Info.Name, Status.Info.ExeSetting);
}
}
