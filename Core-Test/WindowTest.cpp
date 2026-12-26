// A scripted run's window stays out of the way of whoever works at the desktop (EWindowPresence, Window.h): an
// OffScreen window opens on no monitor with the primary monitor's DPI, and is never activated; Maximize gives it the
// primary monitor's maximized client area without moving it onto a monitor; immersive mode gives it that monitor's
// size off screen and back. Every window here is off screen: nothing shows while the tests run. On a desktop where
// no place off screen has the primary monitor's DPI for a window's size (other monitors around the primary that
// scale differently) the window stays on the screen, behind every other window, and the test is skipped.
#include <gtest/gtest.h>

#if !defined(FRT_HEADLESS)

#include <Windows.h>
#include <ShellScalingApi.h>

#pragma comment(lib, "Shcore.lib")

#include "Containers/String.h"
#include "Window.h"

using namespace frt;


namespace
{
// A CWindow destroys nothing: the test's window goes before the object its messages reach.
class COffScreenWindow
{
public:
	COffScreenWindow ()
		: Window(MakeParams())
	{}

	~COffScreenWindow () { DestroyWindow(Window.GetHandle()); }

	static SWindowParams MakeParams ()
	{
		SWindowParams params;
		params.Width = 640;
		params.Height = 480;
		params.ClassName = "FrtWindowTestClass";
		params.Title = "WindowTest";
		params.hInst = GetModuleHandleW(nullptr);
		params.Presence = EWindowPresence::OffScreen;
		return params;
	}

	CWindow Window;
};


RECT WindowRect (HWND Window)
{
	RECT rect = {};
	GetWindowRect(Window, &rect);
	return rect;
}

SIZE ClientSize (HWND Window)
{
	RECT rect = {};
	GetClientRect(Window, &rect);
	return SIZE { rect.right - rect.left, rect.bottom - rect.top };
}

bool IsOnAMonitor (HWND Window)
{
	const RECT rect = WindowRect(Window);
	return MonitorFromRect(&rect, MONITOR_DEFAULTTONULL) != nullptr;
}

MONITORINFO PrimaryMonitor ()
{
	MONITORINFO info = { sizeof(info) };
	GetMonitorInfoW(MonitorFromPoint(POINT { 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &info);
	return info;
}

// The DPI Windows gives this process's windows on the primary monitor.
UINT PrimaryMonitorDpi ()
{
	UINT dpiX = 0;
	UINT dpiY = 0;
	GetDpiForMonitor(MonitorFromPoint(POINT { 0, 0 }, MONITOR_DEFAULTTOPRIMARY), MDT_EFFECTIVE_DPI, &dpiX, &dpiY);
	return dpiX;
}

// Why a test cannot check an OffScreen window on this desktop, or empty when it can: the window found no place off
// screen with the primary monitor's DPI at its present size and stayed on the screen (CWindow::StayOnScreen).
const char* NoPlaceOffScreen (const CWindow& Window)
{
	return Window.GetPresence() == EWindowPresence::OffScreen
		? ""
		: "no place off screen has the primary monitor's DPI for this window on this desktop";
}

// Neither this thread's active or focus window nor the foreground window.
void ExpectNotActivated (HWND Window)
{
	EXPECT_NE(GetActiveWindow(), Window);
	EXPECT_NE(GetFocus(), Window);
	EXPECT_NE(GetForegroundWindow(), Window);
}
}


TEST(WindowPresenceTest, AnOffScreenWindowOpensOnNoMonitorWithoutBeingActivated)
{
	COffScreenWindow test;
	const HWND window = test.Window.GetHandle();
	ASSERT_NE(window, nullptr);
	if (*NoPlaceOffScreen(test.Window))
	{
		GTEST_SKIP() << NoPlaceOffScreen(test.Window);
	}
	EXPECT_TRUE(IsWindowVisible(window));
	EXPECT_FALSE(IsOnAMonitor(window));
	// Its DPI, so its frame and client size, are the primary monitor's, where a CW_USEDEFAULT window opens.
	EXPECT_EQ(GetDpiForWindow(window), PrimaryMonitorDpi());
	const RECT rect = WindowRect(window);
	EXPECT_EQ(rect.right - rect.left, 640);
	EXPECT_EQ(rect.bottom - rect.top, 480);
	EXPECT_FALSE(test.Window.IsForeground());
	ExpectNotActivated(window);
}

TEST(WindowPresenceTest, MaximizeGivesAnOffScreenWindowAMaximizedClientAreaOffScreen)
{
	COffScreenWindow test;
	const HWND window = test.Window.GetHandle();
	test.Window.Maximize();
	if (*NoPlaceOffScreen(test.Window))
	{
		GTEST_SKIP() << NoPlaceOffScreen(test.Window);
	}
	EXPECT_FALSE(IsOnAMonitor(window));
	EXPECT_FALSE(IsZoomed(window));
	ExpectNotActivated(window);
	// A maximized window's sizing borders lie past the work area's edges and its caption inside it.
	const RECT& work = PrimaryMonitor().rcWork;
	const SIZE client = ClientSize(window);
	EXPECT_EQ(client.cx, work.right - work.left);
	EXPECT_EQ(client.cy, work.bottom - work.top - GetSystemMetricsForDpi(SM_CYCAPTION, GetDpiForWindow(window)));
}

TEST(WindowPresenceTest, ImmersiveModeGivesAnOffScreenWindowTheMonitorsSizeAndBack)
{
	COffScreenWindow test;
	const HWND window = test.Window.GetHandle();
	test.Window.Maximize();
	const RECT before = WindowRect(window);
	const SIZE clientBefore = ClientSize(window);

	test.Window.SetImmersive(true);
	if (*NoPlaceOffScreen(test.Window))
	{
		test.Window.SetImmersive(false);
		GTEST_SKIP() << NoPlaceOffScreen(test.Window);
	}
	EXPECT_TRUE(test.Window.IsImmersive());
	EXPECT_FALSE(IsOnAMonitor(window));
	const RECT& monitor = PrimaryMonitor().rcMonitor;
	const SIZE client = ClientSize(window);
	EXPECT_EQ(client.cx, monitor.right - monitor.left);
	EXPECT_EQ(client.cy, monitor.bottom - monitor.top);
	ExpectNotActivated(window);

	test.Window.SetImmersive(false);
	EXPECT_FALSE(test.Window.IsImmersive());
	EXPECT_FALSE(IsOnAMonitor(window));
	const RECT after = WindowRect(window);
	EXPECT_EQ(after.left, before.left);
	EXPECT_EQ(after.top, before.top);
	EXPECT_EQ(after.right, before.right);
	EXPECT_EQ(after.bottom, before.bottom);
	EXPECT_EQ(ClientSize(window).cx, clientBefore.cx);
	EXPECT_EQ(ClientSize(window).cy, clientBefore.cy);
	EXPECT_EQ(GetWindowLongPtrW(window, GWL_STYLE) & WS_OVERLAPPEDWINDOW, static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW));
	ExpectNotActivated(window);
}

#endif   // !FRT_HEADLESS
