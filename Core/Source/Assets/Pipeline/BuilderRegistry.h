#pragma once

#include <memory>
#include <optional>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Platform/ModuleImage.h"


namespace frt::reflect
{
struct SRegisterContext;
}


/**
 * The builder registry (AssetManager-Design §7.2, the registry table of §6.1; M6 decisions 2, 15, 55; piece C6): every
 * IAssetBuilder by its stable name.
 *
 * Two origins. Core's builders (Raw here; DataAsset and DataTable from H6, Material from M7's B7, through RegisterCore)
 * each have a row in Assets/BuilderVersions.inl, whose version and source guard key their steps (BuilderGuard.h); a
 * Core builder without a row is refused. A game module's builders arrive through SGameTypeRegistrar::Builders
 * (MakeBuilderRegistrar, Pipeline/Builders/AssetBuilder.h) and are forgotten at the module's release barrier
 * (ReleaseModule, called by the core release listener in Engine/Engine.cpp); they have no row (decision 55): their keys
 * carry their own version GUID and, as a local-only discriminator, the CodeStamp of their module for the running
 * configuration, recorded here at registration. Tests register the test builder family
 * (Core-Test/Assets/Builders/TestBuilders.h) as module builders with a register context of their own and remove them
 * with Unregister.
 *
 * Fixed storage (Capacity entries; a full registry refuses). Mutated on the main thread only - Core's registrations at
 * first use, the game's while a module loads, releases at its barrier, when no build step runs (the barrier drains the
 * pool first) - and read under a lock from any thread. Find returns a copy, so nothing a caller holds points into the
 * table; the builder object itself is the module's and lives exactly as long as its registration.
 */
namespace frt::assets
{
class IAssetBuilder;

enum class EBuilderOrigin : uint8
{
	Core,     // Core's: a BuilderVersions.inl row keys it
	Module,   // a game module's (or a test's): keyed with its own version and its module's CodeStamp (decision 55)
};

struct SRegisteredBuilder
{
	const IAssetBuilder* Builder = nullptr;
	EBuilderOrigin Origin = EBuilderOrigin::Core;
	platform::SModuleImage Image;        // Module: the image it registered from (empty for a test's)
	platform::SCodeStamp CodeStamp;      // Module: its module's CodeStamp for the running configuration
	FString ModuleName;                  // Module: for messages
};

class FRT_CORE_API CBuilderRegistry
{
public:
	static constexpr uint32 Capacity = 64u;

	// The process's registry. The first call registers Core's builders (Raw, DataAsset, DataTable, Material) in dev
	// builds.
	[[nodiscard]] static CBuilderRegistry& Get ();

	CBuilderRegistry ();
	~CBuilderRegistry ();
	CBuilderRegistry (const CBuilderRegistry&) = delete;
	CBuilderRegistry& operator= (const CBuilderRegistry&) = delete;

	/**
	 * A Core builder. Refused (false, logged) when its name has no row in BuilderVersions.inl (FindBuilder), its info is
	 * malformed (empty name, an invalid bucket or version) or the name is registered already; registering the same object
	 * twice is a no-op (true). Main thread.
	 */
	bool RegisterCore (const IAssetBuilder& Builder);
	/**
	 * A module's builder, owned by Context.Image and keyed with Context.CodeStamp. Refused (false, logged at Warning
	 * naming the module) when its info is malformed, its name is taken (by Core's or another module's builder), or the
	 * registry is full. Main thread.
	 */
	bool RegisterModule (const IAssetBuilder& Builder, const reflect::SRegisterContext& Context);
	// Removes Builder whatever its origin (tests); false when it is not registered. Main thread.
	bool Unregister (const IAssetBuilder& Builder);
	// Forgets every module builder registered from Image or whose object lies in it. Main thread.
	void ReleaseModule (const platform::SModuleImage& Image);

	// By name, byte for byte (names are key content); nullopt when none. Any thread.
	[[nodiscard]] std::optional<SRegisteredBuilder> Find (FStringView Name) const;
	// Every registered builder, in registration order (a copy of the table is visited, outside the lock). Any thread.
	void ForEach (TFunctionRef<void (const SRegisteredBuilder&)> Visit) const;
	[[nodiscard]] uint32 GetCount () const;
	// Moves on every registration and release: a cached plan that names a builder is stale once it moved.
	[[nodiscard]] uint64 GetRevision () const;

private:
	struct SImpl;
	std::unique_ptr<SImpl> Impl;
};
}
