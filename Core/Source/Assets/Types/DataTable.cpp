#include "Assets/AssetRef.h"


// Stage-0 stub (design M6 brief, S0 item 2): there are no table payloads before H6, so no row is ever found. Piece H6
// replaces this file with CDataTable and TDataTable (Assets/Types/DataTable.h).
namespace frt::assets::detail
{
const void* FindTableRow (HAsset /*Table*/, reflect::TypeId /*RowType*/, uint64 /*RowId*/) noexcept
{
	return nullptr;
}
}
