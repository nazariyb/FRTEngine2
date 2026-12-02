#include "Assets/Pipeline/Builders/ModelKernel.h"


// The model kernel (ModelKernel.h; M9a decision 18). S0b's stub of K9a's file: nothing converts ("arrives with K9a");
// nothing calls it before K9a.
namespace frt::assets
{
bool ConvertModel (const aiScene& /*Scene*/, const SModelConvertOptions& /*Options*/, SModelStreams& Out, FString& Error)
{
	Out = SModelStreams {};
	Error = FString("the model kernel arrives with K9a");
	return false;
}

void ConvertMaterial (const aiMaterial& /*Material*/, SModelMaterial& Out)
{
	const FString label = Out.Label;
	const uint32 gltfIndex = Out.GltfIndex;
	Out = SModelMaterial {};
	Out.Label = label;
	Out.GltfIndex = gltfIndex;
}
}
