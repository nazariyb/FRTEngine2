#pragma once

#include <initializer_list>
#include <memory>
#include <optional>
#include <source_location>
#include <span>
#include <type_traits>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetRefConst.h"
#include "Assets/Manager/TransientEncoder.h"
#include "Assets/PrimaryAssetId.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Containers/String.h"


/**
 * The asset manager (AssetManager-Design §10.7; M6 decisions 4, 5, 50; piece K6): the front door over the stage's catalog
 * and streamable manager. It holds no index of its own: text resolves only through ICatalog::ResolvePath, ResolvePrimary
 * and ResolveRow, so it resolves the same in dev and in a package (the cook writes PATHS, FormerPaths included, and
 * PRIMARY). SGameContext::Assets is a reference to it.
 *
 * - The directory: Resolve takes an FRT_ASSET constant, the three text forms of §4.4 (a mount path with an optional
 *   "#label", "Alias:Name", "DataTable:Name#Row") or an SPrimaryAssetId. A GUID constant resolves to GetIdOf(Ref) with no
 *   lookup; dev builds check its path hint once and log a stale one (`[assets]`).
 * - Metadata: GetPrimaryAssetIds, Query, QueryRows and GetTag see what a package holds, in dev too (§10.6): the records the
 *   cook ships and the keys it ships of them (meta::CookTag, and the system columns $Type, $Name, $PrimaryName and
 *   $Chunk). So a query that works in Play works in the package, and one that names anything else is refused in the editor
 *   first (COOK004).
 * - Loading: one request type, the CStreamableHandle, whichever call makes it (§10.4). What a request loads stays loaded
 *   while the caller holds the handle, and no other request's bundles or release changes that.
 *
 * Main thread (asserted by the calls of this class). Every member is exported and not virtual; an inline one only forwards
 * and touches no data, so members are added without an ABI change.
 */
namespace frt::assets
{
class ICatalog;


/**
 * What the stage builds the front door over. Catalog and Streamable outlive it. IsPipelineIdle (dev, optional): the
 * registry's initial scan is done and the watcher queue is empty - IsIdle's dev half (§8.10); null: always idle.
 */
struct SAssetManagerDesc
{
	const ICatalog* Catalog = nullptr;
	CStreamableManager* Streamable = nullptr;
	void* PipelineUser = nullptr;
	bool (*IsPipelineIdle)(void* User) = nullptr;
};


class FRT_CORE_API CAssetManager final
{
public:
	explicit CAssetManager (const SAssetManagerDesc& Desc);
	~CAssetManager ();

	CAssetManager (const CAssetManager&) = delete;
	CAssetManager& operator= (const CAssetManager&) = delete;

	// ---- Directory (no I/O) ----
	[[nodiscard]] std::optional<SAssetId64> Resolve (SAssetRefConst Ref) const;
	[[nodiscard]] std::optional<SAssetId64> Resolve (FStringView Text) const;
	// The primary asset of that name, by its current name or a former one; nullopt when there is none. In dev it resolves an
	// asset the cook leaves out too, which a package answers LOAD003 for.
	[[nodiscard]] std::optional<SAssetId64> Resolve (const SPrimaryAssetId& Id) const;
	// Every shipped primary asset of an alias ("Weapon", in any case) by its current name, ordered by folded name, then id.
	// Out is replaced; an unknown alias leaves it empty.
	void GetPrimaryAssetIds (FStringView Alias, std::vector<SPrimaryAssetId>& Out) const;

	// ---- Runtime queries (no I/O; §10.6) ----
	/**
	 * The shipped assets and sub-assets Query matches, replacing Out, and how many. Ordered by the query's order key, then
	 * by id, in dev as in a package. A query that does not compile - a key the cook does not ship, an editor scope (a
	 * folder, a label, text, `ref:`), rows, a reference literal that names no shipped asset, groups nested deeper than
	 * MaxGroupDepth - returns 0 with Out empty and OutError (when given) filled, and logs its message once.
	 */
	uint32 Query (const SAssetQuery& Query, std::vector<SAssetId64>& Out, SDiagnostic* OutError = nullptr) const;
	// The same over the rows of the tables whose row type has meta::CookRowTags, ordered by the order key, the table's id,
	// then the row's. A query of assets does not compile here.
	uint32 QueryRows (const SAssetQuery& Query, std::vector<SRowKey>& Out, SDiagnostic* OutError = nullptr) const;

	/**
	 * The cooked tag of the reflected field Field of asset Id, without loading it: `GetTag(Id, &SWeapon::Damage, Out)`, or
	 * `GetTag<SWeapon>(Id, &SItem::Price, Out)` for a field of a base. Out is the field's own type - a bool, a number, a
	 * reflected enum, an FString - or an SAssetId64 for an asset reference. A field that holds many values (an array, a set
	 * of flags), and any other type, does not compile. False, Out untouched: Id's type is not the record type or derived from
	 * it, the asset has no value for the field, or the cook does not ship it (COOK004, said once).
	 */
	template <typename TRecord = void, typename B, typename M, typename TOut>
		requires typed_query::CTagReadableAs<M, TOut> && typed_query::CRecordOf<TRecord, B>
	bool GetTag (SAssetId64 Id, M B::* Field, TOut& Out) const
	{
		using TType = typed_query::TRecordOf<TRecord, B>;
		const FString key = typed_query::GetFieldKey(static_cast<M TType::*>(Field));
		STagValue value;
		return GetTagValue(Id, reflect::TTypeTraits<TType>::Name, key, value) && typed_query::ReadTagValue(value, Out);
	}

	// ---- Loading ----
	/**
	 * One request for a primary asset and the named bundles of it (§10.3, §10.4). A bundle's members that are primary bring
	 * the members of their bundle of the same name, and so on. Entry 0 is the asset itself (`Handle.Get<SWeapon>()`), the
	 * members follow, each once. Names compare under the portable fold; one that the type does not declare is a warning.
	 * An asset that is not there, or is not primary, gives a completed handle whose entry 0 failed (LOAD001; LOAD003 in a
	 * package), never a null handle, and no member of its bundles. That is so for as long as somebody holds the failed entry,
	 * also when the asset appears: once every handle on it is released, a new request loads the asset and its members. A member
	 * that is primary itself and fails so brings none of its own either. A request made before the initial scan ends, or during
	 * a module barrier, is not complete before it has been expanded. At Normal and below it waits while a pool it needs is over
	 * its budget: a caller about to wait asks for High. A plain asset is loaded by CStreamableManager::Request or a load set.
	 */
	CStreamableHandle LoadPrimary (
		const SPrimaryAssetId& Id,
		std::initializer_list<FStringView> Bundles = {},
		ELoadPriority Priority = ELoadPriority::Normal,
		std::source_location Where = std::source_location::current());
	CStreamableHandle LoadPrimary (
		SAssetId64 Id,
		std::initializer_list<FStringView> Bundles = {},
		ELoadPriority Priority = ELoadPriority::Normal,
		std::source_location Where = std::source_location::current());
	// The same for several assets, of one type or of many: entries 0 to n - 1 are Ids in order - a null, unknown or non-primary
	// one as a failed entry, a repeated one at each of its places - and the bundles' members follow, each once.
	CStreamableHandle LoadPrimaries (
		std::span<const SAssetId64> Ids,
		std::initializer_list<FStringView> Bundles,
		ELoadPriority Priority = ELoadPriority::Normal,
		std::source_location Where = std::source_location::current());
	// One request for what Query answers, in its order. The query runs once, when the request resolves: assets that match
	// later are not added. Nothing found is a completed handle; a query that does not compile is one with a failure
	// (COOK004 when a package lacks what it names).
	// One that ran while the game's module was missing, its new build not loaded, runs again when a build loads.
	CStreamableHandle LoadByQuery (
		const SAssetQuery& Query,
		ELoadPriority Priority = ELoadPriority::Normal,
		std::source_location Where = std::source_location::current());
	// One request for the tables of these rows, each table once, in the order they first appear.
	CStreamableHandle LoadRows (
		std::span<const SRowKey> Rows,
		ELoadPriority Priority = ELoadPriority::Normal,
		std::source_location Where = std::source_location::current());
	/**
	 * Makes Request, a request of LoadPrimary or LoadPrimaries, one for its bundles with Add added and then Remove taken
	 * away. The handle keeps its value. What both targets share stays loaded throughout and keeps its payload; what is only
	 * in the new one loads (IsComplete is false meanwhile); what is only in the old one is let go once the new part has
	 * loaded or failed. Entries 0 to n - 1 stay the primary assets; the members' indices change. Callbacks still pending run
	 * once, when the request next completes. No difference: nothing happens. Any other handle - of a plain request, a query
	 * or a combined one, empty, released or cancelled - is refused with one error and stays as it is.
	 */
	void ChangeBundles (
		CStreamableHandle& Request,
		std::initializer_list<FStringView> Add,
		std::initializer_list<FStringView> Remove);

	// Explicit, accounted synchronous loads (§8.11): the payload when Ready, the Failed placeholder after a failure;
	// empty when the reference does not resolve or names another type.
	template <typename T>
	TAssetPtr<T> LoadNow (SAssetRefConst Ref, std::source_location Where = std::source_location::current())
	{
		return TAssetPtr<T>::FromSlot(LoadNowSlot(Ref, Where));
	}

	template <typename T>
	TAssetPtr<T> LoadNow (FStringView Text, std::source_location Where = std::source_location::current())
	{
		return TAssetPtr<T>::FromSlot(LoadNowSlot(Text, Where));
	}

	// Resident (Ready or Cached) only; no I/O.
	template <typename T>
	TAssetPtr<T> TryGet (SAssetRefConst Ref) const { return TAssetPtr<T>::FromSlot(TryGetSlot(Ref)); }
	// The same by primary name: Resolve, then TryGet. Empty when the name resolves to nothing or its asset is not resident.
	template <typename T>
	TAssetPtr<T> TryGet (const SPrimaryAssetId& Id) const { return TAssetPtr<T>::FromSlot(TryGetSlot(Id)); }
	// A Raw asset's bytes (fonts, JSON): LoadNow, a copy into Out, the release (the slot drops to the soft cache). False,
	// Out empty, when it does not resolve, failed or is not frt.Raw.
	bool ReadRaw (
		SAssetRefConst Ref,
		std::vector<uint8>& Out,
		std::source_location Where = std::source_location::current());

	/**
	 * An asset made at run time (§8.14): Payload - a value of a reflected DataAsset type, or a graphics::SMaterial - as a slot
	 * of its own, Ready on return, which lives while something holds it. Payload is moved from - a default object afterwards,
	 * or as it was when the call refuses it - and what the slot serves never changes. A type that is not reflected does not
	 * compile, nor does geometry, which SRenderModel::FromMesh registers. A reflected type of another role (a table's row, a
	 * plain struct) does, since only its own .cpp says its role (TransientEncoder.h): the call refuses it, with one error that
	 * names the type and Where, and an empty handle.
	 *
	 * Identity names the content, not the call: Generator says what made it, ParamsHash is a hash of everything the payload
	 * depends on. The same identity with equal content gives the slot that is still held, and this payload is dropped;
	 * with other content it registers apart and logs one "transient identity collision". So a wrong identity costs a share
	 * and never gives a wrong asset.
	 *
	 * Each hard reference in Payload must name an asset with a file that is loaded now and of the type its field names; the
	 * slot keeps it loaded. Any other, a transient among them, is refused: one LOAD001 that names the field and Where, and an
	 * empty handle.
	 *
	 * Main thread; never from Finalize, Unload, a pool tick or a registry callback (asserted).
	 */
	template <typename T>
		requires (!std::is_reference_v<T> && !std::is_const_v<T>) && CTransientPayload<T>
	TAssetPtr<T> RegisterTransient (
		T&& Payload,
		const SDerivedIdentity& Identity,
		std::source_location Where = std::source_location::current())
	{
		return RegisterTransientPayload(reflect::TTypeTraits<T>::Name, &Payload, Identity, Where).template Get<T>();
	}

	// The untyped halves of the templates above.
	HAsset LoadNowSlot (SAssetRefConst Ref, std::source_location Where = std::source_location::current());
	HAsset LoadNowSlot (FStringView Text, std::source_location Where = std::source_location::current());
	[[nodiscard]] HAsset TryGetSlot (SAssetRefConst Ref) const;
	[[nodiscard]] HAsset TryGetSlot (const SPrimaryAssetId& Id) const;
	// The stored value of the cooked key Key of asset Id, when Id's type is TypeName or derived from it.
	bool GetTagValue (SAssetId64 Id, FStringView TypeName, FStringView Key, STagValue& Out) const;
	// Payload: an object of the C++ type whose reflected name is TypeName, which the call may move from. A completed request
	// that holds the slot, or an empty handle when nothing was registered.
	CStreamableHandle RegisterTransientPayload (
		FStringView TypeName,
		void* Payload,
		const SDerivedIdentity& Identity,
		std::source_location Where);

	// ---- Mechanism and audit ----
	[[nodiscard]] CStreamableManager& GetStreamableManager ();
	[[nodiscard]] const ICatalog& GetCatalog () const;
	// The streamable manager is idle and, in dev, the initial scan is done and the watcher queue is empty (§8.10).
	[[nodiscard]] bool IsIdle () const;
	void DumpLoaded (FString& Out) const;
	// Which handles, sets and owners keep Id resident, and since when.
	void ExplainResidency (SAssetId64 Id, FString& Out) const;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}
