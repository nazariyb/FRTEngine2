#pragma once

#include <cstdio>
#include <exception>
#include <memory>

#include "CoreTypes.h"
#include "Exception.h"
#include "Containers/String.h"


namespace frt
{
class CEngine;
class CGameModule;
class CWorldScene;
class GameInstance;
struct SGameContext;
struct SGameInput;
}


namespace frt::assets
{
class CLoadSet;
}


namespace frt::editor
{
// Runs a call into game code. Whatever it throws ends up in the log, never in the editor.
template <typename TCall>
bool CallGame (FStringLiteral What, TCall&& Call)
{
	try
	{
		Call();
		return true;
	}
	catch (const ::frt::Exception& e)
	{
		std::printf(
			"[game] %s failed: %s %d : %s\n", What.CStr(), e.What(), static_cast<int>(e.GetErrorCode()),
			e.GetErrorDescription().CStr());
	}
	catch (const std::exception& e)
	{
		// what() is in whatever encoding the thrower chose (the standard library's is the process
		// code page, UTF-8 under the engine's manifest): ill-formed bytes print as U+FFFD.
		std::printf("[game] %s failed: %s\n", What.CStr(), FString::FromUtf8Lossy(e.what()).CStr());
	}
	catch (...)
	{
		std::printf("[game] %s failed: unknown exception\n", What.CStr());
	}
	return false;
}


/**
 * Play mode (Unity's Play button, Unreal's Play In Editor): the game running inside the editor
 * on a copy of the edited world.
 *
 * Begin duplicates the edit world (CWorldScene::Clone) and creates a fresh game instance; End
 * drops both. Nothing a session does can reach the edit world, so there is no restore step to
 * get wrong, and every session starts from the same state - including the game's own, since
 * its instance is new each time (the role of Unity's domain reload).
 *
 * The session's game time is the copy's SWorldClock: pausing or stepping it stops or advances
 * the game alone, while the editor, its cameras and rendering run on. A game that throws ends
 * its session instead of taking the editor down.
 *
 * What the session loads it holds in its own load set, SessionAssets ("Play", design §10.5),
 * which the game sees as SGameContext::WorldAssets from BeginPlay to EndPlay: created in Begin,
 * emptied and dropped in End once the game and the world are gone, so nothing a session loaded
 * stays resident through it.
 */
class CPlaySession
{
public:
	// The game comes from the engine's game module (CEngine::GetGameModule).
	explicit CPlaySession (CEngine& Engine);
	~CPlaySession ();
	CPlaySession (const CPlaySession&) = delete;
	CPlaySession& operator= (const CPlaySession&) = delete;

	// Between frames. False if the game failed to begin (logged; no session runs).
	bool Begin (const CWorldScene& EditWorld, bool bStartPaused);
	void End ();

	bool IsPlaying () const { return Game != nullptr; }
	bool IsPaused () const;
	void SetPaused (bool bPaused);
	// Pauses, and advances the next frame by one fixed game step.
	void Step ();

	// The session's world; null outside play mode.
	CWorldScene* GetWorld () const { return World.get(); }

	// One frame: the world's clock, the game's tick, the world's update. False if the game
	// threw (logged): the session should end.
	bool Tick (float RealDeltaSeconds, const SGameInput& Input);

	// What the game's BeginPlay, Tick and EndPlay receive: the session's world, and SessionAssets as WorldAssets. While
	// playing only. Public so the smoke test can load through it as game code would (V22).
	SGameContext MakeContext () const;

private:
	CEngine& Engine;
	const CGameModule& Module;
	std::unique_ptr<assets::CLoadSet> SessionAssets;
	std::unique_ptr<CWorldScene> World;
	std::unique_ptr<GameInstance> Game;
};
}
