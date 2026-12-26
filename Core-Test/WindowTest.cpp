// A scripted run's window stays out of the way of whoever works at the desktop (EWindowPresence, Window.h): an
// OffScreen window opens on no monitor with the primary monitor's DPI, and is never activated; Maximize gives it the
// primary monitor's maximized client area without moving it onto a monitor; immersive mode gives it that monitor's
// size off screen and back; and a minimized one comes back to its place when it is brought forward. Every window here is off screen: nothing shows while the tests run. On a desktop where
// no place off screen has the primary monitor's DPI for a window's size (other monitors around the primary that
// scale differently) the window stays on the screen, behind every other window, and the test is skipped.
//
// In dev builds also what the window tells its host: that someone wants to close it, which it does by itself only when nobody
// listens, and which files were dropped on it, where.
#include <gtest/gtest.h>

#if !defined(FRT_HEADLESS)

#include <Windows.h>
#include <ShellScalingApi.h>
#include <shellapi.h>
#include <ShlObj.h>

#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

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

#if FRT_WITH_DEV_TOOLS
TEST(WindowPresenceTest, AMinimizedOffScreenWindowComesBackWithoutBeingActivated)
{
	COffScreenWindow test;
	const HWND window = test.Window.GetHandle();
	if (*NoPlaceOffScreen(test.Window))
	{
		GTEST_SKIP() << NoPlaceOffScreen(test.Window);
	}
	const RECT before = WindowRect(window);
	test.Window.BringForward();
	EXPECT_EQ(WindowRect(window).left, before.left) << "it is there already";
	ShowWindow(window, SW_SHOWMINNOACTIVE);
	ASSERT_TRUE(IsIconic(window));
	test.Window.BringForward();
	EXPECT_FALSE(IsIconic(window));
	EXPECT_FALSE(IsOnAMonitor(window));
	const RECT after = WindowRect(window);
	EXPECT_EQ(after.left, before.left);
	EXPECT_EQ(after.top, before.top);
	EXPECT_EQ(after.right, before.right);
	EXPECT_EQ(after.bottom, before.bottom);
	ExpectNotActivated(window);
}


namespace
{
// What the Explorer sends with WM_DROPFILES, which DragFinish frees.
HDROP MakeDrop (const std::vector<std::filesystem::path>& Files, POINT Point)
{
	std::vector<WCHAR> names;   // each with its terminator, and one more behind the last
	for (const std::filesystem::path& file : Files)
	{
		names.insert(names.end(), file.native().begin(), file.native().end());
		names.push_back(0);
	}
	names.push_back(0);
	const size_t size = sizeof(DROPFILES) + names.size() * sizeof(WCHAR);
	const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, size);
	uint8* const bytes = static_cast<uint8*>(GlobalLock(memory));
	DROPFILES header = {};
	header.pFiles = sizeof(DROPFILES);
	header.pt = Point;
	header.fWide = TRUE;
	std::memcpy(bytes, &header, sizeof(header));
	std::memcpy(bytes + sizeof(header), names.data(), names.size() * sizeof(WCHAR));
	GlobalUnlock(memory);
	return static_cast<HDROP>(memory);
}
}


TEST(WindowEventsTest, ACloseRequestGoesToWhoeverListensAndTheWindowStaysOpen)
{
	COffScreenWindow test;
	const HWND window = test.Window.GetHandle();
	uint32 requests = 0u;
	test.Window.CloseRequestEvent.Add([&requests] { ++requests; });
	SendMessageW(window, WM_CLOSE, 0u, 0);
	SendMessageW(window, WM_CLOSE, 0u, 0);
	EXPECT_EQ(requests, 2u);
	EXPECT_TRUE(IsWindow(window)) << "it closes when the listener ends the program, never by itself";
}

TEST(WindowEventsTest, AWindowThatNobodyListensToClosesByItself)
{
	COffScreenWindow test;
	const HWND window = test.Window.GetHandle();
	const SDelegateHandle listener = test.Window.CloseRequestEvent.Add([] {});
	test.Window.CloseRequestEvent.Remove(listener);
	SendMessageW(window, WM_CLOSE, 0u, 0);
	EXPECT_FALSE(IsWindow(window));
	MSG message = {};
	EXPECT_TRUE(PeekMessageW(&message, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE)) << "and that ends the program's loop";
}

TEST(WindowEventsTest, DroppedFilesArriveWithTheirPoint)
{
	COffScreenWindow test;
	const HWND window = test.Window.GetHandle();
	std::vector<DroppedFiles_D> drops;
	test.Window.PostDropFilesEvent.Add([&drops] (const DroppedFiles_D& Dropped) { drops.push_back(Dropped); });
	EXPECT_EQ(GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_ACCEPTFILES, 0)
		<< "nothing is taken before it is asked for";
	test.Window.AcceptDroppedFiles();
	EXPECT_NE(GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_ACCEPTFILES, 0);
	const std::vector<std::filesystem::path> files = {
		FString("C:\\Дані\\Плитка 瓷砖.png").ToPath(), FString("D:\\Model.gltf").ToPath()
	};
	SendMessageW(window, WM_DROPFILES, reinterpret_cast<WPARAM>(MakeDrop(files, POINT { 120, 45 })), 0);
	ASSERT_EQ(drops.size(), 1u);
	EXPECT_EQ(drops.front().Files, files);
	EXPECT_EQ(drops.front().Point.x, 120);
	EXPECT_EQ(drops.front().Point.y, 45);
}
#endif

#endif   // !FRT_HEADLESS
