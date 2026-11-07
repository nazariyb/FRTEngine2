#include "Platform/ModuleRelease.h"

#include <cstdio>


namespace frt::platform
{
namespace
{
// Constant-initialized, so it is usable from any static initializer and outlives every listener's destructor.
struct SListenerList
{
	// Registration order. A listener removed during a release leaves a null entry, compacted when the release ends, so
	// the indices the running phase walks stay put.
	IModuleReleaseListener* Entries[MaxModuleReleaseListeners] = {};
	uint32 Count = 0u;
	uint32 Iterating = 0u;   // phases or notifications running: removal leaves a null entry
	bool bReleasing = false;
};

SListenerList gListeners;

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

void Compact ()
{
	uint32 kept = 0u;
	for (uint32 i = 0u; i < gListeners.Count; ++i)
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
	if (gListeners.Iterating == 0u)
	{
		Compact();
	}
	if (gListeners.Count >= MaxModuleReleaseListeners)
	{
		std::fprintf(stderr, "[module] the module-release listener list is full (%u entries): a listener was refused, and "
			"nothing it keeps from a game module will be released with it (raise MaxModuleReleaseListeners)\n",
			MaxModuleReleaseListeners);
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
		Compact();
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
	++gListeners.Iterating;
	// Listeners added from here on take part in the next release only.
	const uint32 count = gListeners.Count;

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
	if (--gListeners.Iterating == 0u)
	{
		Compact();
	}
}

void NotifyModuleLoaded (const SModuleLoadInfo& Info)
{
	++gListeners.Iterating;
	const uint32 count = gListeners.Count;
	for (uint32 i = 0u; i < count; ++i)
	{
		if (IModuleReleaseListener* listener = gListeners.Entries[i])
		{
			listener->OnModuleLoaded(Info);
		}
	}
	if (--gListeners.Iterating == 0u)
	{
		Compact();
	}
}
}
