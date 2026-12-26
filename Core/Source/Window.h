#pragma once

#include <filesystem>
#include <vector>

#include <Windows.h>

#include "Core.h"
#include "Containers/String.h"
#include "Functional/MulticastDelegate.h"
#include "Graphics/Render/RenderCommonTypes.h"
#include "Math/Math.h"
#include "User/UserSettings.h"


NAMESPACE_FRT_START


namespace graphics
{
struct SDisplayOptions;
}


// How a window treats whoever works at this desktop. A scripted run (Engine/Automation.h) must not get in their
// way: CEngine::StartUp makes its window OffScreen, or NoActivate with [Automation] Visible=1.
enum class EWindowPresence : uint8
{
	// Shown, activated, raised and maximized as asked: someone works in it.
	Interactive,
	// Shown without being activated, and never activated or raised later: it never takes the keyboard focus, and goes
	// behind whatever the person clicks next. Win32 has no maximize that does not activate (SW_MAXIMIZE is
	// SW_SHOWMAXIMIZED), so Maximize gives it a maximized window's rectangle without the maximized state.
	NoActivate,
	// NoActivate, and on no monitor: opened past an edge of the virtual screen, where the primary monitor is still the
	// nearest one or, failing that, the nearest one has the primary's DPI, so it has the primary's DPI and therefore
	// the client size it would have there. A maximize and immersive mode give it the sizes they would give on the
	// primary monitor and leave it off screen. Where no such place exists for its size (other monitors around the
	// primary that scale differently), it becomes NoActivate behind every other window, and the log says so.
	OffScreen,
};


struct FRT_CORE_API SWindowParams
{
	HINSTANCE hInst = nullptr;
	int StartX = 0;
	int StartY = 0;
	int Width = 0;
	int Height = 0;

	FString ClassName;
	FString Title = "FRTEngine";
	EWindowPresence Presence = EWindowPresence::Interactive;
};


#if FRT_WITH_DEV_TOOLS
// Files that someone dropped on a window, and where.
struct DroppedFiles_D
{
	std::vector<std::filesystem::path> Files;
	Vector2i Point;   // client pixels
};
#endif


class FRT_CORE_API CWindow
{
public:
	CWindow () = delete;
	~CWindow ();

	CWindow (const CWindow&) = delete;
	CWindow (CWindow&&) = delete;
	CWindow& operator= (const CWindow&) = delete;
	CWindow& operator= (CWindow&&) = delete;

	CWindow (const SWindowParams& Params);

	HWND GetHandle () const;
	Vector2f GetWindowSize () const;

	// TODO: probably options should be saved in Window?
	void SetDisplaySettings (const SDisplaySettings& NewSettings, const graphics::SDisplayOptions& Options);
	void UpdateTitle (FStringView NewTitleDetails) const;

	// The window is the foreground (active) window: input reaches it.
	bool IsForeground () const;
	// Back from the taskbar and in front of the other windows: somebody is asked something here. A window that is not
	// Interactive is neither activated nor raised.
	void BringForward ();

	EWindowPresence GetPresence () const { return Params.Presence; }

	// Maximized over the window's monitor, the primary one for an OffScreen window (an editor that opens a project).
	// Only an Interactive window gets the maximized state; any other gets the rectangle a maximized window has there -
	// its sizing borders past the work area's edges, its caption inside - so its client area, and every capture of its
	// back buffer, is the same size.
	void Maximize ();

	// Borderless fullscreen over the window's monitor, and back to the exact previous placement
	// (Unreal's immersive mode, the editor's F11). Never DXGI exclusive: tools must survive focus
	// changes. The swap chain follows through the regular WM_SIZE path. A window that is not
	// Interactive is neither activated nor raised, and an OffScreen one stays off screen at the
	// primary monitor's size.
	void SetImmersive (bool bImmersive);
	bool IsImmersive () const { return bImmersive; }

#if FRT_WITH_DEV_TOOLS
	// From now on files can be dropped on it (PostDropFilesEvent); before, whoever drags some over it is shown that they
	// cannot.
	void AcceptDroppedFiles ();
#endif

	// ---- cursor capture (a viewport flying its camera) ----
	// Client-area rectangle, in client pixels; the cursor cannot leave it until released.
	void ClipCursorToClientRect (int32 Left, int32 Top, int32 Right, int32 Bottom) const;
	void ReleaseCursorClip () const;
	Vector2i GetCursorClientPosition () const;
	void SetCursorClientPosition (const Vector2i& Position) const;

protected:
	void RegisterWinAPIClass ();

	static LRESULT CALLBACK SetupMessageProcessing (HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam);
	static LRESULT CALLBACK HandleMessageProcessing (HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam);
	LRESULT CALLBACK WindowProcessMessage (HWND hWnd, UINT Message, WPARAM wParam, LPARAM lParam);

	// Gives a window that is not Interactive the rectangle Rect (window coordinates, frame included) without
	// activating or raising it: there when it is NoActivate, Rect's size off screen when it is OffScreen, and Rect
	// behind every other window when no place off screen has the primary monitor's DPI for that size (StayOnScreen).
	void PlaceUnobtrusively (const RECT& Rect, UINT Flags);
	// The monitor whose sizes Maximize and immersive mode take: the primary for an OffScreen window, else the nearest.
	HMONITOR PresenceMonitor () const;
	// An OffScreen window that cannot be off screen at Width x Height with the primary monitor's DPI is NoActivate from
	// then on; logged.
	void StayOnScreen (int Width, int Height);

	void ResizeWithMove (const Vector2u& NewSize, const graphics::SRect& MonitorRect) const;
	void ResizeWithSetPos (const Vector2u& NewSize, const graphics::SRect& MonitorRect) const;
	void ResizeWithSetPos (const graphics::SRect& NewRect) const;
	void UpdateFullscreenMode (EFullscreenMode NewFullscreenMode, const graphics::SRect& MonitorRect);


	struct SPosSize
	{
		Vector2i Position;
		Vector2i Size;
	};


	static SPosSize CalcPositionAndSize (const Vector2u& NewSize, const graphics::SRect& MonitorRect);
	static SPosSize CalcPositionAndSize (const graphics::SRect& MonitorRect);

public:
	TMulticastDelegate<> PostResizeEvent;
	TMulticastDelegate<> PostLoseFocusEvent;
	TMulticastDelegate<> PostGainFocusEvent;
	TMulticastDelegate<> PostMinimizeEvent;
	TMulticastDelegate<> PostRestoreFromMinimizeEvent;
#if FRT_WITH_DEV_TOOLS
	/**
	 * Someone wants to close the window: its close box, Alt+F4, the taskbar. With a subscriber it stays open, and the program
	 * goes on until the subscriber ends it (CEngine::RequestQuit), so what is unsaved can be asked about first. Without one
	 * it closes, and ends the program.
	 */
	TMulticastDelegate<> CloseRequestEvent;
	// Files were dropped on it (AcceptDroppedFiles).
	TMulticastDelegate<const DroppedFiles_D&> PostDropFilesEvent;
#endif

protected:
	SWindowParams Params;
	HWND hWindow;
	SDisplaySettings DisplaySettings;
	bool bMinimized = false;
	bool bIgnoreNextSizeEvent = false;
	bool bImmersive = false;
	WINDOWPLACEMENT PlacementBeforeImmersive = { sizeof(WINDOWPLACEMENT) };
	// What a window that is not Interactive goes back to: SetWindowPlacement would activate it, and move one that is on
	// no monitor onto one.
	RECT RectBeforeImmersive = {};
	LONG_PTR StyleBeforeImmersive = 0;

	FString Title;
};


NAMESPACE_FRT_END
