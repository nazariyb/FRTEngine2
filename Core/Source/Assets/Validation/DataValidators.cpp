#include "Assets/Validation/DataValidator.h"


// Stage-0 stub (design M6 brief, S0 item 7): the validator registry holds nothing - a registration is refused, a release
// has nothing to forget and a run reports nothing. Piece V6 replaces this file with the registry and RunDataValidators.
namespace frt::assets
{
bool RegisterDataValidator (const IDataValidator& /*Validator*/, const platform::SModuleImage* /*Image*/)
{
	return false;
}

void ReleaseDataValidators (const platform::SModuleImage& /*Image*/)
{
}

uint32 GetDataValidatorCount () noexcept
{
	return 0u;
}

uint32 RunDataValidators (const CRegistryView& /*View*/, TFunctionRef<void (const SDiagnostic&)> /*Sink*/)
{
	return 0u;
}
}
