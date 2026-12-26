#include "Window.h"

#include <ShellScalingApi.h>
#include <shellapi.h>

#include <iostream>
#include <iterator>
#include <optional>
#include <vector>

#include "CoreUtils.h"
#include "Containers/WideString.h"
#include "Input/PlatformInputWin32.h"
#include "Log/Log.h"
#include "Math/Math.h"
#include "Platform/Platform.h"

#include "imgui.h"
#include "Graphics/Render/RenderCommonTypes.h"

// GetDpiForMonitor.
#pragma comment(lib, "Shcore.lib")

NAMESPACE_FRT_START


namespace
{
// Between an OffScreen window and the virtual screen: wider than the shadow DWM draws around a window.
constexpr int OffScreenGap = 256;

// The monitor a CW_USEDEFAULT window opens on, whose sizes an OffScreen window takes.
HMONITOR PrimaryMonitor ()
{
	return MonitorFromPoint(POINT { 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
}

// The monitor's effective DPI, the one Windows gives a per-monitor aware window on it; 0 when it cannot say.
UINT MonitorDpi (HMONITOR Monitor)
{
	UINT dpiX = 0;
	UINT dpiY = 0;
	return SUCCEEDED(GetDpiForMonitor(Monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) ? dpiX : 0;
}

// Where a Width x Height window is on no monitor and still has the primary monitor's DPI: Windows gives a window
// that is on no monitor the DPI of its nearest one, and the frame, so the client area, scales with it. Past each
// edge of the virtual screen, centred on the primary monitor along that edge, so a window narrower (or, past the
// left and right edges, lower) than the primary monitor overlaps no neighbour's span and is nearer to the primary
// than to a neighbour level with it. The first candidate whose nearest monitor is the primary wins; failing that,
// the first whose nearest monitor has the primary's DPI (neighbours that reach further out than the primary, such
// as portrait monitors beside a landscape one, are nearer past the edges they reach). None when no candidate has
// that DPI: a desktop whose other monitors surround the primary and scale differently.
std::optional<POINT> FindOffScreenPosition (int Width, int Height)
{
	const int left = GetSystemMetrics(SM_XVIRTUALSCREEN);
	const int top = GetSystemMetrics(SM_YVIRTUALSCREEN);
	const int right = left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
	const int bottom = top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
	const HMONITOR primary = PrimaryMonitor();
	MONITORINFO info = { sizeof(info) };
	if (!GetMonitorInfo(primary, &info))
	{
		return std::nullopt;
	}
	const int centreX = info.rcMonitor.left + (info.rcMonitor.right - info.rcMonitor.left) / 2;
	const int centreY = info.rcMonitor.top + (info.rcMonitor.bottom - info.rcMonitor.top) / 2;
	const POINT candidates[] = {
		{ left - Width - OffScreenGap, centreY - Height / 2 },
		{ right + OffScreenGap, centreY - Height / 2 },
		{ centreX - Width / 2, top - Height - OffScreenGap },
		{ centreX - Width / 2, bottom + OffScreenGap },
	};
	HMONITOR nearest[std::size(candidates)] = {};
	for (size_t index = 0; index < std::size(candidates); ++index)
	{
		const POINT& candidate = candidates[index];
		const RECT rect = { candidate.x, candidate.y, candidate.x + Width, candidate.y + Height };
		nearest[index] = MonitorFromRect(&rect, MONITOR_DEFAULTTONEAREST);
		if (nearest[index] == primary)
		{
			return candidate;
		}
	}
	const UINT primaryDpi = MonitorDpi(primary);
	for (size_t index = 0; index < std::size(candidates); ++index)
	{
		if (primaryDpi != 0 && MonitorDpi(nearest[index]) == primaryDpi)
		{
			return candidates[index];
		}
	}
	return std::nullopt;
}
}


CWindow::~CWindow () {}

CWindow::CWindow (const SWindowParams& Params)
	: Params(Params)
{
	RegisterWinAPIClass();

	const int right = Params.StartX + Params.Width;
	const int bottom = Params.StartY + Params.Height;
	RECT wr { .left = Params.StartX, .top = Params.StartY, .right = right, .bottom = bottom };
	AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, false);

	// Where Windows places it (CW_USEDEFAULT: the STARTUPINFO's position when the process was started with
	// STARTF_USEPOSITION), except a window that is to be on no monitor and can be.
	POINT position = { CW_USEDEFAULT, CW_USEDEFAULT };
	bool bBehindEverything = false;
	if (Params.Presence == EWindowPresence::OffScreen)
	{
		if (const std::optional<POINT> offScreen = FindOffScreenPosition(Params.Width, Params.Height))
		{
			position = *offScreen;
		}
		else
		{
			StayOnScreen(Params.Width, Params.Height);
			bBehindEverything = true;
		}
	}

	Title = Params.Title;
	hWindow = CreateWindowExW(
		0 /*dwExStyle*/, ToWide(Params.ClassName).CStr(), ToWide(Title).CStr(), WS_OVERLAPPEDWINDOW, position.x,
		position.y, Params.Width, Params.Height, nullptr /*hWndParent*/, nullptr /*hMenu*/, Params.hInst,
		this /*lpParam*/);

	if (!hWindow)   // TODO: move this if outside
	{
		platform::ShowErrorMessage("FRTEngine", "CreateWindow failed.");
	}

	// SW_SHOWDEFAULT shows it as the STARTUPINFO says (STARTF_USESHOWWINDOW), else as SW_SHOWNORMAL, which activates
	// it. A window that is not Interactive is shown without that. One that could not go off screen goes behind every
	// other window before it shows, and again after in case showing it raised it.
	constexpr UINT bottomFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
	if (bBehindEverything)
	{
		SetWindowPos(hWindow, HWND_BOTTOM, 0, 0, 0, 0, bottomFlags);
	}
	ShowWindow(hWindow, Params.Presence == EWindowPresence::Interactive ? SW_SHOWDEFAULT : SW_SHOWNOACTIVATE);
	if (bBehindEverything)
	{
		SetWindowPos(hWindow, HWND_BOTTOM, 0, 0, 0, 0, bottomFlags);
	}
	UpdateWindow(hWindow);

	// Raw mouse motion (WM_INPUT) for captured cameras: unaccelerated, and it keeps coming while
	// the cursor is clipped or hidden. Legacy mouse messages stay on - the UI needs them.
	RAWINPUTDEVICE mouse = {};
	mouse.usUsagePage = 0x01;   // generic desktop
	mouse.usUsage = 0x02;       // mouse
	mouse.dwFlags = 0;
	mouse.hwndTarget = hWindow;
	RegisterRawInputDevices(&mouse, 1, sizeof(mouse));
}

bool CWindow::IsForeground () const
{
	return GetForegroundWindow() == hWindow;
}

#if FRT_WITH_DEV_TOOLS
void CWindow::BringForward ()
{
	const bool bInteractive = Params.Presence == EWindowPresence::Interactive;
	if (IsIconic(hWindow))
	{
		ShowWindow(hWindow, bInteractive ? SW_RESTORE : SW_SHOWNOACTIVATE);
	}
	if (bInteractive)
	{
		// Windows may refuse it while the user works in another program; the taskbar button blinks then.
		SetForegroundWindow(hWindow);
	}
}
#endif

void CWindow::Maximize ()
{
	if (Params.Presence == EWindowPresence::Interactive)
	{
		ShowWindow(hWindow, SW_MAXIMIZE);
		return;
	}
	MONITORINFO monitor = { sizeof(monitor) };
	if (!GetMonitorInfo(PresenceMonitor(), &monitor))
	{
		return;
	}
	// Where DefWindowProc puts a maximized window (WM_GETMINMAXINFO): the work area with the sizing borders past its
	// edges, so the client area is the work area less the caption. The frame is { -border, -(border + caption),
	// border, border } at the window's DPI.
	RECT frame = {};
	AdjustWindowRectExForDpi(
		&frame, static_cast<DWORD>(GetWindowLongPtr(hWindow, GWL_STYLE)), FALSE,
		static_cast<DWORD>(GetWindowLongPtr(hWindow, GWL_EXSTYLE)), GetDpiForWindow(hWindow));
	const RECT& work = monitor.rcWork;
	PlaceUnobtrusively(
		RECT { work.left + frame.left, work.top - frame.bottom, work.right + frame.right, work.bottom + frame.bottom },
		0u);
}

HMONITOR CWindow::PresenceMonitor () const
{
	return Params.Presence == EWindowPresence::OffScreen
		? PrimaryMonitor()
		: MonitorFromWindow(hWindow, MONITOR_DEFAULTTONEAREST);
}

void CWindow::PlaceUnobtrusively (const RECT& Rect, UINT Flags)
{
	const int width = Rect.right - Rect.left;
	const int height = Rect.bottom - Rect.top;
	POINT position = { Rect.left, Rect.top };
	HWND insertAfter = nullptr;
	UINT order = SWP_NOZORDER;
	if (Params.Presence == EWindowPresence::OffScreen)
	{
		if (const std::optional<POINT> offScreen = FindOffScreenPosition(width, height))
		{
			position = *offScreen;
		}
		else
		{
			// Rect itself, on the primary monitor, behind every other window.
			StayOnScreen(width, height);
			insertAfter = HWND_BOTTOM;
			order = 0;
		}
	}
	SetWindowPos(
		hWindow, insertAfter, position.x, position.y, width, height,
		Flags | order | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
}

void CWindow::StayOnScreen (int Width, int Height)
{
	Params.Presence = EWindowPresence::NoActivate;
	log::Warning(
		"window",
		"no place off screen has the primary monitor's DPI for a {}x{} window: it stays on the screen, "
		"never activated, behind every other window",
		Width, Height);
}

void CWindow::SetImmersive (bool bInImmersive)
{
	if (bInImmersive == bImmersive)
	{
		return;
	}
	// Raymond Chen, "How do I switch a window between normal and fullscreen?"
	const bool bInteractive = Params.Presence == EWindowPresence::Interactive;
	if (bInImmersive)
	{
		MONITORINFO monitor = { sizeof(monitor) };
		if (!GetWindowPlacement(hWindow, &PlacementBeforeImmersive) || !GetWindowRect(hWindow, &RectBeforeImmersive)
			|| !GetMonitorInfo(PresenceMonitor(), &monitor))
		{
			return;
		}
		StyleBeforeImmersive = GetWindowLongPtr(hWindow, GWL_STYLE);
		SetWindowLongPtr(hWindow, GWL_STYLE, StyleBeforeImmersive & ~WS_OVERLAPPEDWINDOW);
		if (bInteractive)
		{
			SetWindowPos(
				hWindow, HWND_TOP, monitor.rcMonitor.left, monitor.rcMonitor.top,
				monitor.rcMonitor.right - monitor.rcMonitor.left, monitor.rcMonitor.bottom - monitor.rcMonitor.top,
				SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
		}
		else
		{
			PlaceUnobtrusively(monitor.rcMonitor, SWP_FRAMECHANGED);
		}
	}
	else
	{
		SetWindowLongPtr(hWindow, GWL_STYLE, StyleBeforeImmersive);
		if (bInteractive)
		{
			SetWindowPlacement(hWindow, &PlacementBeforeImmersive);
			SetWindowPos(
				hWindow, nullptr, 0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
		}
		else
		{
			SetWindowPos(
				hWindow, nullptr, RectBeforeImmersive.left, RectBeforeImmersive.top,
				RectBeforeImmersive.right - RectBeforeImmersive.left,
				RectBeforeImmersive.bottom - RectBeforeImmersive.top,
				SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
		}
	}
	bImmersive = bInImmersive;
}

void CWindow::ClipCursorToClientRect (int32 Left, int32 Top, int32 Right, int32 Bottom) const
{
	POINT topLeft = { Left, Top };
	POINT bottomRight = { Right, Bottom };
	ClientToScreen(hWindow, &topLeft);
	ClientToScreen(hWindow, &bottomRight);
	const RECT rect = { topLeft.x, topLeft.y, bottomRight.x, bottomRight.y };
	ClipCursor(&rect);
}

void CWindow::ReleaseCursorClip () const
{
	ClipCursor(nullptr);
}

Vector2i CWindow::GetCursorClientPosition () const
{
	POINT point = {};
	GetCursorPos(&point);
	ScreenToClient(hWindow, &point);
	return Vector2i(point.x, point.y);
}

#if FRT_WITH_DEV_TOOLS
void CWindow::AcceptDroppedFiles ()
{
	DragAcceptFiles(hWindow, TRUE);
}
#endif

void CWindow::SetCursorClientPosition (const Vector2i& Position) const
{
	POINT point = { Position.x, Position.y };
	ClientToScreen(hWindow, &point);
	SetCursorPos(point.x, point.y);
}

HWND CWindow::GetHandle () const
{
	return hWindow;
}

Vector2f CWindow::GetWindowSize () const
{
	return { static_cast<float>(Params.Width), static_cast<float>(Params.Height) };
}

void CWindow::SetDisplaySettings (const SDisplaySettings& NewSettings, const graphics::SDisplayOptions& Options)
{
	if (NewSettings == DisplaySettings)
	{
		return;
	}

	const bool bMonitorChangedInFullscreen =
		(NewSettings.MonitorIndex != DisplaySettings.MonitorIndex) && DisplaySettings.IsFullscreen();
	if (DisplaySettings.FullscreenMode != NewSettings.FullscreenMode || bMonitorChangedInFullscreen)
	{
		UpdateFullscreenMode(NewSettings.FullscreenMode, Options.OutputsRects[NewSettings.MonitorIndex]);
	}
	else if (NewSettings.ResolutionIndex != DisplaySettings.ResolutionIndex)
	{
		const auto& resolutions = Options.GetResolutions(static_cast<uint8>(NewSettings.MonitorIndex));
		const auto& [newSizeX, newSizeY] = resolutions[NewSettings.ResolutionIndex].Get();
		const Vector2u newSize { newSizeX, newSizeY };
		ResizeWithMove(newSize, Options.OutputsRects[NewSettings.MonitorIndex]);
	}
	else
	{
		// no changes to a window, but renderer still should react
		PostResizeEvent.Broadcast();
	}

	DisplaySettings = NewSettings;
}

// TODO: change physical resolution in fullscreen
void SetResolution (int width, int height, int refreshRate = 60)
{
	DEVMODE devMode = {};
	devMode.dmSize = sizeof(DEVMODE);
	devMode.dmPelsWidth = width;
	devMode.dmPelsHeight = height;
	devMode.dmBitsPerPel = 32;
	devMode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY;
	devMode.dmDisplayFrequency = refreshRate;

	ChangeDisplaySettings(&devMode, CDS_FULLSCREEN);
}

void CWindow::ResizeWithMove (const Vector2u& NewSize, const graphics::SRect& MonitorRect) const
{
	const auto [pos, size] = CalcPositionAndSize(NewSize, MonitorRect);
	MoveWindow(hWindow, pos.x, pos.y, size.x, size.y, true);
}

void CWindow::ResizeWithSetPos (const Vector2u& NewSize, const graphics::SRect& MonitorRect) const
{
	const auto [pos, size] = CalcPositionAndSize(NewSize, MonitorRect);
	SetWindowPos(hWindow, HWND_TOP, pos.x, pos.y, size.x, size.y, SWP_FRAMECHANGED | SWP_NOACTIVATE);
}

void CWindow::ResizeWithSetPos (const graphics::SRect& NewRect) const
{
	const auto [pos, size] = CalcPositionAndSize(NewRect);
	SetWindowPos(hWindow, HWND_TOP, pos.x, pos.y, size.x, size.y, SWP_FRAMECHANGED | SWP_NOACTIVATE);
}

void CWindow::UpdateFullscreenMode (EFullscreenMode NewFullscreenMode, const graphics::SRect& MonitorRect)
{
	if (NewFullscreenMode == EFullscreenMode::Fullscreen)
	{
		{
			// using guard doesn't look right...
			TGuardValue GuardIgnoreNextSizeEvent(bIgnoreNextSizeEvent, true);
			SetWindowLong(hWindow, GWL_STYLE, WS_POPUP | WS_VISIBLE);
		}
		ResizeWithSetPos(MonitorRect);
		ShowWindow(hWindow, SW_MAXIMIZE);
	}
	else if (NewFullscreenMode == EFullscreenMode::Borderless)
	{
		{
			TGuardValue GuardIgnoreNextSizeEvent(bIgnoreNextSizeEvent, true);
			SetWindowLong(hWindow, GWL_STYLE, WS_POPUP);
		}
		ResizeWithSetPos(MonitorRect);
		ShowWindow(hWindow, SW_MAXIMIZE);
	}
	else
	{
		{
			TGuardValue GuardIgnoreNextSizeEvent(bIgnoreNextSizeEvent, true);
			SetWindowLong(hWindow, GWL_STYLE, WS_OVERLAPPEDWINDOW);
		}
		ResizeWithSetPos(MonitorRect);
		ShowWindow(hWindow, SW_NORMAL);
	}
}

CWindow::SPosSize CWindow::CalcPositionAndSize (const Vector2u& NewSize, const graphics::SRect& MonitorRect)
{
	const int32 newX = (int32)(MonitorRect.Right - MonitorRect.Left) / 2 - NewSize.x / 2 + (int32)MonitorRect.Left;
	const int32 newY = (int32)(MonitorRect.Bottom - MonitorRect.Top) / 2 - NewSize.y / 2 + (int32)MonitorRect.Top;
	return SPosSize {
		.Position = { newX, newY },
		.Size = { (int32)NewSize.x, (int32)NewSize.y }
	};
}

CWindow::SPosSize CWindow::CalcPositionAndSize (const graphics::SRect& MonitorRect)
{
	return SPosSize {
		.Position = { (int32)MonitorRect.Left, (int32)MonitorRect.Top },
		.Size = { (int32)(MonitorRect.Right - MonitorRect.Left), (int32)(MonitorRect.Bottom - MonitorRect.Top) }
	};
}

void CWindow::UpdateTitle (FStringView NewTitleDetails) const
{
	SetWindowTextW(hWindow, ToWide(Title + NewTitleDetails).CStr());
}

void CWindow::RegisterWinAPIClass ()
{
	// RegisterClassExW copies the class name: it only has to outlive the call.
	const FWideString className = ToWide(Params.ClassName);
	WNDCLASSEXW wcex;

	wcex.cbSize = sizeof(WNDCLASSEXW);

	wcex.style = CS_HREDRAW | CS_VREDRAW | CS_OWNDC;
	wcex.lpfnWndProc = SetupMessageProcessing;
	wcex.cbClsExtra = 0;
	wcex.cbWndExtra = 0;
	wcex.hInstance = Params.hInst;
	wcex.hIcon = nullptr;           //LoadIcon(hInstance, MAKEINTRESOURCE(IDI_DEMO));
	wcex.hCursor = nullptr;         //LoadCursor(nullptr, IDC_ARROW);
	wcex.hbrBackground = nullptr;   //(HBRUSH)(COLOR_WINDOW+1);
	wcex.lpszMenuName = nullptr;    //MAKEINTRESOURCEW(IDC_DEMO);
	wcex.lpszClassName = className.CStr();
	wcex.hIconSm = nullptr;   //LoadIcon(wcex.hInstance, MAKEINTRESOURCE(IDI_SMALL));

	RegisterClassExW(&wcex);
}

LRESULT CWindow::SetupMessageProcessing (HWND hWindow, UINT message, WPARAM wParam, LPARAM lParam)
{
	// use create parameter passed in from CreateWindow() to store window class pointer at WinAPI side
	if (message == WM_NCCREATE)
	{
		// extract ptr to window class from creation data
		const CREATESTRUCTW* const pCreate = reinterpret_cast<CREATESTRUCTW*>(lParam);
		const auto pWnd = static_cast<CWindow*>(pCreate->lpCreateParams);
		// set WinAPI-managed user data to store ptr to window instance
		SetWindowLongPtr(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pWnd));
		// set message proc to normal (non-setup) handler now that setup is finished
		SetWindowLongPtr(hWindow, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&CWindow::HandleMessageProcessing));
		// forward message to window instance handler
		return pWnd->WindowProcessMessage(hWindow, message, wParam, lParam);
	}
	// if we get a message before the WM_NCCREATE message, handle with default handler
	return DefWindowProc(hWindow, message, wParam, lParam);
}

LRESULT CWindow::HandleMessageProcessing (HWND hWindow, UINT message, WPARAM wParam, LPARAM lParam)
{
	// retrieve ptr to window instance
	const auto pWnd = reinterpret_cast<CWindow*>(GetWindowLongPtr(hWindow, GWLP_USERDATA));
	// forward message to window instance handler
	return pWnd->WindowProcessMessage(hWindow, message, wParam, lParam);
}

LRESULT CALLBACK CWindow::WindowProcessMessage (HWND hWnd, UINT Message, WPARAM wParam, LPARAM lParam)
{
	input::HandleWin32Message(hWnd, Message, wParam, lParam);
	extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler (HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
	if (ImGui_ImplWin32_WndProcHandler(hWnd, Message, wParam, lParam))
	{
		return true;
	}

	switch (Message)
	{
		// WM_ACTIVATE is sent when the window is activated or deactivated.
		// We pause the game when the window is deactivated and unpause it
		// when it becomes active.
		case WM_ACTIVATE:
		{
			if (LOWORD(wParam) == WA_INACTIVE)
			{
				// TODO:
				// mAppPaused = true;
				// mTimer.Stop();
				if (DisplaySettings.IsFullscreen())
				{
					ShowWindow(hWindow, SW_MINIMIZE);
				}
				PostLoseFocusEvent.Broadcast();
			}
			else
			{
				// TODO:
				// mAppPaused = false;
				// mTimer.Start();
				// Only un-minimise: an unconditional restore would also un-maximise the window on
				// every activation.
				if (IsIconic(hWindow))
				{
					ShowWindow(hWindow, SW_RESTORE);
				}
				PostGainFocusEvent.Broadcast();
			}
			// DefWindowProc is what gives the window keyboard focus on activation.
			return DefWindowProc(hWnd, Message, wParam, lParam);
		}

		// A tapped Alt would otherwise enter the system menu's modal loop and freeze the frame.
		case WM_SYSCOMMAND:
		{
			if ((wParam & 0xFFF0) == SC_KEYMENU)
			{
				return 0;
			}
			return DefWindowProc(hWnd, Message, wParam, lParam);
		}

		// Sent when the window moves to a monitor with a different scaling factor (the
		// process is per-monitor DPI aware, so Windows does not rescale us on its own).
		// Adopting the suggested rect keeps the window the same physical size; the
		// resulting WM_SIZE drives the swapchain resize as usual.
		case WM_DPICHANGED:
		{
			const RECT* SuggestedRect = reinterpret_cast<const RECT*>(lParam);
			SetWindowPos(
				hWnd, nullptr, SuggestedRect->left, SuggestedRect->top, SuggestedRect->right - SuggestedRect->left,
				SuggestedRect->bottom - SuggestedRect->top, SWP_NOZORDER | SWP_NOACTIVATE);
			return 0;
		}

		// WM_SIZE is sent when the user resizes the window.
		case WM_SIZE:
			if (bIgnoreNextSizeEvent)
			{
				return 0;
			}

			// Save the new client area dimensions.
			Params.Width = LOWORD(lParam);
			Params.Height = HIWORD(lParam);
			if (wParam == SIZE_MINIMIZED)
			{
				bMinimized = true;
				PostMinimizeEvent.Broadcast();
				return 0;
			}
			else if (wParam == SIZE_MAXIMIZED)
			{
				// mMaximized = true;
				PostResizeEvent.Broadcast();
			}
			else if (wParam == SIZE_RESTORED)
			{
				// Restoring from minimized state?
				if (bMinimized)
				{
					bMinimized = false;
					PostRestoreFromMinimizeEvent.Broadcast();
					return 0;
				}

				/*
				// Restoring from maximized state?
				else if( mMaximized )
				{
					mAppPaused = false;
					mMaximized = false;
					OnResize();
				}
				else if( mResizing )
				{
					// If user is dragging the resize bars, we do not resize 
					// the buffers here because as the user continuously 
					// drags the resize bars, a stream of WM_SIZE messages are
					// sent to the window, and it would be pointless (and slow)
					// to resize for each WM_SIZE message received from dragging
					// the resize bars.  So instead, we reset after the user is 
					// done resizing the window and releases the resize bars, which 
					// sends a WM_EXITSIZEMOVE message.
				}
				else // API call such as SetWindowPos or mSwapChain->SetFullscreenState.
				*/
				{
					PostResizeEvent.Broadcast();
				}
			}
			return 0;

#if FRT_WITH_DEV_TOOLS
		// The close box, Alt+F4, the taskbar, another program that asks. DefWindowProc destroys the window.
		case WM_CLOSE:
		{
			if (CloseRequestEvent.IsEmpty())
			{
				return DefWindowProc(hWnd, Message, wParam, lParam);
			}
			CloseRequestEvent.Broadcast();
			return 0;
		}

		case WM_DROPFILES:
		{
			const HDROP drop = reinterpret_cast<HDROP>(wParam);
			DroppedFiles_D dropped;
			POINT point = {};
			(void)DragQueryPoint(drop, &point);
			dropped.Point = Vector2i(point.x, point.y);
			const UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0u);
			for (UINT i = 0u; i < count; ++i)
			{
				std::vector<WCHAR> name(DragQueryFileW(drop, i, nullptr, 0u) + 1u);   // with its terminator
				(void)DragQueryFileW(drop, i, name.data(), static_cast<UINT>(name.size()));
				dropped.Files.emplace_back(name.data());
			}
			DragFinish(drop);
			PostDropFilesEvent.Broadcast(dropped);
			return 0;
		}
#endif

		// WM_EXITSIZEMOVE is sent when the user grabs the resize bars.
		/* TODO:
		case WM_ENTERSIZEMOVE:
			mAppPaused = true;
			mResizing  = true;
			mTimer.Stop();
			return 0;
		*/

		// WM_EXITSIZEMOVE is sent when the user releases the resize bars.
		// Here we reset everything based on the new window dimensions.
		/* TODO:
		case WM_EXITSIZEMOVE:
			mAppPaused = false;
			mResizing  = false;
			mTimer.Start();
			OnResize();
			return 0;
		*/

		// WM_DESTROY is sent when the window is being destroyed.
		/* TODO:
		case WM_DESTROY:
			PostQuitMessage(0);
			return 0;
		*/

		// The WM_MENUCHAR message is sent when a menu is active and the user presses
		// a key that does not correspond to any mnemonic or accelerator key.
		case WM_MENUCHAR:
			// Don't beep when we alt-enter.
			return MAKELRESULT(0, MNC_CLOSE);

		// Catch this message so to prevent the window from becoming too small.
		case WM_GETMINMAXINFO:
			((MINMAXINFO*)lParam)->ptMinTrackSize.x = 200;
			((MINMAXINFO*)lParam)->ptMinTrackSize.y = 200;
			return 0;

		case WM_COMMAND:
		{
			return DefWindowProc(hWnd, Message, wParam, lParam);
		}
		// case WM_PAINT:
		// 	{
		// 		PAINTSTRUCT ps;
		// 		HDC hdc = BeginPaint(hWnd, &ps);
		// 		// TODO: Add any drawing code that uses hdc here...
		// 		EndPaint(hWnd, &ps);
		// 	}
		// 	break;
		//TODO: case WM_DISPLAYCHANGE :
		case WM_DESTROY: PostQuitMessage(0); break;
		default: return DefWindowProc(hWnd, Message, wParam, lParam);
	}
	return 0;
}

NAMESPACE_FRT_END
