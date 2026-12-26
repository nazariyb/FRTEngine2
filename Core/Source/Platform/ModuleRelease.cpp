#include "Platform/ModuleRelease.h"

#include <cstdio>


namespace frt::platform
{
namespace
{
// Room for MaxModuleReleaseListeners live listeners plus as many entries left null by removals during a release: a
// phase that destroys an object listener and constructs its replacement must not find the list full.
constexpr uint32 EntryCapacity = 2u * MaxModuleReleaseListeners;


struct SListenerList
{
	// Registration order. A listener removed during a release or a notification leaves a null entry, so the indices a
	// running phase walks stay put: entries [0, Walked) are compacted when the last walk ends, the ones after Walked
	// (added during it, walked by none) also whenever the array is full.
	IModuleReleaseListener* Entries[EntryCapacity] = {};
	uint32 Count = 0u;       // entries in use, null ones included
	uint32 Walked = 0u;      // entries a running phase or notification walks
	uint32 Iterating = 0u;   // phases or notifications running
	bool bReleasing = false;
};


// Constant-initialized, so it is usable from any static initializer and outlives every listener's destructor.
constinit SListenerList gListeners;

int32 FindListener (const IModuleReleaseListener& Listener)
{
	for (uint32 i = 0u; i < gListeners.Count; ++i)
	{
		if (gListeners.Entries[i] == &Listener)
		{
			return static_cast<int32>(i);
		}
	}
	return -1;
}

// Drops the null entries at First and after it, keeping the others' order.
void CompactFrom (uint32 First)
{
	uint32 kept = First;
	for (uint32 i = First; i < gListeners.Count; ++i)
	{
		if (gListeners.Entries[i] != nullptr)
		{
			gListeners.Entries[kept++] = gListeners.Entries[i];
		}
	}
	for (uint32 i = kept; i < gListeners.Count; ++i)
	{
		gListeners.Entries[i] = nullptr;
	}
	gListeners.Count = kept;
}

// Brackets a walk over the entries registered when it starts (returned). A nested walk (a notification during a release)
// keeps the wider range in place until it ends; EndWalk takes the Walked value from before BeginWalk.
uint32 BeginWalk ()
{
	++gListeners.Iterating;
	const uint32 count = gListeners.Count;
	gListeners.Walked = count > gListeners.Walked ? count : gListeners.Walked;
	return count;
}

void EndWalk (uint32 PreviousWalked)
{
	gListeners.Walked = PreviousWalked;
	if (--gListeners.Iterating == 0u)
	{
		CompactFrom(0u);
	}
}

void RunPhase (EModuleReleasePhase Phase, const SModuleImage& Image, uint32 Count)
{
	for (uint32 i = 0u; i < Count; ++i)
	{
		// Read each time: an earlier listener's phase may have removed a later one.
		if (IModuleReleaseListener* listener = gListeners.Entries[i])
		{
			listener->OnModuleRelease(Phase, Image);
		}
	}
}
}


IModuleReleaseListener::~IModuleReleaseListener ()
{
#if FRT_BUILD_DEBUG
	// The derived object is gone already: whatever it registered must have been removed by its own destructor.
	frt_assert(FindListener(*this) < 0);
#endif
	// Never left dangling, whatever the build.
	RemoveModuleReleaseListener(*this);
}

bool AddModuleReleaseListener (IModuleReleaseListener& Listener)
{
	if (FindListener(Listener) >= 0)
	{
		return true;
	}
	// Live listeners count, not the entries removals left null during a running release.
	if (GetModuleReleaseListenerCount() >= MaxModuleReleaseListeners)
	{
		std::fprintf(
			stderr,
			"[module] the module-release listener list is full (%u listeners): a listener was refused, "
			"and nothing it keeps from a game module will be released with it (raise MaxModuleReleaseListeners)\n",
			MaxModuleReleaseListeners);
		return false;
	}
	if (gListeners.Iterating == 0u)
	{
		CompactFrom(0u);
	}
	else if (gListeners.Count == EntryCapacity)
	{
		CompactFrom(gListeners.Walked);
	}
	if (gListeners.Count == EntryCapacity)
	{
		// Only when nested walks keep more than MaxModuleReleaseListeners entries in place.
		std::fprintf(
			stderr,
			"[module] the module-release listener list has no free entry while a release runs: a "
			"listener was refused, and nothing it keeps from a game module will be released with it\n");
		return false;
	}
	gListeners.Entries[gListeners.Count++] = &Listener;
	return true;
}

bool RemoveModuleReleaseListener (IModuleReleaseListener& Listener)
{
	const int32 index = FindListener(Listener);
	if (index < 0)
	{
		return false;
	}
	gListeners.Entries[index] = nullptr;
	if (gListeners.Iterating == 0u)
	{
		CompactFrom(0u);
	}
	return true;
}

bool IsModuleReleaseListener (const IModuleReleaseListener& Listener)
{
	return FindListener(Listener) >= 0;
}

uint32 GetModuleReleaseListenerCount ()
{
	uint32 count = 0u;
	for (uint32 i = 0u; i < gListeners.Count; ++i)
	{
		count += gListeners.Entries[i] != nullptr ? 1u : 0u;
	}
	return count;
}

void RunModuleRelease (const SModuleImage& Image, const SModuleReleaseSteps& Steps)
{
	frt_assert(!gListeners.bReleasing);
	gListeners.bReleasing = true;
	const uint32 previousWalked = gListeners.Walked;
	// Listeners added from here on take part in the next release only.
	const uint32 count = BeginWalk();

	RunPhase(EModuleReleasePhase::Gate, Image, count);
	if (Steps.DrainPool)
	{
		Steps.DrainPool();
	}
	RunPhase(EModuleReleasePhase::Discard, Image, count);
	RunPhase(EModuleReleasePhase::Callbacks, Image, count);
	RunPhase(EModuleReleasePhase::ReleaseImage, Image, count);
	RunPhase(EModuleReleasePhase::ReleaseTypes, Image, count);
	RunPhase(EModuleReleasePhase::ReleaseModule, Image, count);
#if FRT_BUILD_DEBUG
	RunPhase(EModuleReleasePhase::Verify, Image, count);
#endif
	if (Steps.Unload)
	{
		Steps.Unload();
	}
	RunPhase(EModuleReleasePhase::AfterUnload, Image, count);

	gListeners.bReleasing = false;
	EndWalk(previousWalked);
}

void NotifyModuleLoaded (const SModuleLoadInfo& Info)
{
	const uint32 previousWalked = gListeners.Walked;
	const uint32 count = BeginWalk();
	for (uint32 i = 0u; i < count; ++i)
	{
		if (IModuleReleaseListener* listener = gListeners.Entries[i])
		{
			listener->OnModuleLoaded(Info);
		}
	}
	EndWalk(previousWalked);
}
}
