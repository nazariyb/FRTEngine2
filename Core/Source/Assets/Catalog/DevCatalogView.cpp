#include "Assets/Catalog/DevCatalogView.h"

#include "Assets/AssetRegistry.h"


// CDevCatalogView (DevCatalogView.h): an empty view and no member rule until the view's builder is there.
namespace frt::assets
{
struct CDevCatalogView::SImpl
{
	const CAssetRegistry& Registry;
	SCatalogView View;
};


CDevCatalogView::CDevCatalogView (const CAssetRegistry& Registry)
	: Impl(new SImpl { Registry, {} })
{}

CDevCatalogView::~CDevCatalogView () = default;

const SCatalogView* CDevCatalogView::GetView () const
{
	return &Impl->View;
}

bool CDevCatalogView::IsShipped (SRecordId /*Record*/) const
{
	return true;
}
}
