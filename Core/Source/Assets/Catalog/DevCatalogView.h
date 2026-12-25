#pragma once

#include <memory>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Catalog/CatalogView.h"


/**
 * The dev catalog's half of "what a package would hold" (AssetManager-Design §10.6): the SCatalogView runtime queries read,
 * and which records the cook ships, over a registry's live view, for the target this build would be packaged as
 * (GetCurrentTarget). CRegistryCatalog owns one and asks it for both, so a query, a bundle or a primary name answers in the
 * editor what the package answers.
 *
 * It is made when it is first asked for after a commit, and only what the commit touched: the tables of the types a changed
 * file has or had an asset of. A rule file, a type registration and the end of the initial scan (until then rule files may
 * be unread) make all of it again. Before the initial scan is complete it holds what is known.
 *
 * Main thread, like the registry it reads, which outlives it.
 */
namespace frt::assets
{
class CAssetRegistry;

struct SDevCatalogViewCounters
{
	uint32 TypeTables = 0u;        // tables made, over its life
	uint32 RowTables = 0u;
	uint32 WholeBuilds = 0u;
	uint32 RulesResolved = 0u;     // cook rules resolved in full since the last whole build (CStoredCookRules)
};

class FRT_CORE_API CDevCatalogView final
{
public:
	explicit CDevCatalogView (const CAssetRegistry& Registry);
	~CDevCatalogView ();

	CDevCatalogView (const CDevCatalogView&) = delete;
	CDevCatalogView& operator= (const CDevCatalogView&) = delete;

	// The view of the registry's current revision, built at the first call of it. Never null; valid until the next call after the
	// registry commits or a type registers.
	[[nodiscard]] const SCatalogView* GetView () const;
	// Whether the cook would ship Record, a record of the registry's live view: an asset, or a sub-asset (a row: its table).
	[[nodiscard]] bool IsShipped (SRecordId Record) const;
	// Whether the package keeps its paths (Cook.PathLookup), so that a query may name an asset by one.
	[[nodiscard]] bool HasPathLookup () const;

	[[nodiscard]] SDevCatalogViewCounters GetCounters () const noexcept;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}
