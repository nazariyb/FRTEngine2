#pragma once

#include "Core.h"
#include "CoreTypes.h"
#include "Platform/IoBackend.h"


namespace frt::jobs
{
enum class EWorkPriority : uint8;   // Jobs/WorkerPool.h
}


namespace frt::assets
{
enum class EBuildPriority : uint8;   // Assets/BuildScheduler.h
}


/**
 * One priority vocabulary (M6 decision 19): a load's ELoadPriority, and the one table that maps it onto the I/O backend's
 * queues, the worker pool's queues and the build scheduler's priorities. No other code converts between them.
 *
 *   ELoadPriority   EIoPriority   jobs::EWorkPriority   EBuildPriority
 *   Background      Low           Low                   Background
 *   Normal          Normal        Normal                Visible
 *   High            High          High                  Escalated
 *   Critical        Realtime      High                  Escalated
 *
 * EBuildPriority::Cook is the cooker's own and no load maps to it. SetPriority changes only work not yet issued (Queued,
 * Building, open tasks, the Finalize order): DirectStorage's priority is per queue. The table is defined in
 * Assets/Runtime/Priorities.cpp (G6), with its one test.
 */
namespace frt::assets
{
// A load's priority (§8.4). Admission control holds Background and Normal back while their pool is over budget; High and
// Critical overrun it, and every wait escalates what it waits for to High (decision 20). Game code passes it to Request:
// its values are module ABI v9, pinned by Core-Test/Engine/GameModuleAbiTest.cpp.
enum class ELoadPriority : uint8
{
	Background,
	Normal,
	High,
	Critical,
};

inline constexpr uint32 LoadPriorityCount = 4u;

[[nodiscard]] FRT_CORE_API platform::EIoPriority ToIoPriority (ELoadPriority Priority) noexcept;
[[nodiscard]] FRT_CORE_API jobs::EWorkPriority ToWorkPriority (ELoadPriority Priority) noexcept;
[[nodiscard]] FRT_CORE_API EBuildPriority ToBuildPriority (ELoadPriority Priority) noexcept;
}
