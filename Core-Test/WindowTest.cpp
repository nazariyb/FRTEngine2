// A scripted run's window stays out of the way of whoever works at the desktop (EWindowPresence, Window.h): an
// OffScreen window opens on no monitor, the primary one still its nearest, and is never activated; Maximize gives it
// a maximized window's client area without moving it onto a monitor; immersive mode gives it the monitor's size off
// screen and back. Every window here is off screen: nothing shows while the tests run.
#include <gtest/gtest.h>

#if !defined(FRT_HEADLESS)

#include <Windows.h>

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

	~COffScreenWindow ()
	{
		DestroyWindow(Window.GetHandle());
	}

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
	EXPECT_TRUE(IsWindowVisible(window));
	EXPECT_FALSE(IsOnAMonitor(window));
	// Its DPI, so its frame and client size, are the primary monitor's, where a CW_USEDEFAULT window opens.
	EXPECT_EQ(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), MonitorFromPoint(POINT { 0, 0 }, MONITOR_DEFAULTTOPRIMARY));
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

#endif // !FRT_HEADLESS
