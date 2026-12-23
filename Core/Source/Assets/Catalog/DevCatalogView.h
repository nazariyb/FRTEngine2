#pragma once

#include <memory>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Catalog/CatalogView.h"


/**
 * The dev catalog's half of "what a package would hold" (AssetManager-Design §10.6): the SCatalogView runtime queries read,
 * and which records the cook ships, over a registry's live view. CRegistryCatalog owns one and asks it for both, so a query,
 * a bundle or a primary name answers in the editor what the package answers.
 *
 * Not built yet: the view is empty, and every record counts as shipped.
 *
 * Main thread, like the registry it reads, which outlives it.
 */
namespace frt::assets
{
class CAssetRegistry;

class FRT_CORE_API CDevCatalogView final
{
public:
	explicit CDevCatalogView (const CAssetRegistry& Registry);
	~CDevCatalogView ();

	CDevCatalogView (const CDevCatalogView&) = delete;
	CDevCatalogView& operator= (const CDevCatalogView&) = delete;

	// The view of the registry's current revision, built at the first call of it. Never null; valid until the registry commits.
	[[nodiscard]] const SCatalogView* GetView () const;
	// Whether the cook would ship Record, a record of the registry's live view: an asset, or a sub-asset.
	[[nodiscard]] bool IsShipped (SRecordId Record) const;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}
