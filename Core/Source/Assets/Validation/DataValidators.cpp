#include "Assets/Validation/DataValidator.h"

#include "Log/Log.h"
#include "Reflect/TypeRegistry.h"


// Stage-0 stub (design M6 brief, S0 items 7 and 8): the validator registry holds nothing - a registration is refused
// with one Verbose line (never fatal for a module: CGameModule counts it; Verbose, so test loads of Core-TestGame print
// nothing), a release has nothing to forget and a run reports nothing. Piece V6 replaces this file with the registry
// and RunDataValidators; MakeValidatorRegistrar is already the adapter it keeps (Register is RegisterDataValidator with
// the module's image).
namespace frt::assets
{
namespace
{
bool RegisterGameValidator (void* Context, const IDataValidator* Validator)
{
	const reflect::SRegisterContext& context = *static_cast<const reflect::SRegisterContext*>(Context);
	return Validator != nullptr && RegisterDataValidator(*Validator, &context.Image);
}
}

bool RegisterDataValidator (const IDataValidator& Validator, const platform::SModuleImage* /*Image*/)
{
	log::Verbose(log::Assets, "validator '{}' refused: the validator registry arrives with M6 piece V6",
		FStringView(Validator.GetInfo().Name));
	return false;
}

SValidatorRegistrar MakeValidatorRegistrar (const reflect::SRegisterContext& Context)
{
	return SValidatorRegistrar { const_cast<reflect::SRegisterContext*>(&Context), &RegisterGameValidator };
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
