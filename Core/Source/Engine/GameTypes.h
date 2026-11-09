#pragma once

#include "Reflect/TypeDesc.h"


namespace frt
{
/**
 * What a game module's GameInstance::RegisterTypes receives (FRT_IMPLEMENT_GAME_MODULE's FrtRegisterGameTypes export,
 * design §6.1): a table of registrars, so a module registers its reflected types without importing a Core symbol -
 * FRT_REGISTER_TYPES(Registrar.Types, EDamageType, SFireMode, SWeaponData) calls through Types.Register.
 *
 * Module ABI (FRT_GAME_API_VERSION 8): the layout is identical in every configuration, Release included, so
 * FRT_WITH_DEV_TOOLS never changes it. The importer, builder and validator registrars arrive with their interfaces in M6
 * (ABI v9).
 */
struct SGameTypeRegistrar
{
	reflect::STypeRegistrar Types;
};
}
