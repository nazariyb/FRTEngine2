#include "Assets/Runtime/Priorities.h"

#include "Asserts.h"
#include "Assets/BuildScheduler.h"
#include "Jobs/WorkerPool.h"


// Stage-0 stub (design M6 brief, S0 item 3): nothing converts a priority before G6, so each mapping asserts and answers
// the middle priority. Piece G6 replaces this file with decision 19's table and its test.
namespace frt::assets
{
platform::EIoPriority ToIoPriority (ELoadPriority /*Priority*/) noexcept
{
	frt_assert(false);   // ToIoPriority is not implemented until G6
	return platform::EIoPriority::Normal;
}

jobs::EWorkPriority ToWorkPriority (ELoadPriority /*Priority*/) noexcept
{
	frt_assert(false);   // ToWorkPriority is not implemented until G6
	return jobs::EWorkPriority::Normal;
}

EBuildPriority ToBuildPriority (ELoadPriority /*Priority*/) noexcept
{
	frt_assert(false);   // ToBuildPriority is not implemented until G6
	return EBuildPriority::Visible;
}
}
