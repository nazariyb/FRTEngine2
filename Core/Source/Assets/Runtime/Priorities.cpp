#include "Assets/Runtime/Priorities.h"

#include "Asserts.h"
#include "Assets/BuildScheduler.h"
#include "Jobs/WorkerPool.h"


// Decision 19's one table (Priorities.h): a load's priority as the I/O backend's queue, the worker pool's queue and the
// build scheduler's priority. Core-Test/Assets/Runtime/PrioritiesTest.cpp checks every row; no other code converts.
namespace frt::assets
{
platform::EIoPriority ToIoPriority (ELoadPriority Priority) noexcept
{
	switch (Priority)
	{
	case ELoadPriority::Background: return platform::EIoPriority::Low;
	case ELoadPriority::Normal:     return platform::EIoPriority::Normal;
	case ELoadPriority::High:       return platform::EIoPriority::High;
	case ELoadPriority::Critical:   return platform::EIoPriority::Realtime;
	}
	frt_assert(false);   // not an ELoadPriority
	return platform::EIoPriority::Normal;
}

jobs::EWorkPriority ToWorkPriority (ELoadPriority Priority) noexcept
{
	switch (Priority)
	{
	case ELoadPriority::Background: return jobs::EWorkPriority::Low;
	case ELoadPriority::Normal:     return jobs::EWorkPriority::Normal;
	case ELoadPriority::High:       return jobs::EWorkPriority::High;
	case ELoadPriority::Critical:   return jobs::EWorkPriority::High;
	}
	frt_assert(false);   // not an ELoadPriority
	return jobs::EWorkPriority::Normal;
}

EBuildPriority ToBuildPriority (ELoadPriority Priority) noexcept
{
	switch (Priority)
	{
	case ELoadPriority::Background: return EBuildPriority::Background;
	case ELoadPriority::Normal:     return EBuildPriority::Visible;
	case ELoadPriority::High:       return EBuildPriority::Escalated;
	case ELoadPriority::Critical:   return EBuildPriority::Escalated;
	}
	frt_assert(false);   // not an ELoadPriority
	return EBuildPriority::Visible;
}
}
