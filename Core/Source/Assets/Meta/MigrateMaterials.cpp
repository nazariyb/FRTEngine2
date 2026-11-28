#include "Assets/Meta/MigrateMaterials.h"


// The material migrations (MigrateMaterials.h). M7 stage 0: the declarations' stubs, which piece D7 replaces; each does
// nothing and says so (not implemented until D7). The migrate table keeps both steps unavailable until C7.
namespace frt::assets
{
SMigrateResult MigrateMaterialRefs (const SMigrateContext& /*Context*/)
{
	SMigrateResult result;
	result.Error = FString("migrate material-refs is not implemented until D7");
	return result;
}

SMigrateResult MigrateDocumentsMaterial (const SMigrateContext& /*Context*/)
{
	SMigrateResult result;
	result.Error = FString("migrate documents (materials) is not implemented until D7");
	return result;
}
}
