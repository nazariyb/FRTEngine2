#include "Graphics/Render/MaterialApply.h"

#include <array>
#include <bit>
#include <utility>

#include "Enum.h"


// The apply rule and the field compare (MaterialApply.h; M7 decisions 4, 10, 12, 36; M8 decision 11; M9a decisions 4, 61:
// both over the migrations' record, the payload's form the rule over SMaterial{}'s record).
namespace frt::graphics
{
namespace
{
/**
 * The overlay and the derived state over Live, which holds the default's fields on entry: what the asset decides, then
 * the derived state. Every ApplyMaterialData form runs it, so the payload and the migrations share one rule.
 */
void OverlayAndDerive (
	const SMaterialData& Data,
	uint64 Mask,
	TFunctionRef<bool(assets::SAssetId64)> TextureExists,
	std::span<const assets::SAssetId64> TextureIds,
	SMaterialFields& Live)
{
	frt_assert(TextureIds.empty() || TextureIds.size() == MaterialTextureCount);

	// What the asset decides. A decided texture field is empty: its texture is the id (M8 decision 11), which the payload
	// holds and the GPU scene claims.
	const auto decides = [Mask] (EMaterialLeaf Leaf) { return (Mask & GetMaterialLeafBit(Leaf)) != 0u; };
	const std::array<assets::SAssetId64, MaterialTextureCount> authored = GetMaterialTextureIds(Data);
	const auto textureId = [&] (uint32 Index)
	{
		return TextureIds.size() == MaterialTextureCount ? TextureIds[Index] : authored[Index];
	};
	if (decides(EMaterialLeaf::AlbedoColor))
	{
		Live.DiffuseAlbedo = Data.Albedo.Color;
	}
	if (decides(EMaterialLeaf::AlbedoTexture))
	{
		Live.BaseColorTexturePath = FString();
	}
	if (decides(EMaterialLeaf::Metallic))
	{
		Live.Metallic = Data.Metallic;
	}
	if (decides(EMaterialLeaf::Roughness))
	{
		Live.Roughness = Data.Roughness;
	}
	if (decides(EMaterialLeaf::EmissiveColor))
	{
		Live.Emissive = Data.Emissive.Color;
	}
	if (decides(EMaterialLeaf::EmissiveIntensity))
	{
		Live.EmissiveIntensity = Data.Emissive.Intensity;
	}
	if (decides(EMaterialLeaf::EmissiveTexture))
	{
		Live.EmissiveTexturePath = FString();
	}
	if (decides(EMaterialLeaf::MetallicRoughnessTexture))
	{
		Live.MetallicRoughnessTexturePath = FString();
	}
	if (decides(EMaterialLeaf::NormalTexture))
	{
		Live.NormalTexturePath = FString();
	}
	if (decides(EMaterialLeaf::NormalScale))
	{
		Live.NormalScale = Data.Normal.Scale;
	}
	if (decides(EMaterialLeaf::OcclusionTexture))
	{
		Live.OcclusionTexturePath = FString();
	}
	if (decides(EMaterialLeaf::OcclusionStrength))
	{
		Live.OcclusionStrength = Data.Occlusion.Strength;
	}
	if (decides(EMaterialLeaf::AlphaMode))
	{
		Live.AlphaMode = Data.Alpha.Mode;
	}
	if (decides(EMaterialLeaf::AlphaCutoff))
	{
		Live.AlphaCutoff = Data.Alpha.Cutoff;
	}
	if (decides(EMaterialLeaf::DoubleSided))
	{
		Live.bDoubleSided = Data.bDoubleSided;
	}
	if (decides(EMaterialLeaf::SpecularFactor))
	{
		Live.SpecularFactor = Data.Specular.Factor;
	}
	if (decides(EMaterialLeaf::SpecularIor))
	{
		Live.Ior = Data.Specular.Ior;
	}
	if (decides(EMaterialLeaf::SpecularTransmission))
	{
		Live.Transmission = Data.Specular.Transmission;
	}

	// The derived state, as the legacy library derives it (UpdateDerivedState): a base colour texture that resolves - a
	// decided id with a record (what made today's decided file non-empty), or a non-empty default string. bAlphaBlend still
	// holds the default's (no leaf decides it).
	const bool bBaseColorTexture = decides(EMaterialLeaf::AlbedoTexture)
		? textureId(0u).IsValid() && TextureExists(textureId(0u))
		: !Live.BaseColorTexturePath.IsEmpty();
	Live.Flags << (EMaterialFlags::UseBaseColorTexture + bBaseColorTexture);
	Live.bAlphaBlend = Live.bAlphaBlend || Live.AlphaMode == EAlphaMode::Blend;
}
}


void ApplyMaterialData (
	const SMaterialData& Data,
	uint64 Mask,
	const SMaterialFields& Default,
	TFunctionRef<bool(assets::SAssetId64)> TextureExists,
	std::span<const assets::SAssetId64> TextureIds,
	SMaterialFields& Out)
{
	frt_assert(&Out != &Default);

	// From scratch: the default's fields, then the overlay and the derived state.
	Out = Default;
	OverlayAndDerive(Data, Mask, TextureExists, TextureIds, Out);
}

void ApplyMaterialData (
	const SMaterialData& Data,
	uint64 Mask,
	TFunctionRef<bool(assets::SAssetId64)> TextureExists,
	std::span<const assets::SAssetId64> TextureIds,
	FStringView Name,
	SMaterial& Out)
{
	// The rule over SMaterial{}'s record (SMaterialFields{}: no texture string, so an undecided texture leaf stays without
	// one), then the payload: the fields as the rule left them, each decided texture leaf its id.
	static const SMaterialFields noDefault {};
	SMaterialFields fields;
	ApplyMaterialData(Data, Mask, noDefault, TextureExists, TextureIds, fields);

	frt_assert(TextureIds.empty() || TextureIds.size() == MaterialTextureCount);
	const std::array<assets::SAssetId64, MaterialTextureCount> authored = GetMaterialTextureIds(Data);
	const auto texture = [&] (uint32 Index, EMaterialLeaf Leaf)
	{
		frt_assert(MaterialTextureLeaves[Index] == Leaf);
		assets::TSoftAssetRef<STexture> reference;
		if ((Mask & GetMaterialLeafBit(Leaf)) != 0u)
		{
			reference.Id = TextureIds.size() == MaterialTextureCount ? TextureIds[Index] : authored[Index];
		}
		return reference;
	};

	Out = SMaterial {};
	Out.Name = FString(Name);
	Out.DiffuseAlbedo = fields.DiffuseAlbedo;
	Out.BaseColorTexture = texture(0u, EMaterialLeaf::AlbedoTexture);
	Out.Metallic = fields.Metallic;
	Out.Roughness = fields.Roughness;
	Out.MetallicRoughnessTexture = texture(2u, EMaterialLeaf::MetallicRoughnessTexture);
	Out.NormalTexture = texture(3u, EMaterialLeaf::NormalTexture);
	Out.NormalScale = fields.NormalScale;
	Out.OcclusionTexture = texture(4u, EMaterialLeaf::OcclusionTexture);
	Out.OcclusionStrength = fields.OcclusionStrength;
	Out.Emissive = fields.Emissive;
	Out.EmissiveIntensity = fields.EmissiveIntensity;
	Out.EmissiveTexture = texture(1u, EMaterialLeaf::EmissiveTexture);
	Out.AlphaMode = fields.AlphaMode;
	Out.AlphaCutoff = fields.AlphaCutoff;
	Out.bDoubleSided = fields.bDoubleSided;
	Out.SpecularFactor = fields.SpecularFactor;
	Out.Ior = fields.Ior;
	Out.Transmission = fields.Transmission;
	Out.Flags = fields.Flags;
}


#if FRT_WITH_DEV_TOOLS
namespace
{
FString DescribeFloat (float Value)
{
	return FString::Format("{} ({:08x})", Value, std::bit_cast<uint32>(Value));
}

FString DescribeColor (const SColor& Color)
{
	return FString::Format(
		"[{}, {}, {}, {}] ({:08x} {:08x} {:08x} {:08x})", Color.R, Color.G, Color.B, Color.A,
		std::bit_cast<uint32>(Color.R), std::bit_cast<uint32>(Color.G), std::bit_cast<uint32>(Color.B),
		std::bit_cast<uint32>(Color.A));
}

bool SameBits (float A, float B) noexcept
{
	return std::bit_cast<uint32>(A) == std::bit_cast<uint32>(B);
}

bool SameBits (const SColor& A, const SColor& B) noexcept
{
	return SameBits(A.R, B.R) && SameBits(A.G, B.G) && SameBits(A.B, B.B) && SameBits(A.A, B.A);
}

FString Differs (FStringView Field, FStringView A, FStringView B)
{
	return FString::Format("{}: A {}, B {}", Field, A, B);
}
}


std::optional<FString> DiffMaterialFields (const SMaterialFields& A, const SMaterialFields& B)
{
	const auto color = [&] (FStringView Field, const SColor& ValueA, const SColor& ValueB) -> std::optional<FString>
	{
		return SameBits(ValueA, ValueB)
			? std::nullopt
			: std::optional<FString>(Differs(Field, DescribeColor(ValueA).View(), DescribeColor(ValueB).View()));
	};
	const auto number = [&] (FStringView Field, float ValueA, float ValueB) -> std::optional<FString>
	{
		return SameBits(ValueA, ValueB)
			? std::nullopt
			: std::optional<FString>(Differs(Field, DescribeFloat(ValueA).View(), DescribeFloat(ValueB).View()));
	};
	const auto text = [&] (FStringView Field, const FString& ValueA, const FString& ValueB) -> std::optional<FString>
	{
		return ValueA == ValueB
			? std::nullopt
			: std::optional<FString>(
				Differs(Field, FString::Format("'{}'", ValueA).View(), FString::Format("'{}'", ValueB).View()));
	};

	if (std::optional<FString> diff = color("DiffuseAlbedo", A.DiffuseAlbedo, B.DiffuseAlbedo))
	{
		return diff;
	}
	if (std::optional<FString> diff = text("BaseColorTexturePath", A.BaseColorTexturePath, B.BaseColorTexturePath))
	{
		return diff;
	}
	if (std::optional<FString> diff = number("Metallic", A.Metallic, B.Metallic))
	{
		return diff;
	}
	if (std::optional<FString> diff = number("Roughness", A.Roughness, B.Roughness))
	{
		return diff;
	}
	if (std::optional<FString> diff = color("Emissive", A.Emissive, B.Emissive))
	{
		return diff;
	}
	if (std::optional<FString> diff = number("EmissiveIntensity", A.EmissiveIntensity, B.EmissiveIntensity))
	{
		return diff;
	}
	if (std::optional<FString> diff = text("EmissiveTexturePath", A.EmissiveTexturePath, B.EmissiveTexturePath))
	{
		return diff;
	}
	if (std::optional<FString> diff =
		text("MetallicRoughnessTexturePath", A.MetallicRoughnessTexturePath, B.MetallicRoughnessTexturePath))
	{
		return diff;
	}
	if (std::optional<FString> diff = text("NormalTexturePath", A.NormalTexturePath, B.NormalTexturePath))
	{
		return diff;
	}
	if (std::optional<FString> diff = number("NormalScale", A.NormalScale, B.NormalScale))
	{
		return diff;
	}
	if (std::optional<FString> diff = text("OcclusionTexturePath", A.OcclusionTexturePath, B.OcclusionTexturePath))
	{
		return diff;
	}
	if (std::optional<FString> diff = number("OcclusionStrength", A.OcclusionStrength, B.OcclusionStrength))
	{
		return diff;
	}
	if (A.AlphaMode != B.AlphaMode)
	{
		return Differs("AlphaMode", enum_::ToString(A.AlphaMode), enum_::ToString(B.AlphaMode));
	}
	if (std::optional<FString> diff = number("AlphaCutoff", A.AlphaCutoff, B.AlphaCutoff))
	{
		return diff;
	}
	if (A.bDoubleSided != B.bDoubleSided)
	{
		return Differs("bDoubleSided", A.bDoubleSided ? "true" : "false", B.bDoubleSided ? "true" : "false");
	}
	if (std::optional<FString> diff = number("SpecularFactor", A.SpecularFactor, B.SpecularFactor))
	{
		return diff;
	}
	if (std::optional<FString> diff = number("Ior", A.Ior, B.Ior))
	{
		return diff;
	}
	if (std::optional<FString> diff = number("Transmission", A.Transmission, B.Transmission))
	{
		return diff;
	}
	if (A.Flags.Flags != B.Flags.Flags)
	{
		return Differs(
			"Flags", FString::Format("{:#x}", A.Flags.Flags).View(), FString::Format("{:#x}", B.Flags.Flags).View());
	}
	return std::nullopt;
}
#endif
}
