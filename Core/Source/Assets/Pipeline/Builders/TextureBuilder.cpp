#include "Assets/Pipeline/Builders/TextureBuilder.h"

#include <algorithm>
#include <climits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/BuilderGuard.h"
#include "Assets/KeyWriter.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/TextureKernel.h"
#include "Assets/Pipeline/Builders/TranslatedImage.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Types/TextureTypes.h"


// The Texture builder (TextureBuilder.h; AssetManager-Design §7.11, §7.13, §11.3; M8 decisions 22, 23, 26, 47; piece K8b;
// M9c decisions 9-11 and 46). A builder source (Assets/BuilderVersions.inl, the Texture row, with the kernel and the PSD
// reader, TextureTypes, CookedLayout, CookedContainer, TranslatedImage.h, AssetId and stb_image): a pure function of the
// source's bytes (or its record's translated image), the resolved settings and the step's label, reached through
// IBuildContext only, so Tools/Lint/CheckPipeline.py passes over it.
namespace frt::assets
{
namespace
{
// The settings it reads (frt.TextureSettings, Pipeline/ImporterTable.cpp) and their key baselines (§7.4 "Omission
// semantics": a field at its baseline is left out of the key, so a new field keeps every old key).
constexpr FStringLiteral ColorSpaceField = "ColorSpace";
constexpr FStringLiteral MipsField = "Mips";
constexpr FStringLiteral MaxSizeField = "MaxSize";
constexpr FStringLiteral CompressionField = "Compression";
constexpr FStringLiteral ColorSpaceBaseline = "Srgb";
constexpr FStringLiteral MipsBaseline = "Box";
constexpr FStringLiteral MipsNone = "None";
constexpr FStringLiteral CompressionBaseline = "None";
// An embedded image's sub-asset label, `image:<label>` (M9c decision 46): its translated image is `Image:<label>`.
constexpr FStringLiteral EmbeddedImagePrefix = "image:";

/**
 * The label of the (sub)asset Asset, empty for the main asset: what follows the '#' that ends the file in its mount path
 * ("<file>#<label>"). A file name and a label may both hold '#' (an unnamed glTF image is `image:#0`, a name's second use
 * `image:Albedo#2`: GltfLabels.cpp's CLabelSet), so the label is the suffix after a '#' whose id (MakeSubId) is the asset's.
 * A sub-asset renamed in its meta keeps an older label's id (SubAssets.Renamed): its label is then the first suffix that names
 * an embedded image - a file's mount path holds no ':' (no Windows file or folder name does), so the first "#image:" begins
 * the label, which may hold another (`image:Panel#image:Detail`) - else what follows the last '#' (a `variant:<Space>`, whose
 * label holds no '#', or a sub-asset of another kind, which ReadSettings refuses).
 */
FStringView GetStepLabel (const SBuildAssetInfo& Asset) noexcept
{
	if (Asset.Id.SubId == 0u)
	{
		return FStringView();
	}
	const FStringView path = Asset.MountPath;
	for (uint32 hash = path.Find('#'); hash != FStringView::NotFound; hash = path.Find('#', hash + 1u))
	{
		if (MakeSubId(path.Mid(hash + 1u)) == Asset.Id.SubId)
		{
			return path.Mid(hash + 1u);
		}
	}
	for (uint32 hash = path.Find('#'); hash != FStringView::NotFound; hash = path.Find('#', hash + 1u))
	{
		if (path.Mid(hash + 1u).StartsWith(EmbeddedImagePrefix))
		{
			return path.Mid(hash + 1u);
		}
	}
	const uint32 last = path.FindLast('#');
	return last != FStringView::NotFound ? path.Mid(last + 1u) : FStringView();
}

// The effective text of the setting Name; empty when no settings were resolved (a test's direct call: the defaults).
FStringView FindSetting (const SResolvedSettings& Settings, FStringView Name) noexcept
{
	if (Settings.Table == nullptr)
	{
		return FStringView();
	}
	for (const SSettingValue& value : Settings.Values)
	{
		if (value.Field < Settings.Table->Fields.size() && Settings.Table->Fields[value.Field].Name == Name)
		{
			return value.Text;
		}
	}
	return FStringView();
}

// A setting at its baseline, an empty text (no settings resolved) included.
bool IsBaseline (FStringView Text, FStringView Baseline) noexcept
{
	return Text.IsEmpty() || Text == FStringView(Baseline);
}


// What the settings make of a build, checked.
struct SBuildSettings
{
	ETextureColorSpace Space = ETextureColorSpace::Srgb;
	STextureMipOptions Mips;
};


class CTextureBuilder final : public IAssetBuilder
{
public:
	CTextureBuilder () noexcept
	{
		Info.Name = TextureBuilderName;
		Info.Bucket = TextureBuilderName;
		// The row's GUID: the version every Texture key carries (WriteBuilderKeyHeader reads the same row).
		const SBuilderInfo* const row = FindBuilder(TextureBuilderName);
		Info.Version = row != nullptr ? row->Version : SGuid {};
		Info.Facet = ETargetFacet::Rhi;
		Info.bNeedsRhi = true;
		Info.bDeterministic = true;
		Info.bThreadSafe = true;
		Info.Cache = ECachePolicy::Store;
	}

	virtual const SAssetBuilderInfo& GetInfo () const override { return Info; }

	/**
	 * The settings that shape the output (decision 22): ColorSpace, Mips, MaxSize and Compression, each left out at its
	 * baseline (Srgb, Box, 0, None), enums by name. Variants never: it decides which steps exist, not what one builds. A
	 * variant step's space is its label, which the build service writes into every sub-asset step's key ("Label"); this
	 * call sees the file's settings only, so its ColorSpace is the main one there too (IAssetBuilder's signature is v9 ABI).
	 */
	virtual void WriteKeySettings (
		const SResolvedSettings& Settings,
		const STargetView& /*Target*/,
		CKeyWriter& Writer) const override
	{
		const FStringView space = FindSetting(Settings, ColorSpaceField);
		if (!IsBaseline(space, ColorSpaceBaseline))
		{
			Writer.WriteEnum(ColorSpaceField, space);
		}
		const FStringView mips = FindSetting(Settings, MipsField);
		if (!IsBaseline(mips, MipsBaseline))
		{
			Writer.WriteEnum(MipsField, mips);
		}
		const FStringView maxSize = FindSetting(Settings, MaxSizeField);
		if (!maxSize.IsEmpty())
		{
			// A value that is no whole number keys as its text: the build fails on it, and a fixed text keeps that failure.
			const std::optional<int64> value = maxSize.ToInt64();
			if (!value.has_value())
			{
				Writer.WriteStr(MaxSizeField, maxSize);
			}
			else if (*value != 0)
			{
				Writer.WriteI64(MaxSizeField, *value);
			}
		}
		const FStringView compression = FindSetting(Settings, CompressionField);
		if (!IsBaseline(compression, CompressionBaseline))
		{
			Writer.WriteEnum(CompressionField, compression);
		}
	}

	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& Settings,
		SBuildOutputs& Out) const override
	{
		if (Context.IsCancelled())
		{
			return EBuildResult::Cancelled;
		}
		// The step's label: none (the image), `variant:<Space>` (decision 26) or `image:<label>` (an embedded image, M9c decision
		// 46), which builds as its record's main settings say until its translated image names a space.
		const FStringView label = GetStepLabel(Context.GetAsset());
		const bool bEmbedded = label.StartsWith(EmbeddedImagePrefix);
		SBuildSettings settings;
		if (!ReadSettings(Context, Settings, bEmbedded ? FStringView() : label, settings))
		{
			return EBuildResult::Failed;
		}

		// The image's bytes (M9c decision 11): the source's, or - when the record has a Translate step - its translated image,
		// `Image` (a Krita record's merged image) or `Image:<label>`, by content.
		std::span<const uint8> imageBytes;
		if (!Context.HasTranslate())
		{
			if (bEmbedded)
			{
				Fail(
					Context,
					FString::Format(
						"sub-asset '{}' is an embedded image, and its record has no Translate step to write it", label),
					FStringView());
				return EBuildResult::Failed;
			}
			imageBytes = Context.ReadSource();
		}
		else
		{
			const FString value = bEmbedded
				? MakeImageValueName(label.RightChop(EmbeddedImagePrefix.Len()))
				: FString(TranslatedImageValueName);
			SBlobView blob;
			switch (Context.GetIntermediate(value.View(), blob))
			{
				case EInputResult::Ok: break;
				case EInputResult::NotReady: return EBuildResult::NeedInputs;
				case EInputResult::Missing:
				case EInputResult::Failed:
				default:
				{
					// The build service reported the cause (a Translate step that wrote no such value reports nothing): this is the
					// consequence, without a code.
					SDiagnostic diagnostic;
					diagnostic.Severity = ESeverity::Error;
					diagnostic.Subject = FString(Context.GetAsset().MountPath);
					diagnostic.Message = FString::Format(
						"its record's translated image '{}' cannot be read, so the texture is not built", value);
					Context.Report(diagnostic);
					return EBuildResult::Failed;
				}
			}
			const std::optional<STranslatedImage> translated = ReadTranslatedImage(blob.Bytes);
			if (!translated.has_value())
			{
				Fail(
					Context,
					FString::Format(
						"the value '{}' of its record's Translate step is no translated image (TranslatedImage.h)",
						value),
					FStringView());
				return EBuildResult::Failed;
			}
			if (const std::optional<ETextureColorSpace> space = ToTextureColorSpace(translated->Space))
			{
				// An image that names its space (an embedded image's first use): the Texture defaults in that space.
				settings = SBuildSettings {};
				settings.Space = *space;
			}
			imageBytes = translated->Image;
		}

		// The image: the kernel's decode of exactly the bytes the key hashed (a PSD's composite through PsdKernel.h, M9c
		// decision 9; one it refuses is IMP011, decision 10).
		FString error;
		STextureImage image;
		bool bUnsupported = false;
		if (!DecodeTextureImage(imageBytes, image, error, &bUnsupported))
		{
			Fail(Context, error, FStringView(), bUnsupported ? Imp011 : Build001);
			return EBuildResult::Failed;
		}
		if (Context.IsCancelled())
		{
			return EBuildResult::Cancelled;
		}
		// An image MaxSize leaves at its own size (no limit, or one it already fits) is its own mip 0, so one past the texture
		// limit is refused here, by the plan of that mip alone, before the kernel spends a mip chain on it (a 20000x20000
		// source: about 2 GB of mips and seconds of filtering). An image MaxSize cuts is checked by the plan below, after the cut.
		const uint32 maxSize = settings.Mips.MaxSize;
		if (maxSize == 0u || (image.Width <= maxSize && image.Height <= maxSize))
		{
			STexturePlan mip0;
			if (!PlanTextureChunks(image.Width, image.Height, 1u, mip0, &error))
			{
				Fail(Context, FString::Format("the image cannot be a texture: {}", error), FStringView());
				return EBuildResult::Failed;
			}
		}

		// The kernel's mips in the step's space, cut by MaxSize and Mips, and the full chain's mean colour.
		STextureMips mips;
		if (!BuildTextureMips(image, settings.Space, settings.Mips, mips))
		{
			Fail(
				Context,
				FString::Format("the texture kernel made no mips of the {}x{} image", image.Width, image.Height),
				FStringView());
			return EBuildResult::Failed;
		}
		image = STextureImage {};   // the decoded texels are mip 0 now: free the copy before the layout's
		if (Context.IsCancelled())
		{
			return EBuildResult::Cancelled;
		}

		// The layout (decision 23): the chunk plan of the kept mips, the Header through WriteCookedContainer, then every
		// chunk in chunk order in the D3D12 copy layout, padding zeroed.
		STexturePlan plan;
		if (!PlanTextureChunks(mips.Width, mips.Height, static_cast<uint32>(mips.Mips.size()), plan, &error))
		{
			Fail(Context, FString::Format("the image cannot be a texture: {}", error), FStringView());
			return EBuildResult::Failed;
		}
		SCookedTexture texture = MakeCookedTexture(plan, settings.Space);
		texture.SetMeanColor(mips.MeanColor);
		std::vector<uint8> header;
		if (!WriteCookedTextureHeader(texture, header, &error))
		{
			Fail(Context, FString::Format("the texture's header cannot be written: {}", error), FStringView());
			return EBuildResult::Failed;
		}
		Out.Add("Header") = std::move(header);
		for (size_t index = 0u; index < plan.Chunks.size(); ++index)
		{
			const STextureChunk& chunk = plan.Chunks[index];
			// Polled between mips: a chunk holds one mip, a band of one, or the tail.
			if (Context.IsCancelled())
			{
				return EBuildResult::Cancelled;
			}
			std::vector<uint8> bytes;
			if (!WriteTextureChunk(plan, chunk, mips.Mips, bytes))
			{
				Fail(
					Context,
					FString::Format("chunk {} cannot be laid out from the kernel's mips", GetTextureChunkName(chunk)),
					FStringView());
				return EBuildResult::Failed;
			}
			// Added after it is filled: Add may move the values.
			Out.Add(GetTextureChunkName(chunk).View(), EOutputDestination::GpuTexture) = std::move(bytes);
			// The chunks run in mip order (each mip's chunk or bands, then the tail), so a tight mip no later chunk reads is
			// freed now: the kernel's mips and their laid-out copies are never both held whole (16384x16384: 1.33 GiB each).
			const uint32 nextMip = index + 1u < plan.Chunks.size() ? plan.Chunks[index + 1u].Mip : plan.MipCount;
			for (uint32 mip = chunk.Mip; mip < nextMip; ++mip)
			{
				std::vector<uint8>().swap(mips.Mips[mip]);
			}
		}
		return EBuildResult::Ok;
	}

private:
	SAssetBuilderInfo Info;

	// One BUILD001 (or Code) on the asset (Subject its mount path; FieldPath the setting at fault, if one is).
	static void Fail (IBuildContext& Context, FString Message, FStringView FieldPath, uint32 Code = Build001)
	{
		SDiagnostic diagnostic;
		diagnostic.Severity = ESeverity::Error;
		diagnostic.Code = Code;
		diagnostic.Subject = FString(Context.GetAsset().MountPath);
		diagnostic.FieldPath = FString(FieldPath);
		diagnostic.Message = std::move(Message);
		Context.Report(diagnostic);
	}

	/**
	 * The step's space and mip options: a `variant:<Space>` sub-asset's space is its label's (decision 26), the main asset's
	 * (Label empty) the resolved ColorSpace; Mips None keeps mip 0 alone; MaxSize > 0 cuts the chain (decision 22). Settings
	 * without the Texture fields (an embedded image's record, a model: M9c decision 46) give the defaults. False after one
	 * BUILD001 for a value the settings' schema should not have let through, or a sub-asset that is no variant.
	 */
	static bool ReadSettings (
		IBuildContext& Context,
		const SResolvedSettings& Settings,
		FStringView Label,
		SBuildSettings& Out)
	{
		if (!Label.IsEmpty())
		{
			const FStringView label = Label;
			const std::optional<ETextureColorSpace> space = ParseTextureVariantLabel(label);
			if (!space.has_value())
			{
				Fail(
					Context,
					FString::Format(
						"sub-asset '{}' is no variant: a texture builds itself and its variant:<Space> sub-assets "
						"(Srgb, Linear or Normal)",
						label),
					FStringView());
				return false;
			}
			Out.Space = *space;
		}
		else
		{
			const FStringView space = FindSetting(Settings, ColorSpaceField);
			const std::optional<ETextureColorSpace> parsed =
				space.IsEmpty() ? std::optional(ETextureColorSpace::Srgb) : ParseTextureColorSpaceName(space);
			if (!parsed.has_value())
			{
				Fail(
					Context, FString::Format("ColorSpace '{}' is no colour space (Srgb, Linear or Normal)", space),
					"Settings.ColorSpace");
				return false;
			}
			Out.Space = *parsed;
		}

		const FStringView mips = FindSetting(Settings, MipsField);
		if (!IsBaseline(mips, MipsBaseline) && mips != FStringView(MipsNone))
		{
			Fail(Context, FString::Format("Mips '{}' is neither Box nor None", mips), "Settings.Mips");
			return false;
		}
		Out.Mips.bMips = mips != FStringView(MipsNone);

		const FStringView maxSize = FindSetting(Settings, MaxSizeField);
		const std::optional<int64> size = maxSize.IsEmpty() ? std::optional<int64>(0) : maxSize.ToInt64();
		if (!size.has_value() || *size < 0)
		{
			Fail(
				Context,
				FString::Format(
					"MaxSize '{}' is no size: 0 (the source's) or the largest width and height in texels", maxSize),
				"Settings.MaxSize");
			return false;
		}
		// Past every side a texture may have, a limit cuts nothing.
		Out.Mips.MaxSize = static_cast<uint32>((std::min)(*size, static_cast<int64>(UINT32_MAX)));

		const FStringView compression = FindSetting(Settings, CompressionField);
		if (!IsBaseline(compression, CompressionBaseline))
		{
			Fail(
				Context, FString::Format("Compression '{}' is not one this build makes (None)", compression),
				"Settings.Compression");
			return false;
		}
		return true;
	}
};
}


const IAssetBuilder& GetTextureBuilder () noexcept
{
	static const CTextureBuilder builder;
	return builder;
}
}
