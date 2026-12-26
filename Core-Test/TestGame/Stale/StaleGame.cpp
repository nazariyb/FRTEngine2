// Core-TestGameStale (Core-Test/TestGame/TestGame.h): a game module as a build against the engine of the ABI version
// before this one left it. FRT_GAME_MODULE_ABI expands where FRT_IMPLEMENT_GAME_MODULE is used, so redefining the version
// first makes FrtGameModuleAbi report the old one, as a stale DLL in a project's Binaries would: CGameModule must refuse
// it with the message naming the version's README note, ending "rebuild it" (M9a decision 1).
#include "GameInstance.h"
#include "Engine/GameModule.h"


namespace
{
class CStaleGame final : public frt::GameInstance
{
public:
	virtual void BuildWorld (const frt::SGameContext& /*Context*/) override {}
};
}


#undef FRT_GAME_API_VERSION
#define FRT_GAME_API_VERSION 10u

FRT_IMPLEMENT_GAME_MODULE(CStaleGame)
