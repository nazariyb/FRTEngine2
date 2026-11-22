#include "Assets/Runtime/Priorities.h"

#include "Asserts.h"
#include "Assets/BuildScheduler.h"
#include "Jobs/WorkerPool.h"


// Stage-0 stand-in (design M6 brief, S0 item 3; amended in stage 1 because A6's dispatcher converts a batch's priority
// for its open tasks and backend batches, and an asserting stub stops every Debug run of it): decision 19's table exactly
// as Priorities.h states it. Piece G6 replaces this file with the table and its one test.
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
