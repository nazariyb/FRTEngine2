#pragma once

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Engine/GameTypes.h"
#include "Functional/FunctionRef.h"
#include "Reflect/TypeDesc.h"


namespace frt::platform
{
struct SModuleImage;
}


namespace frt::reflect
{
struct SRegisterContext;
}


/**
 * Cross-asset validators (AssetManager-Design §6.8 layer 3; M6 decision 30; piece V6): an IDataValidator registered for a
 * type runs over all of that type's records with read-only query access - "no two Weapon assets share a DisplayName".
 * Validators are queries, not loads. They run in `assets validate` (an error fails `--ci`) and in the cook (an error
 * fails it, decision 32), never in the editor's commit path; their results are DATA010, naming the validator.
 *
 * No registry class becomes module ABI: the lookup is a POD function table like reflect::SValidateLookup plus a text
 * query that returns ids, and results go through a POD reporting table. Module ABI v9 (decision 2): IDataValidator's
 * vtable is frozen at v9, and SDataValidatorInfo, SDataValidatorLookup, SDataValidateContext (with their function
 * pointers' signatures) and SValidatorRegistrar are v9 layouts, pinned by Core-Test/Engine/GameModuleAbiTest.cpp.
 * Game validators register through SGameTypeRegistrar::Validators (Engine/GameTypes.h) and are released at the
 * module barrier (ReleaseDataValidators from the core release listener).
 */
namespace frt::assets
{
class CRegistryView;


struct SDataValidatorInfo
{
	FStringLiteral Name;       // "Test.UniqueDisplayName": what DATA010 results name
	FStringLiteral TypeName;   // the reflected type whose records it validates ("Test.Named")
};


/**
 * What a validator may read, filled from the registry view the run is issued under (V6). Every function returns false
 * when there is no such thing; null members (no registry) make the inline helpers return false.
 * - FindPrimary: the asset named Alias:Name (case-insensitive per alias).
 * - FindRow: the row of Table with Key (when Key is not empty), else the one whose RowId is RowId.
 * - GetTag: a tag of an asset (RowId 0) or of one of its rows (searchable fields and computed tags, §5.2).
 * - Query: runs a text query (§5.8, "type:Test.Named Damage>=10") and calls OnId for every matching asset in the
 *   view's stable order (the tables' rows instead for a query that asks for them: `rows`, `table:`); false (OnId never
 *   called) when the query does not compile.
 * - GetMountPath: the record's mount path ("<file>#<label>" for a row), for messages.
 */
struct SDataValidatorLookup
{
	void* Context = nullptr;
	bool (*FindPrimary)(void* Context, FStringView Alias, FStringView Name, SAssetId64* OutAsset) = nullptr;
	bool (*FindRow)(void* Context, SAssetId64 Table, FStringView Key, uint64 RowId, uint64* OutRowId) = nullptr;
	bool (*GetTag)(
		void* Context,
		SAssetId64 Asset,
		uint64 RowId,
		FStringView Key,
		reflect::SComputedValue* OutValue) = nullptr;
	bool (*Query)(void* Context, FStringView Text, void* User, void (*OnId)(void* User, SAssetId64 Asset)) = nullptr;
	bool (*GetMountPath)(void* Context, SAssetId64 Asset, FString* OutPath) = nullptr;

	// The ids Text matches, appended to Out (a std::vector-like container with push_back).
	template <typename TContainer>
	bool QueryIds (FStringView Text, TContainer& Out) const
	{
		if (Query == nullptr)
		{
			return false;
		}
		return Query(
			Context, Text, &Out,
			[] (void* User, SAssetId64 Asset) { static_cast<TContainer*>(User)->push_back(Asset); });
	}

	bool GetTagValue (SAssetId64 Asset, FStringView Key, reflect::SComputedValue& Out, uint64 RowId = 0u) const
	{
		return GetTag != nullptr && GetTag(Context, Asset, RowId, Key, &Out);
	}

	bool GetPath (SAssetId64 Asset, FString& Out) const
	{
		return GetMountPath != nullptr && GetMountPath(Context, Asset, &Out);
	}
};


/**
 * Where a validator reports (V6 turns each report into one DATA010 SDiagnostic: Subject the record's mount path,
 * FieldPath as given, the validator's Name in the message). One call per result; a result about several records names
 * them in its message and is reported once, on the first in the view's order - or, when they lie in more than one
 * root, on the first outside /Engine: `assets validate` lists a result only when its record's mount is in the run's
 * scope (a project's run leaves /Engine out), while the cook fails on every error-severity result.
 */
struct SDataValidateContext
{
	void* Context = nullptr;
	void (*ReportFn)(
		void* Context,
		ESeverity Severity,
		SAssetId64 Subject,
		FStringView FieldPath,
		FStringView Message) = nullptr;

	void Report (ESeverity Severity, SAssetId64 Subject, FStringView FieldPath, FStringView Message) const
	{
		if (ReportFn != nullptr)
		{
			ReportFn(Context, Severity, Subject, FieldPath, Message);
		}
	}

	void Error (SAssetId64 Subject, FStringView Message) const { Report(ESeverity::Error, Subject, {}, Message); }
};


class IDataValidator
{
public:
	virtual ~IDataValidator () = default;
	[[nodiscard]] virtual SDataValidatorInfo GetInfo () const noexcept = 0;
	// Validates every record of GetInfo().TypeName (found through Lookup.Query), reporting through Context.
	virtual void Validate (const SDataValidatorLookup& Lookup, SDataValidateContext& Context) const = 0;
};


/**
 * The registrar member SGameTypeRegistrar::Validators (SValidatorRegistrar, Engine/GameTypes.h) for the module Context
 * names: its Register is RegisterDataValidator with Context.Image as the owner. CGameModule calls it in dev builds only
 * (the member is null in Release). Context is kept by address until the module's registration returns.
 */
[[nodiscard]] FRT_CORE_API SValidatorRegistrar MakeValidatorRegistrar (const reflect::SRegisterContext& Context);
SValidatorRegistrar MakeValidatorRegistrar (const reflect::SRegisterContext&& Context) = delete;

// ---- The validator registry (V6, Assets/Validation/DataValidators.cpp). Registration and release on the main thread;
// a run on the main thread or on a worker of the pool the module barrier drains (the Asset problems panel's). ----

/**
 * Registers Validator, owned by the module of Image (null: Core's, never released). Refused (false, a log line) when its
 * Name or TypeName is empty, the same validator is registered already, another holds its Name or the fixed storage is
 * full.
 */
FRT_CORE_API bool RegisterDataValidator (
	const IDataValidator& Validator,
	const platform::SModuleImage* Image = nullptr);
// Forgets every validator whose object lies in Image or that was registered under it (the core release listener's
// ReleaseModule phase); an empty Image forgets none.
FRT_CORE_API void ReleaseDataValidators (const platform::SModuleImage& Image);
[[nodiscard]] FRT_CORE_API uint32 GetDataValidatorCount () noexcept;
// Runs every registered validator over View and hands each result to Sink as a DATA010 SDiagnostic; returns how many.
FRT_CORE_API uint32 RunDataValidators (const CRegistryView& View, TFunctionRef<void(const SDiagnostic&)> Sink);
}
