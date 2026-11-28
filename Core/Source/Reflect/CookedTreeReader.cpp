#include "Reflect/TreeWalkers.h"


// reflect::ReadCookedTree (TreeWalkers.h; M7 decision 13). M7 stage 0: the declaration's stub, which piece B7 replaces; it
// reads nothing (not implemented until B7). Its own file, not TreeWalkers.cpp, which the DataAsset and DataTable builders'
// rows glob (decision 49): it is the Material builder's source.
namespace frt::reflect
{
uint32 ReadCookedTree (TypeId /*Type*/, std::span<const uint8> /*Bytes*/, std::span<const assets::SAssetId> /*Imports*/,
	CDataTree& Out, cooked::EVariant /*Variant*/, const SWalkOptions& /*Options*/)
{
	Out = CDataTree();
	return 0u;
}
}
