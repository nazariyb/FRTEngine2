#include "Assets/Registry/ReferenceCandidates.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
// Nothing is looked for yet.
std::vector<ReferenceCandidate_D> FindReferenceCandidates (
	const CRegistryView& View,
	const SArchiveRef& Reference,
	reflect::TypeId Type)
{
	(void)View;
	(void)Reference;
	(void)Type;
	return {};
}
}
#endif
