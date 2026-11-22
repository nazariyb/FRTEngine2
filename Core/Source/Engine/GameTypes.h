#pragma once

#include "Reflect/TypeDesc.h"


namespace frt::assets
{
class IAssetBuilder;
class IAssetImporter;
class IAssetType;
class IDataValidator;

/**
 * The registrar members for the asset system's interfaces (M6 decision 2): each a POD like reflect::STypeRegistrar, the
 * same in every configuration, whose inline Add returns false when Register is null - a member Core leaves empty (the dev
 * members in Release) - or when Core refused the object. A refused registration never fails a module load; the host
 * counts it apart from the refused types (CGameModule::GetAssetRegistrations). Core fills them in CGameModule's one
 * assembly (Engine/GameModule.cpp) through an adapter per interface: MakeAssetTypeRegistrar (Assets/Runtime/AssetType.h),
 * MakeImporterRegistrar (Pipeline/Importers/AssetImporter.h), MakeBuilderRegistrar (Pipeline/Builders/AssetBuilder.h),
 * MakeValidatorRegistrar (Validation/DataValidator.h). The objects belong to the module; Core forgets them at its release
 * barrier (Engine/Engine.h, CCoreModuleReleaseListener).
 */

// Game asset types: refused in every v9 registration with a log line naming M9a (IAssetType changes in M8 and M9a, so game
// asset types open with ABI v10). Game importers and builders produce records of Core asset types instead.
struct SAssetTypeRegistrar
{
	void* Context = nullptr;
	bool (*Register) (void* Context, const IAssetType* Type) = nullptr;

	bool Add (const IAssetType& Instance) const { return Register != nullptr && Register(Context, &Instance); }
};

// Game importers (dev builds; null in Release): appended after Core's in the importer table.
struct SImporterRegistrar
{
	void* Context = nullptr;
	bool (*Register) (void* Context, const IAssetImporter* Importer) = nullptr;

	bool Add (const IAssetImporter& Instance) const { return Register != nullptr && Register(Context, &Instance); }
};

// Game builders (dev builds; null in Release): the builder registry's, keyed with the module's CodeStamp (decision 55).
struct SBuilderRegistrar
{
	void* Context = nullptr;
	bool (*Register) (void* Context, const IAssetBuilder* Builder) = nullptr;

	bool Add (const IAssetBuilder& Instance) const { return Register != nullptr && Register(Context, &Instance); }
};

// Game cross-asset validators (dev builds; null in Release): run by `assets validate` and the cook (§6.8 layer 3).
struct SValidatorRegistrar
{
	void* Context = nullptr;
	bool (*Register) (void* Context, const IDataValidator* Validator) = nullptr;

	bool Add (const IDataValidator& Instance) const { return Register != nullptr && Register(Context, &Instance); }
};
}


namespace frt
{
/**
 * What a game module's GameInstance::RegisterTypes receives (FRT_IMPLEMENT_GAME_MODULE's FrtRegisterGameTypes export,
 * design §6.1): a table of registrars, so a module registers its reflected types and its asset-system objects without
 * importing a Core symbol:
 *     FRT_REGISTER_TYPES(Registrar.Types, EDamageType, SFireMode, SWeaponData);   // type lists
 *     Registrar.Importers.Add(GMyImporter);                                      // one object each, no macro
 *     Registrar.Builders.Add(GMyBuilder);
 *     Registrar.Validators.Add(GMyValidator);
 *
 * Module ABI (FRT_GAME_API_VERSION 9, M6 decision 2): { Types; AssetTypes; Importers; Builders; Validators; }, 80 bytes,
 * identical in every configuration, Release included, so FRT_WITH_DEV_TOOLS never changes it: Importers, Builders and
 * Validators are left null in Release, and AssetTypes refuses every registration until ABI v10 (M9a).
 */
struct SGameTypeRegistrar
{
	reflect::STypeRegistrar Types;
	assets::SAssetTypeRegistrar AssetTypes;
	assets::SImporterRegistrar Importers;
	assets::SBuilderRegistrar Builders;
	assets::SValidatorRegistrar Validators;
};
}
