#pragma once

#include <optional>
#include <span>
#include <vector>

#include "CoreTypes.h"
#include "Assets/Types/TextureTypes.h"
#include "Containers/String.h"


/**
 * A translated image (M9c decisions 11 and 46): an image an importer's Translate step writes as an intermediate value for
 * the record's Texture steps, which read it through IBuildContext::GetIntermediate instead of their source - Krita's merged
 * image (`Image`) and a model's embedded images (`Image:<label>`). One format for both, with one header, so the Texture
 * builder reads every intermediate image through ReadTranslatedImage:
 *
 *   'F' 'R' 'I' 'M', u8 Version (1), u8 ColorSpace (ETranslatedImageSpace), u16 0, then the image's bytes as stored
 *   (a PNG or a JPEG, decoded by the Texture kernel)
 *
 * ColorSpace FromSettings (Krita's) builds with the record's own Texture settings; any other space (an embedded image's,
 * the space of its first use in the model's materials) builds with the Texture defaults in that space. Pure and inline:
 * builder rows list this file (CheckPipeline.py), and it reads and writes bytes only.
 */
namespace frt::assets
{
// The value name of a record's one translated image (a Krita record's merged image).
inline constexpr FStringLiteral TranslatedImageValueName = "Image";

// The value name of an embedded image's translated image, `Image:<label>` (decision 46): Label is the image's label, what its
// sub-asset's label `image:<label>` holds after the kind ("Rock_d" for `image:Rock_d` gives "Image:Rock_d").
[[nodiscard]] inline FString MakeImageValueName (FStringView Label)
{
	return FString::Format("{}:{}", TranslatedImageValueName, Label);
}

// A translated image's colour space: FromSettings, or the space it builds in. Stored in the header: pinned.
enum class ETranslatedImageSpace : uint8
{
	FromSettings = 0,   // the record's own Texture settings (ColorSpace and the rest): Krita's merged image
	Srgb = 1,           // ETextureColorSpace::Srgb, with the Texture defaults: base colour, emissive
	Linear = 2,         // ETextureColorSpace::Linear: metallic-roughness, occlusion
	Normal = 3,         // ETextureColorSpace::Normal: normal
};

// The texture colour space Space builds in; nullopt for FromSettings (the record's settings decide).
[[nodiscard]] constexpr std::optional<ETextureColorSpace> ToTextureColorSpace (ETranslatedImageSpace Space) noexcept
{
	switch (Space)
	{
		case ETranslatedImageSpace::Srgb: return ETextureColorSpace::Srgb;
		case ETranslatedImageSpace::Linear: return ETextureColorSpace::Linear;
		case ETranslatedImageSpace::Normal: return ETextureColorSpace::Normal;
		case ETranslatedImageSpace::FromSettings: break;
	}
	return std::nullopt;
}

// The translated-image space of a texture colour space (an embedded image's first use).
[[nodiscard]] constexpr ETranslatedImageSpace ToTranslatedImageSpace (ETextureColorSpace Space) noexcept
{
	switch (Space)
	{
		case ETextureColorSpace::Srgb: return ETranslatedImageSpace::Srgb;
		case ETextureColorSpace::Linear: return ETranslatedImageSpace::Linear;
		case ETextureColorSpace::Normal: return ETranslatedImageSpace::Normal;
	}
	return ETranslatedImageSpace::Srgb;
}

inline constexpr uint8 TranslatedImageMagic[4] = { 'F', 'R', 'I', 'M' };
inline constexpr uint8 TranslatedImageVersion = 1u;
inline constexpr size_t TranslatedImageHeaderBytes = 8u;


// What a translated image holds: its colour space and the image's bytes (a view of the value read).
struct STranslatedImage
{
	ETranslatedImageSpace Space = ETranslatedImageSpace::FromSettings;
	std::span<const uint8> Image;
};


// Space's header, then Image's bytes, appended to Out (an output value's bytes).
inline void WriteTranslatedImage (ETranslatedImageSpace Space, std::span<const uint8> Image, std::vector<uint8>& Out)
{
	Out.insert(Out.end(), std::begin(TranslatedImageMagic), std::end(TranslatedImageMagic));
	Out.push_back(TranslatedImageVersion);
	Out.push_back(static_cast<uint8>(Space));
	Out.push_back(0u);
	Out.push_back(0u);
	Out.insert(Out.end(), Image.begin(), Image.end());
}

// Value's colour space and image (viewing Value); nullopt for a bad magic, another version, a colour space that is not
// one of ETranslatedImageSpace's, nonzero reserved bytes, or a value shorter than the header.
[[nodiscard]] inline std::optional<STranslatedImage> ReadTranslatedImage (std::span<const uint8> Value) noexcept
{
	if (Value.size() < TranslatedImageHeaderBytes || Value[0] != TranslatedImageMagic[0]
		|| Value[1] != TranslatedImageMagic[1] || Value[2] != TranslatedImageMagic[2]
		|| Value[3] != TranslatedImageMagic[3] || Value[4] != TranslatedImageVersion
		|| Value[5] > static_cast<uint8>(ETranslatedImageSpace::Normal) || Value[6] != 0u || Value[7] != 0u)
	{
		return std::nullopt;
	}
	return STranslatedImage { static_cast<ETranslatedImageSpace>(Value[5]), Value.subspan(TranslatedImageHeaderBytes) };
}
}
