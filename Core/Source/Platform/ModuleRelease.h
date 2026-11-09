#pragma once

#include <functional>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Platform/ModuleImage.h"


/**
 * The module-release barrier's listener list (design §6.1 "Module start-up and release", §6.7): whatever keeps work,
 * pointers or payloads that came from a game module - the type registry, the component registry, the asset registry,
 * the CPU profiler, later the streamable manager - registers here, and the one place a module is freed
 * (CGameModule::Unload) runs every phase across every listener, in registration order:
 *
 *   Gate          stop accepting new work that could reach the module's code (pause commits, buffer events)
 *   (drain)       SModuleReleaseSteps::DrainPool: the engine's worker pool cancels queued jobs, waits for running ones
 *   Discard       drop every result made under the old type epoch (the pool's epoch, Jobs/WorkerPool.h), remembering
 *                 what to re-issue
 *   Callbacks     destroy pending callbacks whose code is in the image
 *   ReleaseImage  destroy payloads the image's types own, with the old code
 *   ReleaseTypes  destroy default instances, mark type tables Unbound
 *   ReleaseModule the registries' ReleaseModule(image): entries point at released-type stubs (the CPU profiler collects
 *                 its pending scopes first)
 *   Verify        Debug only: assert nothing a listener keeps points into the image
 *   (unload)      SModuleReleaseSteps::Unload frees the module
 *   AfterUnload   what the unload itself left (scopes recorded by DLL_PROCESS_DETACH)
 *
 * The epoch bump after AfterUnload is the caller's. A lower layer exposes ReleaseModule(image) and includes nothing from
 * Engine/; CEngine::StartUp registers adapters for the process-wide registries, while object listeners (an asset
 * registry, a build scheduler) add themselves when constructed and remove themselves in their destructor.
 *
 * Fixed storage (16 listeners), like the registries: it works before and after the memory pool. Main thread only.
 * Platform-neutral and standard library only: it lives beside ModuleImage.h because the image is what it is about.
 */
namespace frt::platform
{
enum class EModuleReleasePhase : uint8
{
	Gate,
	Discard,
	Callbacks,
	ReleaseImage,
	ReleaseTypes,
	ReleaseModule,
	Verify,        // Debug only
	AfterUnload,
};

/**
 * What a listener learns after a module was loaded and its types registered and finalized: the new image, and the
 * TypeIds (reflect::TypeId) whose schema record changed against the released module's, so it can re-gather exactly
 * those. A type registered for the first time counts as changed. ChangedTypes points at the caller's storage and is
 * valid only during OnModuleLoaded: a listener copies what it keeps.
 */
struct SModuleLoadInfo
{
	SModuleImage Image;
	std::span<const uint16> ChangedTypes;
};

class FRT_CORE_API IModuleReleaseListener
{
public:
	IModuleReleaseListener () = default;
	IModuleReleaseListener (const IModuleReleaseListener&) = delete;
	IModuleReleaseListener& operator= (const IModuleReleaseListener&) = delete;

	// Asserts (Debug) that this listener is no longer registered: an object listener removes itself before it dies.
	virtual ~IModuleReleaseListener ();

	virtual void OnModuleRelease (EModuleReleasePhase Phase, const SModuleImage& Image) = 0;
	virtual void OnModuleLoaded (const SModuleLoadInfo& /*Info*/) {}
};

inline constexpr uint32 MaxModuleReleaseListeners = 16u;

// Main thread. False, with a message saying the list is full, when MaxModuleReleaseListeners listeners are registered
// already (listeners removed during a running release no longer count); true and nothing added when Listener is
// registered already. A listener added during a release takes part from the next one. A refused listener is not
// released with the module, so whatever it keeps from one would dangle after the unload: never ignore the result.
[[nodiscard]] FRT_CORE_API bool AddModuleReleaseListener (IModuleReleaseListener& Listener);
// Main thread; the others keep their order. During a release the listener gets no further phase of it. False when it
// was not registered.
FRT_CORE_API bool RemoveModuleReleaseListener (IModuleReleaseListener& Listener);
[[nodiscard]] FRT_CORE_API bool IsModuleReleaseListener (const IModuleReleaseListener& Listener);
[[nodiscard]] FRT_CORE_API uint32 GetModuleReleaseListenerCount ();

// The engine's own steps between the listeners' phases; either may be empty.
struct SModuleReleaseSteps
{
	std::function<void ()> DrainPool;   // between Gate and Discard
	std::function<void ()> Unload;      // between Verify and AfterUnload
};

/**
 * Runs the barrier for Image: each phase across every listener registered when it starts, in registration order, the
 * steps in between (the header comment's order). Verify runs in Debug only. Main thread; not reentrant (a listener that
 * starts another release asserts).
 */
FRT_CORE_API void RunModuleRelease (const SModuleImage& Image, const SModuleReleaseSteps& Steps);

// Every listener's OnModuleLoaded, in registration order. Main thread.
FRT_CORE_API void NotifyModuleLoaded (const SModuleLoadInfo& Info);
}
