// Decision 19's one priority vocabulary (Assets/Runtime/Priorities.h): each load priority maps to exactly the I/O queue,
// worker queue and build priority of the table, and the mapping keeps the order (a more urgent load never maps to a less
// urgent queue).
#include <gtest/gtest.h>

#include "Assets/BuildScheduler.h"
#include "Assets/Runtime/Priorities.h"
#include "Jobs/WorkerPool.h"

using namespace frt;
using namespace frt::assets;


TEST(Priorities, EveryLoadPriorityMapsToItsRowOfTheOneTable)
{
	struct SRow
	{
		ELoadPriority Load;
		platform::EIoPriority Io;
		jobs::EWorkPriority Work;
		EBuildPriority Build;
	};
	const SRow table[] = {
		{ ELoadPriority::Background, platform::EIoPriority::Low, jobs::EWorkPriority::Low, EBuildPriority::Background },
		{ ELoadPriority::Normal, platform::EIoPriority::Normal, jobs::EWorkPriority::Normal, EBuildPriority::Visible },
		{ ELoadPriority::High, platform::EIoPriority::High, jobs::EWorkPriority::High, EBuildPriority::Escalated },
		{
			ELoadPriority::Critical, platform::EIoPriority::Realtime, jobs::EWorkPriority::High,
			EBuildPriority::Escalated
		},
	};
	static_assert(std::size(table) == LoadPriorityCount);
	for (const SRow& row : table)
	{
		EXPECT_EQ(ToIoPriority(row.Load), row.Io) << static_cast<int>(row.Load);
		EXPECT_EQ(ToWorkPriority(row.Load), row.Work) << static_cast<int>(row.Load);
		EXPECT_EQ(ToBuildPriority(row.Load), row.Build) << static_cast<int>(row.Load);
	}
	// Order kept: the I/O queues rise with the load priority, the worker queues never fall (High is the pool's most urgent).
	for (size_t i = 1u; i < std::size(table); ++i)
	{
		EXPECT_GT(static_cast<int>(ToIoPriority(table[i].Load)), static_cast<int>(ToIoPriority(table[i - 1u].Load)));
		EXPECT_LE(static_cast<int>(ToWorkPriority(table[i].Load)), static_cast<int>(ToWorkPriority(table[i - 1u].Load)))
			<< "jobs::EWorkPriority counts down: High is 0";
	}
	EXPECT_NE(ToBuildPriority(ELoadPriority::Critical), EBuildPriority::Cook) << "Cook is the cooker's own";
}
