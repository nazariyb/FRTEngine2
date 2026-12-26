#pragma once

#include <unordered_map>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Containers/String.h"
#include "Containers/StringMap.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/TypeDesc.h"


/**
 * Validation of data documents during gathering (design §6.8 layers 1 and 2; M5 decision 10), and the typed temporary
 * instance that computed tags and layer 2 share (decision 11).
 *
 * Layer 1 is declarative and reads the tree (GatherFromTree, Pipeline/Gather.cpp, calls these helpers as it walks):
 * `Required` (DATA001: a reference unset, a string, an array or a map empty), `Range` (DATA002, meta::Range: editor data,
 * so builds without it check no range), `Unique` (DATA003, within one table: CUniqueValues), enum validity (DATA004).
 * `AllowedTypes` (DATA005) needs the target's type, which only the registry knows: K5's, at commit.
 *
 * Layer 2 runs the module's functions on a typed instance built from the tree: each field's meta::Validate (editor data)
 * and each struct's ValidateObject, nested structs and container elements included (RunValidators), with read-only
 * registry lookups through SValidateContext::Lookup. A failure is DATA007 unless the validator gave a code of its own.
 * The same instance gives the computed tags (ComputeTags). On a worker the instance is built only for a type that is
 * bWorkerConstructible (no TLSF in its closure); any other type's computed tags and validators wait for the registry's
 * main-thread step after the commit (CAssetRegistry, ERecordFlags::TagsPending).
 *
 * Diagnostics: Subject = the document's mount path, File = its source file, FieldPath the field's path in the document
 * ("Rows.Rifle556.Damage", "FireModes.Burst.RoundsPerMinute").
 */
namespace frt::assets
{
class CRegistryView;
struct SAnalyzeInput;


namespace validation
{
/**
 * meta::Range of Owner's field FieldIndex (its own struct's index, a base's field through the base's TypeId): false, with
 * OutMessage saying the bound, when Value lies outside it. Always true without editor data (the bounds are SFieldMeta's)
 * and for an unbound type. Reads the bound descriptor's metadata: the caller holds the type bound (an Analyze job runs
 * inside the module barrier's drain, so it does).
 */
[[nodiscard]] FRT_CORE_API bool CheckRange (
	reflect::TypeId Owner,
	uint32 FieldIndex,
	double Value,
	FString& OutMessage);


/**
 * The values of a table's `Unique` fields seen so far (DATA003): Add returns the key of the earlier row that holds the
 * same value in the same field (the field named by any id unique to it, the gatherer's plan node), or nothing.
 */
class FRT_CORE_API CUniqueValues
{
public:
	[[nodiscard]] const FString* Add (uint32 Field, FStringView Text, FStringView RowKey);

private:
	std::unordered_map<uint32, TStringMap<FString>> Seen;
};


// Whether gathering Type needs a typed instance: the type has computed tags, or its code closure a validator.
[[nodiscard]] FRT_CORE_API bool NeedsTypedInstance (reflect::TypeId Type) noexcept;


/**
 * A default-constructed instance of a bound struct type in CRT memory (zeroed first, so a member the constructor leaves
 * alone is zero), destroyed with the object. Main thread, or a worker for a bWorkerConstructible type only. IsValid
 * false for an unbound type or one without Construct/Destruct.
 */
class FRT_CORE_API CTemporaryInstance
{
public:
	explicit CTemporaryInstance (reflect::TypeId Type) noexcept;
	~CTemporaryInstance ();
	CTemporaryInstance (const CTemporaryInstance&) = delete;
	CTemporaryInstance& operator= (const CTemporaryInstance&) = delete;

	[[nodiscard]] bool IsValid () const noexcept { return Object != nullptr; }
	[[nodiscard]] void* Get () const noexcept { return Object; }

private:
	reflect::TypeId Type = reflect::InvalidTypeId;
	void* Object = nullptr;
	uint32 Alignment = 1u;
};


/**
 * Type's computed tags over Object (an instance of Type), appended to Out in the type's key order: a tag whose function
 * returned false is absent.
 */
FRT_CORE_API void ComputeTags (reflect::TypeId Type, const void* Object, std::vector<STagDecl>& Out);

/**
 * Layer 2 over Object (an instance of Type): every field's meta::Validate (editor data) and every struct's ValidateObject,
 * through nested structs, array and optional elements and string-map values, the type's own last. Each failure is one
 * diagnostic about In's file: its Severity and Code as the validator set them (Code 0: DATA007), FieldPath FieldPrefix
 * plus the field's path unless the validator wrote one, the validator's Message (or "validation failed").
 */
FRT_CORE_API void RunValidators (
	reflect::TypeId Type,
	const void* Object,
	const reflect::SValidateLookup* Lookup,
	FStringView FieldPrefix,
	const SAnalyzeInput& In,
	std::vector<SDiagnostic>& Out);

/**
 * The read-only lookups a validator makes (SValidateLookup), over View, which must outlive the lookup's use (an Acquire()d
 * view on a worker, Live() on the owner thread), answered from the view's per-commit indices: FindPrimary is
 * CRegistryView::FindPrimary (Alias:Name under the portable fold; a NAME001 duplicate finds nothing); FindRow a table's
 * row by key (exact, else the pinned row whose pin is that key's derived id: its key before a rename) or by RowId (its
 * SubId, a sub-asset's too, else the alias index: a pinned row's current key, a renamed CSV row, the id ledger); GetTag a tag
 * of an asset or of one of its rows found the same way. A retired id - a consolidated GUID, a line of the id ledger - leads
 * where the registry resolves a reference by it (REF006); such a lookup, and one that finds nothing, reads the alias entries.
 */
[[nodiscard]] FRT_CORE_API reflect::SValidateLookup MakeViewLookup (const CRegistryView& View) noexcept;
// The record, row or sub-asset that GetTag of those lookups reads for Asset (RowId 0).
[[nodiscard]] std::optional<SRecordId> FindLookedUp (const CRegistryView& View, SAssetId64 Asset);
}
}
