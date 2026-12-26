// A translated image (Assets/Pipeline/Builders/TranslatedImage.h; M9c decisions 11 and 46): the header an importer's Translate
// writes before an intermediate image, which the Texture builder reads. Invariants:
// - WriteTranslatedImage writes 'FRIM', version 1, the colour space, two zero bytes, then the image's bytes unchanged, and
//   ReadTranslatedImage gives back the space and a view of exactly those bytes, for every space; a PNG written so decodes
//   through the Texture kernel to its texels;
// - the colour spaces are pinned (FromSettings 0, Srgb 1, Linear 2, Normal 3: stored in the header) and map onto the texture
//   colour spaces both ways, FromSettings onto none;
// - a bad magic, another version, an unknown colour space, nonzero reserved bytes and anything shorter than the header are
//   refused, and an empty image after the header is not;
// - the value names: "Image", and "Image:<label>" for an embedded image's label.
// Seen failing with ReadTranslatedImage not checking the colour space (the unknown-space case read a value).
#include <gtest/gtest.h>

#include <vector>

#include "Assets/DccFixtures.h"

#include "Assets/Pipeline/Builders/TextureKernel.h"
#include "Assets/Pipeline/Builders/TranslatedImage.h"
#include "Containers/String.h"

using namespace frt;
using namespace frt::assets;


TEST(TranslatedImageTest, AWrittenImageReadsBackWithItsSpaceAndItsBytes)
{
	const std::vector<uint8> texels = { 10u, 20u, 30u, 255u, 40u, 50u, 60u, 128u, 70u, 80u, 90u, 0u, 1u, 2u, 3u, 4u };
	const std::vector<uint8> png = test::MakePng(2u, 2u, texels);
	for (const ETranslatedImageSpace space : {
		ETranslatedImageSpace::FromSettings, ETranslatedImageSpace::Srgb, ETranslatedImageSpace::Linear,
		ETranslatedImageSpace::Normal
	})
	{
		SCOPED_TRACE(static_cast<int>(space));
		std::vector<uint8> value = { 0xAAu };   // appended to what is there
		WriteTranslatedImage(space, png, value);
		ASSERT_EQ(value.size(), 1u + TranslatedImageHeaderBytes + png.size());
		EXPECT_EQ(
			std::vector<uint8>(value.begin() + 1, value.begin() + 9),
			(std::vector<uint8> { 'F', 'R', 'I', 'M', 1u, static_cast<uint8>(space), 0u, 0u }));
		const std::optional<STranslatedImage> read = ReadTranslatedImage(std::span<const uint8>(value).subspan(1u));
		ASSERT_TRUE(read.has_value());
		EXPECT_EQ(read->Space, space);
		EXPECT_EQ(std::vector<uint8>(read->Image.begin(), read->Image.end()), png);
		EXPECT_EQ(read->Image.data(), value.data() + 1u + TranslatedImageHeaderBytes)
			<< "a view of the value, not a copy";
		STextureImage image;
		FString error;
		ASSERT_TRUE(DecodeTextureImage(read->Image, image, error)) << error.CStr();
		EXPECT_EQ(image.Width, 2u);
		EXPECT_EQ(image.Height, 2u);
		EXPECT_EQ(image.Texels, texels);
	}
	std::vector<uint8> empty;
	WriteTranslatedImage(ETranslatedImageSpace::Srgb, {}, empty);
	const std::optional<STranslatedImage> read = ReadTranslatedImage(empty);
	ASSERT_TRUE(read.has_value()) << "a header with no image is a translated image (whose decode then fails)";
	EXPECT_TRUE(read->Image.empty());
}

TEST(TranslatedImageTest, TheColourSpacesArePinnedAndMapOntoTheTextureSpaces)
{
	EXPECT_EQ(static_cast<uint8>(ETranslatedImageSpace::FromSettings), 0u);
	EXPECT_EQ(static_cast<uint8>(ETranslatedImageSpace::Srgb), 1u);
	EXPECT_EQ(static_cast<uint8>(ETranslatedImageSpace::Linear), 2u);
	EXPECT_EQ(static_cast<uint8>(ETranslatedImageSpace::Normal), 3u);
	EXPECT_EQ(ToTextureColorSpace(ETranslatedImageSpace::FromSettings), std::nullopt);
	for (const ETextureColorSpace space :
		{ ETextureColorSpace::Srgb, ETextureColorSpace::Linear, ETextureColorSpace::Normal })
	{
		EXPECT_EQ(ToTextureColorSpace(ToTranslatedImageSpace(space)), space);
	}
	EXPECT_EQ(ToTranslatedImageSpace(ETextureColorSpace::Srgb), ETranslatedImageSpace::Srgb);
	EXPECT_EQ(ToTranslatedImageSpace(ETextureColorSpace::Normal), ETranslatedImageSpace::Normal);
}

TEST(TranslatedImageTest, ABadHeaderIsRefused)
{
	std::vector<uint8> good;
	WriteTranslatedImage(ETranslatedImageSpace::Linear, std::vector<uint8> { 1u, 2u, 3u }, good);
	ASSERT_TRUE(ReadTranslatedImage(good).has_value());
	for (size_t size = 0u; size < TranslatedImageHeaderBytes; ++size)
	{
		EXPECT_FALSE(ReadTranslatedImage(std::span<const uint8>(good.data(), size)).has_value())
			<< "shorter than the header: " << size;
	}
	const auto refused = [&good] (size_t At, uint8 Byte)
	{
		std::vector<uint8> value = good;
		value[At] = Byte;
		return !ReadTranslatedImage(value).has_value();
	};
	EXPECT_TRUE(refused(0u, 'X')) << "magic";
	EXPECT_TRUE(refused(3u, 'm')) << "magic";
	EXPECT_TRUE(refused(4u, 2u)) << "another version";
	EXPECT_TRUE(refused(4u, 0u)) << "another version";
	EXPECT_TRUE(refused(5u, 4u)) << "an unknown colour space";
	EXPECT_TRUE(refused(5u, 0xFFu)) << "an unknown colour space";
	EXPECT_TRUE(refused(6u, 1u)) << "reserved";
	EXPECT_TRUE(refused(7u, 1u)) << "reserved";
}

TEST(TranslatedImageTest, TheValueNamesAreImageAndImageColonLabel)
{
	EXPECT_EQ(FStringView(TranslatedImageValueName), FStringView("Image"));
	EXPECT_EQ(MakeImageValueName("Rock_d"), "Image:Rock_d");
	EXPECT_EQ(MakeImageValueName("Текстура 1"), "Image:Текстура 1");
}
