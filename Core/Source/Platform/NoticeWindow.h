#pragma once

#include <functional>
#include <thread>

#include "Core.h"
#include "Containers/String.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::platform
{
/**
 * One line of text in a small window of the system, for a program that is at work before it has a window of its own to say so.
 * It is on a thread of its own, so it answers while its owner works. It comes up after DelayMs, for what is over sooner needs
 * no word, takes neither the keyboard nor its place from the program in front, and goes with this object.
 *
 * Where nobody looks it never comes up: in an unattended process (IsUnattended, Platform/Process.h: a scripted run, a console
 * tool), and in one that was started hidden, minimized or without being activated.
 */
class FRT_CORE_API NoticeWindow_T
{
public:
	// MakeText is called on that thread, when the window comes up and a few times a second from then on.
	NoticeWindow_T (FString Title, uint32 DelayMs, std::function<FString()> MakeText);

	NoticeWindow_T (const NoticeWindow_T&) = delete;
	NoticeWindow_T& operator= (const NoticeWindow_T&) = delete;

private:
	std::jthread Thread;   // stopped and waited for by its destructor
};
}
#endif
