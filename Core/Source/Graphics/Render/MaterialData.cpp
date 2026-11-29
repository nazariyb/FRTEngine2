#include "Graphics/Render/MaterialData.h"


// frt.Material's descriptors (MaterialData.h; M7 decision 2): explicit serialized names, today's lowercase keys, in the
// legacy writer's order. The group types are Plain; every group field of frt.Material is meta::Instanceable. Registered by
// Reflect/RegisterCoreTypes.cpp in the slot of M5's import-facts type of the same name. Among the Material builder's
// sources: a pure file (Tools/Lint/CheckPipeline.py).
FRT_REFLECT_STRUCT(frt::graphics::SMaterialAlbedo)
	FRT_FIELD(Color, meta::Name("color"))
	FRT_FIELD(Texture, meta::Name("texture"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::graphics::SMaterialEmissive)
	FRT_FIELD(Color, meta::Name("color"))
	FRT_FIELD(Intensity, meta::Name("intensity"))
	FRT_FIELD(Texture, meta::Name("texture"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::graphics::SMaterialNormal)
	FRT_FIELD(Texture, meta::Name("texture"))
	FRT_FIELD(Scale, meta::Name("scale"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::graphics::SMaterialOcclusion)
	FRT_FIELD(Texture, meta::Name("texture"))
	FRT_FIELD(Strength, meta::Name("strength"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::graphics::SMaterialAlpha)
	FRT_FIELD(Mode, meta::Name("mode"))
	FRT_FIELD(Cutoff, meta::Name("cutoff"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::graphics::SMaterialSpecular)
	FRT_FIELD(Factor, meta::Name("factor"))
	FRT_FIELD(Ior, meta::Name("ior"))
	FRT_FIELD(Transmission, meta::Name("transmission"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::graphics::SMaterialData, meta::DataAsset, meta::Version(4))
	FRT_FIELD(Albedo, meta::Name("albedo"), meta::Instanceable)
	FRT_FIELD(Metallic, meta::Name("metallic"))
	FRT_FIELD(Roughness, meta::Name("roughness"))
	FRT_FIELD(Emissive, meta::Name("emissive"), meta::Instanceable)
	FRT_FIELD(MetallicRoughnessTexture, meta::Name("metallicRoughnessTexture"))
	FRT_FIELD(Normal, meta::Name("normal"), meta::Instanceable)
	FRT_FIELD(Occlusion, meta::Name("occlusion"), meta::Instanceable)
	FRT_FIELD(Alpha, meta::Name("alpha"), meta::Instanceable)
	FRT_FIELD(bDoubleSided, meta::Name("doubleSided"))
	FRT_FIELD(Specular, meta::Name("specular"), meta::Instanceable)
FRT_REFLECT_END()


namespace frt::graphics
{
uint64 ComputeMaterialPresentMask (reflect::HDataNode Document) noexcept
{
	if (!Document.IsMap())
	{
		return 0u;
	}
	uint64 mask = 0u;
	for (uint32 leaf = 0u; leaf < MaterialLeafCount; ++leaf)
	{
		const FStringView path = MaterialLeafPaths[leaf];
		const uint32 dot = path.Find('.');
		bool bPresent = false;
		if (dot == FStringView::NotFound)
		{
			bPresent = Document.FindKeyIndex(path).has_value();
		}
		else
		{
			// A group key whose value is null or a `~` tombstone is present like any key (§6.5), so it decides all of its
			// leaves: they take the C++ defaults, with or without a `base:` (orchestrator decision after S0).
			const reflect::HDataNode group = Document.FindChild(path.Left(dot));
			bPresent = group.IsNull() || (group.IsMap() && group.FindKeyIndex(path.RightChop(dot + 1u)).has_value());
		}
		mask |= bPresent ? (uint64 { 1u } << leaf) : 0u;
	}
	return mask;
}
}
