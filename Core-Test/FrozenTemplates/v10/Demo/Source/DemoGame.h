#pragma once

#include "GameInstance.h"
#include "Input/InputMapEvaluator.h"   // MIGRATION v11: instead of the forward declaration of SInputActionMapAsset


// The demo: a static showcase scene (Sponza, models, a skylight portal) with a fly-through
// camera on RMB + WASD.
class DemoGame final : public frt::GameInstance
{
public:
	// Its reflected types (data assets, table rows): none yet. FRT_REGISTER_TYPES(Registrar.Types, ...) adds them.
	static void RegisterTypes (frt::SGameTypeRegistrar& /*Registrar*/) {}

	void BuildWorld (const frt::SGameContext& Context) override;
	void BeginPlay (const frt::SGameContext& Context) override;
	void Tick (const frt::SGameContext& Context, const frt::SGameFrame& Frame) override;

private:
	// MIGRATION v11: the evaluator, instead of FlyActions, a pointer to the engine's map.
	frt::input::CInputMapEvaluator FlyInput;   // IAM_Editor: RMB + WASD fly camera
};
