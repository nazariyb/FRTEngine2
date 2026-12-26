#pragma once

#include <filesystem>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Containers/String.h"
#include "Platform/ModuleRelease.h"


/**
 * The project's generated JSON Schema of `.frt` documents (design §6.8, §13.3; M5 piece N5b): <project>/Local/Schemas/
 * frt.schema.json, Core's types and the game module's (Reflect/JsonSchemaWriter.h), which the IDE hints of `FRT.bat
 * setup` point at. It is a local file, never committed: `FRT.bat assets schemas` writes it on request, and the editor
 * that owns the project keeps it current, so a game type's new field is known to the IDE once its module reloads.
 *
 * CProjectSchemaHook is that editor's module-release listener: after a game-module load whose SModuleLoadInfo names
 * changed types (a type new, gone, or with another schema record: a SchemaHash, a default, a layout), and once at the
 * editor's start (Refresh), it writes the schema when its bytes differ from the file's. Only for the project's writer
 * (EOwnerRole::Writer) in a run nobody scripts: a read-only host, a guest and every scripted run (the smoke test's
 * scratch-copy writer included) write nothing.
 */
namespace frt
{
class CGameModule;

// <project>/Local/Schemas/frt.schema.json.
[[nodiscard]] FRT_CORE_API std::filesystem::path GetProjectSchemaPath (const std::filesystem::path& ProjectRoot);

/**
 * The project schema's bytes: WriteJsonSchema over Core's types and Module's (Module empty: Core's alone) with the default
 * title, exactly what `FRT.bat assets schemas` writes in a project. False, with OutError, in a build without editor data
 * and wherever WriteJsonSchema refuses. Main thread (reads the type registry).
 */
[[nodiscard]] FRT_CORE_API bool MakeProjectSchema (FStringView Module, FString& Out, FString* OutError = nullptr);

enum class EProjectSchemaWrite : uint8
{
	Written,     // the file held other bytes, or none
	Unchanged,   // it held these bytes (CRs in a working copy count as none)
	Failed,      // the schema could not be made, or written (OutError says why)
};

// MakeProjectSchema, then platform::WriteFileAtomic of <project>/Local/Schemas/frt.schema.json when its bytes differ.
[[nodiscard]] FRT_CORE_API EProjectSchemaWrite WriteProjectSchema (
	const std::filesystem::path& ProjectRoot,
	FStringView Module,
	FString* OutError = nullptr);


struct SProjectSchemaHookDesc
{
	std::filesystem::path ProjectRoot;
	const CGameModule* Module = nullptr;                      // the engine's (CEngine::GetGameModule); its types while IsLoaded
	assets::EOwnerRole Role = assets::EOwnerRole::ReadOnly;   // how the host stands to the project (ClaimAssetOwnership)
	bool bScripted = false;                                   // CAutomation::IsScriptedRun
};


class FRT_CORE_API CProjectSchemaHook final : private platform::IModuleReleaseListener
{
public:
	// Adds itself as a module-release listener when it writes at all (IsEnabled); main thread.
	explicit CProjectSchemaHook (SProjectSchemaHookDesc Desc);
	virtual ~CProjectSchemaHook () override;
	CProjectSchemaHook (const CProjectSchemaHook&) = delete;
	CProjectSchemaHook& operator= (const CProjectSchemaHook&) = delete;

	// Only the project's writer regenerates, and never in a scripted run.
	[[nodiscard]] static constexpr bool IsEnabledFor (assets::EOwnerRole Role, bool bScripted) noexcept
	{
		return Role == assets::EOwnerRole::Writer && !bScripted;
	}

	[[nodiscard]] bool IsEnabled () const noexcept { return bEnabled; }

	// Writes the schema now if its bytes differ (the editor's start: the first load happened before the hook existed).
	// Unchanged when disabled or without a loaded module.
	EProjectSchemaWrite Refresh ();

	// Files written so far (Written outcomes), and the last failure's message.
	[[nodiscard]] uint32 GetWriteCount () const noexcept { return Writes; }
	[[nodiscard]] const FString& GetLastErrorText () const noexcept { return LastError; }

private:
	virtual void OnModuleRelease (
		platform::EModuleReleasePhase /*Phase*/,
		const platform::SModuleImage& /*Image*/) override
	{}

	virtual void OnModuleLoaded (const platform::SModuleLoadInfo& Info) override;

	SProjectSchemaHookDesc Desc;
	bool bEnabled = false;
	bool bListening = false;
	uint32 Writes = 0u;
	FString LastError;
};
}
