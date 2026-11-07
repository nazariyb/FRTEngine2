#include "Assets/Pipeline/Gather.h"


// Stage-0 stub (design M5 brief, S0 item 9): gathers nothing, so a caller falls back to the schema-free scan's facts.
// Piece H5 replaces this file.
namespace frt::assets
{
void GatherFromTree (reflect::TypeId /*Type*/, reflect::TypeId /*RowType*/, const reflect::CDataTree& /*Tree*/,
	const SAnalyzeInput& /*In*/, SAnalyzeResult& /*Out*/)
{
}
}
