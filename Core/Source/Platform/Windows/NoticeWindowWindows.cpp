#include "Platform/NoticeWindow.h"

#if FRT_WITH_DEV_TOOLS
#include <stop_token>
#include <utility>

#include "Containers/WideString.h"
#include "Platform/Process.h"
#include "Platform/Thread.h"
#include "Platform/Windows/WindowsCommon.h"


namespace frt::platform
{
namespace
{
constexpr DWORD kStepMs = 50u;   // how soon it goes
constexpr DWORD kTextMs = 250u;

// Whoever started this process said that its windows come up as usual.
[[nodiscard]] bool IsStartedToBeSeen ()
{
	STARTUPINFOW info = { .cb = sizeof(info) };
	GetStartupInfoW(&info);
	return (info.dwFlags & STARTF_USESHOWWINDOW) == 0u || info.wShowWindow == SW_SHOWNORMAL
		|| info.wShowWindow == SW_SHOWMAXIMIZED || info.wShowWindow == SW_SHOW || info.wShowWindow == SW_SHOWDEFAULT;
}

// Hidden still, in the middle of the main monitor: a frame with a title and no buttons, and in it the line.
[[nodiscard]] HWND MakeWindow (const FString& Title, HFONT Font, UINT Dpi, HWND& OutLine)
{
	constexpr DWORD style = WS_POPUP | WS_CAPTION;
	constexpr DWORD exStyle = WS_EX_NOACTIVATE | WS_EX_APPWINDOW;
	const int width = MulDiv(560, static_cast<int>(Dpi), 96);
	const int height = MulDiv(72, static_cast<int>(Dpi), 96);
	RECT frame = { 0, 0, width, height };
	AdjustWindowRectExForDpi(&frame, style, FALSE, exStyle, Dpi);
	RECT desk = {};
	SystemParametersInfoW(SPI_GETWORKAREA, 0u, &desk, 0u);
	const int x = (desk.left + desk.right - (frame.right - frame.left)) / 2;
	const int y = (desk.top + desk.bottom - (frame.bottom - frame.top)) / 2;
	const HWND window = CreateWindowExW(
		exStyle, WC_DIALOG, ToWide(Title).CStr(), style, x, y, frame.right - frame.left, frame.bottom - frame.top,
		nullptr, nullptr, nullptr, nullptr);
	if (window != nullptr)
	{
		constexpr DWORD line = WS_CHILD | WS_VISIBLE | SS_CENTER | SS_CENTERIMAGE | SS_NOPREFIX | SS_ENDELLIPSIS;
		OutLine = CreateWindowExW(0u, L"STATIC", L"", line, 0, 0, width, height, window, nullptr, nullptr, nullptr);
		SendMessageW(OutLine, WM_SETFONT, reinterpret_cast<WPARAM>(Font), FALSE);
	}
	return window;
}

void ShowUntil (
	const std::stop_token& Stop,
	const FString& Title,
	uint32 DelayMs,
	const std::function<FString()>& MakeText)
{
	ConfigureThread("FRT Notice", EThreadPriority::Normal);
	for (uint32 waited = 0u; waited < DelayMs; waited += kStepMs)
	{
		if (Stop.stop_requested())
		{
			return;
		}
		Sleep(kStepMs);
	}
	SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);   // the process sets its own only later
	const UINT dpi = GetDpiForSystem();
	NONCLIENTMETRICSW metrics = { .cbSize = sizeof(metrics) };
	SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0u, dpi);
	const HFONT font = CreateFontIndirectW(&metrics.lfMessageFont);
	HWND line = nullptr;
	if (const HWND window = MakeWindow(Title, font, dpi, line); window != nullptr)
	{
		SetWindowTextW(line, ToWide(MakeText()).CStr());
		ShowWindow(window, SW_SHOWNOACTIVATE);
		uint64 textMs = GetTickCount64();
		while (!Stop.stop_requested())
		{
			MsgWaitForMultipleObjects(0u, nullptr, FALSE, kStepMs, QS_ALLINPUT);
			for (MSG message = {}; PeekMessageW(&message, nullptr, 0u, 0u, PM_REMOVE);)
			{
				DispatchMessageW(&message);
			}
			if (GetTickCount64() - textMs >= kTextMs)
			{
				SetWindowTextW(line, ToWide(MakeText()).CStr());
				textMs = GetTickCount64();
			}
		}
		DestroyWindow(window);
	}
	DeleteObject(font);
}
}


NoticeWindow_T::NoticeWindow_T (FString Title, uint32 DelayMs, std::function<FString()> MakeText)
{
	if (!IsUnattended() && IsStartedToBeSeen())
	{
		Thread = std::jthread([title = std::move(Title), DelayMs, makeText = std::move(MakeText)] (
			const std::stop_token& Stop)
		{
			ShowUntil(Stop, title, DelayMs, makeText);
		});
	}
}
}
#endif
