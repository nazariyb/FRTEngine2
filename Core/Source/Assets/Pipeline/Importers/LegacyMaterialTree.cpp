#include "Assets/Pipeline/Importers/LegacyMaterialTree.h"


// The legacy material reader (LegacyMaterialTree.h). M7 stage 0: the declarations' stub, which piece L7 replaces; every
// conversion is refused (not implemented until L7).
namespace frt::assets
{
namespace
{
SLegacyMaterialRead Refuse (FStringView MaterialMountPath)
{
	SLegacyMaterialRead read;
	SDiagnostic error;
	error.Severity = ESeverity::Error;
	error.Subject = FString(MaterialMountPath);
	error.Message = FString("the legacy material conversion is not implemented until L7");
	read.Error = std::move(error);
	return read;
}
}


SLegacyMaterialRead ConvertLegacyMaterialTree (const reflect::CDataTree& /*Legacy*/, FStringView MaterialMountPath)
{
	return Refuse(MaterialMountPath);
}

SLegacyMaterialRead ConvertLegacyMaterialTree (const reflect::CDataTree& /*Legacy*/, FStringView MaterialMountPath,
	TFunctionRef<std::optional<SGuid> (FStringView MountPath)> /*Resolver*/)
{
	return Refuse(MaterialMountPath);
}

bool HasLegacyMaterialComments (FStringView /*Text*/) noexcept
{
	return false;   // not implemented until L7
}
}
