#pragma once

#include "BlankData.h"
#include "GameInstance.h"
#include "Engine/GameTypes.h"


// The game: builds its world - a floor, two shapes and a light under the sky - from its data (Content/Data, BlankData.h).
// BeginPlay, Tick and EndPlay (GameInstance.h) are where it would run.
class BlankGame final : public frt::GameInstance
{
public:
	// Its reflected types: the scene and its shapes' rows (BlankData.h); the enum a row holds comes with them.
	static void RegisterTypes (frt::SGameTypeRegistrar& Registrar)
	{
		FRT_REGISTER_TYPES(Registrar.Types, SBlankSceneData, SBlankShapeRow);
	}

	virtual void BuildWorld (const frt::SGameContext& Context) override;
};
