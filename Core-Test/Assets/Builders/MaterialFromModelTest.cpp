// A model's `material:` sub-assets built by the Material builder from the model's intermediate (Assets/Pipeline/Builders/
// MaterialBuilder.h; AssetManager-Design §7.11, §14.1; M9a decisions 15, 16, 17; piece B9), driven directly through a fake
// build context that plays the record's Translate step: GetIntermediate serves a synthetic intermediate (WriteModelIntermediate
// of materials written here), ResolvePath and GetSubAssetId answer from a table of texture records, GetSubAssetRemap from a
// table of Remap targets, and every call is recorded. Invariants:
// - the sub-asset whose label is the asset's builds from that label's description and nothing else (its source,
//   the model's file, is never read): every factor lands in the cooked frt.Material bit for bit (awkward floats included,
//   among them colour channels whose shortest text rounds twice when it is read through a double; a -0 cooks as +0, the
//   cooked format's rule for every float),
//   the alpha mode by its frt.AlphaMode name, double-sidedness, normal.scale and occlusion.strength as the C++ defaults,
//   and each slot's texture as a soft import; the present mask is every leaf (MaterialAllLeavesMask), also for a material
//   the import sets nothing of; the Header is byte for byte the one a `.frt` document stating the same values for every
//   leaf builds into;
// - a slot's mount path resolves by the variant-first rule: the variant of the slot's space when its record has one (the
//   spaces the GPU scene claims in, MigrateTextures.h's MaterialTextureSlots, and TextureVariantLabel's labels), else the
//   main asset; occlusion, claimed in no space, asks only for the main asset; a path no record answers is no texture and
//   no error, and both probes are asked (recorded Build:Path inputs); an empty slot asks nothing; a slot with a label (FRMI
//   v2, M9c decision 47: an embedded image) asks only which id the model's sub-asset of that label has, and imports it (the
//   model's own entry: a zero GUID);
// - a document whose `base:` names the sub-asset reads its Header by the sub-asset's id and overrides it per leaf (a group
//   leaf it states, a null texture), keeping every other leaf decided; a `base:` naming a `mesh:`, `image:` or `variant:`
//   entry is BUILD001 "not a material" at `base`, asking nothing; one naming a sub-asset by its native id (`sub: $<hex>`,
//   whose kind the builder cannot tell) is BUILD001 at `base` asking for the label, also asking nothing - even when the
//   id is a material's; one naming a label the model no longer has is BUILD001 at `base` naming the label and the model;
// - the base never follows SubAssets.Remap: a document that is its own model's Remap target asks for the imported
//   material's Header (never its own) and builds; the sub-asset's build asks no Remap either;
// - an intermediate not current yet gives NeedInputs once and nothing else; one the build service cannot hand over fails
//   with the service's own BUILD001 where it reports one and one uncoded error of the builder's (the consequence), never a
//   second BUILD001; one that does not read, and one that describes no material (or two) of the sub-asset's label, are one
//   BUILD001 each.
// The builder is dev-only (Release registers none): every case skips in Release.
#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cfloat>
#include <charconv>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

#include "TestCommon.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Meta/MigrateTextures.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/MaterialBuilder.h"
#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/TextureTypes.h"
#include "Graphics/Render/MaterialData.h"
#include "Hash/StableHash.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


namespace
{
#if !FRT_WITH_DEV_TOOLS
#define FRT_SKIP_WITHOUT_DEV_TOOLS() GTEST_SKIP() << "the Material builder is dev-only: Release builds no asset"
#else
#define FRT_SKIP_WITHOUT_DEV_TOOLS() (void)0
#endif

constexpr const char* ModelGuid = "0d1c2b3a49584766a5b4c3d2e1f00a1b";
constexpr const char* DocumentGuid = "1e2d3c4b5a694877b6c5d4e3f2011b2c";
// A texture per intermediate slot (EModelMaterialSlot order: base colour, normal, metallic-roughness, emissive, occlusion).
constexpr const char* TextureGuids[ModelMaterialSlotCount] = {
	"20f1e2d3c4b54a99d8e7f60514233e4f", "31a2b3c4d5e64baae9f80716253440a1", "42b3c4d5e6f74cbbfa091827364551b2",
	"53c4d5e6f7084dcc0b1a29384756620c", "64d5e6f708194edd1c2b3a495867731d",
};
constexpr FStringLiteral TexturePaths[ModelMaterialSlotCount] = {
	"/Project/Моделі/Тіло/Колір.png", "/Project/Моделі/Тіло/normal.png", "/Project/Моделі/Тіло/mr.png",
	"/Project/Моделі/Тіло/emissive.png", "/Project/Моделі/Тіло/occlusion.png",
};
constexpr FStringLiteral ModelPath = "/Project/Моделі/Тіло/Тіло.gltf";
constexpr FStringLiteral DocumentPath = "/Project/Моделі/Тіло/Тіло_mat0.frt";
constexpr FStringLiteral BodyLabel = "material:Тіло";
constexpr FStringLiteral DefaultLabel = "material:#default";

SGuid Guid (const char* Text)
{
	return *SGuid::Parse(Text);
}

reflect::TypeId MaterialType ()
{
	return reflect::CTypeRegistry::Get().Find("frt.Material").Type;
}

SAssetId SubAsset (FStringView Label)
{
	return SAssetId { Guid(ModelGuid), MakeSubId(Label) };
}


/**
 * A build context for one step, recording every call: a document (its text the source) or a model's sub-asset (its source
 * the model's file, which a model material never reads). GetIntermediate plays the record's Translate step.
 */
class CModelBuildContext final : public IBuildContext
{
public:
	CModelBuildContext (FStringView InSource, FStringView MountPath, const SAssetId& Id)
		: Source(
			reinterpret_cast<const uint8*>(InSource.GetData()),
			reinterpret_cast<const uint8*>(InSource.GetData()) + InSource.Len())
		, Path(MountPath)
	{
		Asset.Id = Id;
		Asset.Id64 = MakeAssetId64(Id);
		Asset.MountPath = Path.View();
		Asset.Type = MaterialType();
		Asset.AssetType = EAssetTypeIndex::Material;
	}

	CModelBuildContext (const CModelBuildContext&) = delete;
	CModelBuildContext& operator= (const CModelBuildContext&) = delete;

	virtual std::span<const uint8> ReadSource () override
	{
		++SourceReads;
		return Source;
	}

	virtual EInputResult ReadInputFile (FStringView MountPath, std::vector<uint8>&) override
	{
		FilesAsked.emplace_back(MountPath);
		return EInputResult::Missing;
	}

	virtual EInputResult GetUpstream (const SAssetId& Id, FStringView Value, SBlobView& Out) override
	{
		UpstreamsAsked.emplace_back(Id, FString(Value));
		for (const SUpstream& upstream : Upstreams)
		{
			if (upstream.Id == Id && upstream.Value.View() == Value)
			{
				Out.Bytes = upstream.Bytes;
				Out.Hash = hash::HashContent(upstream.Bytes);
				return EInputResult::Ok;
			}
		}
		return EInputResult::Missing;
	}

	virtual EInputResult GetConfig (FStringView, FStringView, FString&) override { return EInputResult::Missing; }

	virtual reflect::TypeId GetType (FStringView Name) override
	{
		TypesAsked.emplace_back(Name);
		return reflect::CTypeRegistry::Get().Find(Name).Type;
	}

	virtual SAssetId ResolvePath (FStringView MountPath, FStringView Label) override
	{
		PathsAsked.emplace_back(FString(MountPath), FString(Label));
		for (const SRecordPath& record : Records)
		{
			if (record.MountPath.View() == MountPath && record.Label.View() == Label)
			{
				return record.Id;
			}
		}
		return SAssetId {};
	}

	virtual uint32 AddReference (const SAssetId& Id, EDepFlags Kind, FStringView) override
	{
		References.emplace_back(Id, Kind);
		return static_cast<uint32>(References.size() - 1u);
	}

	virtual bool PeekForValidation (FStringView, std::vector<uint8>&) override { return false; }
	virtual void* AllocScratch (size_t, size_t) override { return nullptr; }
	virtual const STargetView& GetTarget () const override { return Target; }
	virtual void Report (const SDiagnostic& Diagnostic) override { Diagnostics.push_back(Diagnostic); }
	virtual bool IsCancelled () const override { return false; }
	virtual const SBuildAssetInfo& GetAsset () const override { return Asset; }

	virtual EInputResult GetIntermediate (FStringView Value, SBlobView& Out) override
	{
		IntermediatesAsked.emplace_back(Value);
		if (IntermediateResult == EInputResult::Ok)
		{
			Out.Bytes = Intermediate;
			Out.Hash = hash::HashContent(Intermediate);
		}
		else if (bIntermediateReports)
		{
			// As the build service does for a record with no Translate step, or one built in memory only.
			SDiagnostic diagnostic;
			diagnostic.Code = Build001;
			diagnostic.Severity = ESeverity::Error;
			diagnostic.Message = "the build service's own error";
			Diagnostics.push_back(std::move(diagnostic));
		}
		return IntermediateResult;
	}

	virtual bool GetSubAssetRemap (FStringView Label, SAssetId& Out, EAssetTypeIndex& OutAssetType) override
	{
		RemapsAsked.emplace_back(Label);
		for (const auto& [label, target] : Remaps)
		{
			if (label.View() == Label)
			{
				Out = target;
				OutAssetType = EAssetTypeIndex::Material;
				return true;
			}
		}
		Out = SAssetId {};
		OutAssetType = EAssetTypeIndex::Invalid;
		return false;
	}

	// M9c (decision 50): no tool runs here; the glTF record has a Translate step, whose intermediate its steps read.
	virtual EInputResult RunTool (const SToolRequest& /*Request*/, SToolResult& /*Out*/) override
	{
		return EInputResult::Missing;
	}

	virtual bool HasTranslate () const override { return true; }

	virtual uint64 GetSubAssetId (FStringView Label) override
	{
		LabelsAsked.emplace_back(Label);
		for (const SRecordPath& record : Records)
		{
			if (record.MountPath.View() == FStringView(ModelPath) && !Label.IsEmpty() && record.Label.View() == Label)
			{
				return record.Id.SubId;
			}
		}
		return 0u;
	}

	// A texture record (Label empty: the main asset; else a sub-asset label) that ResolvePath answers.
	void AddTexture (FStringView MountPath, const char* TextureGuid, FStringView Label = {})
	{
		Records.push_back(SRecordPath {
			FString(MountPath), FString(Label), SAssetId { Guid(TextureGuid), Label.IsEmpty() ? 0u : MakeSubId(Label) }
		});
	}

	void Serve (const SAssetId& Id, std::vector<uint8> Header)
	{
		Upstreams.push_back(SUpstream { Id, FString("Header"), std::move(Header) });
	}

	[[nodiscard]] bool Has (uint32 Code, FStringView Part) const
	{
		return std::any_of(Diagnostics.begin(), Diagnostics.end(), [&] (const SDiagnostic& Diagnostic)
		{
			return Diagnostic.Code == Code && Diagnostic.Message.Contains(Part);
		});
	}

	[[nodiscard]] FString Describe () const
	{
		FString text;
		for (const SDiagnostic& diagnostic : Diagnostics)
		{
			text.AppendFormat(
				"[{} {} {}] {}\n", diagnostic.Subject, diagnostic.FieldPath, diagnostic.Code, diagnostic.Message);
		}
		return text;
	}


	struct SRecordPath
	{
		FString MountPath;
		FString Label;
		SAssetId Id;
	};


	struct SUpstream
	{
		SAssetId Id;
		FString Value;
		std::vector<uint8> Bytes;
	};


	std::vector<uint8> Source;
	FString Path;
	SBuildAssetInfo Asset;
	STargetView Target { "D3D12", "Win64-D3D12" };
	std::vector<uint8> Intermediate;
	EInputResult IntermediateResult = EInputResult::Ok;
	bool bIntermediateReports = false;   // a Missing or Failed answer comes with the service's BUILD001
	std::vector<SRecordPath> Records;
	std::vector<std::pair<FString, SAssetId>> Remaps;
	std::vector<SUpstream> Upstreams;

	uint32 SourceReads = 0u;
	std::vector<FString> IntermediatesAsked;
	std::vector<std::pair<FString, FString>> PathsAsked;
	std::vector<FString> LabelsAsked;
	std::vector<FString> RemapsAsked;
	std::vector<std::pair<SAssetId, FString>> UpstreamsAsked;
	std::vector<FString> FilesAsked;
	std::vector<FString> TypesAsked;
	std::vector<std::pair<SAssetId, EDepFlags>> References;
	std::vector<SDiagnostic> Diagnostics;
};


// A Translate's output: a one-triangle mesh drawn with material 0, and Materials.
std::vector<uint8> MakeIntermediate (std::span<const SModelMaterial> Materials)
{
	const std::vector<graphics::SVertex> vertices(3u);
	const uint32 indices[] = { 0u, 1u, 2u };
	const SModelSection sections[] = { { 0u, 3u, 0u, 3u, 0u } };
	std::vector<uint8> bytes;
	FString error;
	EXPECT_TRUE(WriteModelIntermediate(SModelSettingsEcho {}, vertices, indices, sections, Materials, bytes, &error))
		<< error.CStr();
	return bytes;
}

// The body material: every factor away from its default, some of them floats whose shortest text is long or signed, and
// every slot a texture of TexturePaths.
SModelMaterial BodyMaterial ()
{
	SModelMaterial material;
	material.Label = FString(BodyLabel);
	material.GltfIndex = 0u;
	material.BaseColor[0] = 0.1f;
	material.BaseColor[1] = 1.0f / 3.0f;
	material.BaseColor[2] = -0.0f;
	material.BaseColor[3] = 0.7f;
	material.Metallic = FLT_MIN;
	material.Roughness = 16777217.0f;   // rounds to 2^24 as a float
	material.Emissive[0] = 2.5e-3f;
	material.Emissive[1] = 1.0f;
	material.Emissive[2] = FLT_MAX;
	material.EmissiveIntensity = 3.0f;
	material.AlphaMode = EModelAlphaMode::Mask;
	material.AlphaCutoff = 0.3f;
	material.bDoubleSided = true;
	material.SpecularFactor = 0.5f;
	material.Ior = 1.33f;
	material.Transmission = 0.1f;
	for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
	{
		material.SlotMountPaths[slot] = FString(TexturePaths[slot]);
	}
	return material;
}

SModelMaterial DefaultMaterial ()
{
	SModelMaterial material;
	material.Label = FString(DefaultLabel);
	material.GltfIndex = NoGltfMaterial;
	return material;
}

// A context for the model's sub-asset Label, the intermediate holding Materials.
std::unique_ptr<CModelBuildContext> MakeSubAssetContext (FStringView Label, std::span<const SModelMaterial> Materials)
{
	auto context = std::make_unique<CModelBuildContext>(
		R"({"asset":{"version":"2.0"}})", FString::Format("{}#{}", ModelPath, Label).View(), SubAsset(Label));
	context->Intermediate = MakeIntermediate(Materials);
	return context;
}

// Every texture of TexturePaths a main-asset record.
void AddMainTextures (CModelBuildContext& Context)
{
	for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
	{
		Context.AddTexture(TexturePaths[slot], TextureGuids[slot]);
	}
}

std::unique_ptr<CModelBuildContext> MakeDocumentContext (FStringView Body, const char* AssetGuid = DocumentGuid)
{
	return std::make_unique<CModelBuildContext>(
		FString::Format("$type: frt.Material\n$version: 4\n{}", Body).View(), DocumentPath,
		SAssetId { Guid(AssetGuid), 0u });
}

// Runs the Material builder; the Header value, or nothing (with the result).
std::optional<std::vector<uint8>> Build (CModelBuildContext& Context, EBuildResult* OutResult = nullptr)
{
	SBuildOutputs outputs;
	const EBuildResult result = GetMaterialBuilder().Build(Context, SResolvedSettings {}, outputs);
	if (OutResult != nullptr)
	{
		*OutResult = result;
	}
	if (result != EBuildResult::Ok)
	{
		EXPECT_TRUE(outputs.Values.empty()) << "a step that did not build outputs nothing";
		return std::nullopt;
	}
	EXPECT_EQ(outputs.Values.size(), 1u);
	return outputs.Values.empty() ? std::nullopt : std::optional<std::vector<uint8>>(outputs.Values[0].Bytes);
}


// A built Header decoded as the material type decodes it: its mask, its import table and the data.
struct SDecoded
{
	uint64 Mask = 0u;
	std::vector<SCookedImport> Imports;
	graphics::SMaterialData Data;
};


SDecoded Decode (const std::vector<uint8>& Header, const SGuid& Self)
{
	SDecoded out;
	SCookedDataView view;
	EXPECT_TRUE(ReadCookedDataChunk(Header, view));
	EXPECT_EQ(view.Header.TypeVersion, graphics::MaterialTypeVersion);
	EXPECT_EQ(view.Header.TypeId, GetCookedTypeId("frt.Material"));
	if (view.Payload.size() < 8u)
	{
		ADD_FAILURE() << "no mask";
		return out;
	}
	out.Mask = ReadCookedLe(view.Payload, 0u, 8u);
	std::vector<SAssetId64> ids;
	for (uint32 i = 0u; i < view.ImportCount; ++i)
	{
		const SCookedImport import = view.GetImport(i);
		out.Imports.push_back(import);
		ids.push_back(MakeAssetId64(SAssetId { import.Guid.IsValid() ? import.Guid : Self, import.SubId }));
	}
	const std::span<const uint8> stream = view.Payload.subspan(8u);
	EXPECT_EQ(reflect::ReadCooked(MaterialType(), stream, &out.Data, ids), stream.size());
	return out;
}

uint32 Bits (float Value)
{
	return std::bit_cast<uint32>(Value);
}

SAssetId64 TextureId (uint32 Slot, FStringView Label = {})
{
	return MakeAssetId64(SAssetId { Guid(TextureGuids[Slot]), Label.IsEmpty() ? 0u : MakeSubId(Label) });
}

// The intermediate slot holding a GPU-scene slot's leaf (MigrateTextures.h's MaterialTextureSlots).
uint32 IntermediateSlotOf (graphics::EMaterialLeaf Leaf)
{
	switch (Leaf)
	{
		case graphics::EMaterialLeaf::AlbedoTexture: return static_cast<uint32>(EModelMaterialSlot::BaseColor);
		case graphics::EMaterialLeaf::NormalTexture: return static_cast<uint32>(EModelMaterialSlot::Normal);
		case graphics::EMaterialLeaf::MetallicRoughnessTexture:
			return static_cast<uint32>(EModelMaterialSlot::MetallicRoughness);
		case graphics::EMaterialLeaf::EmissiveTexture: return static_cast<uint32>(EModelMaterialSlot::Emissive);
		default: return static_cast<uint32>(EModelMaterialSlot::Occlusion);
	}
}

SAssetId64 DecodedTexture (const graphics::SMaterialData& Data, uint32 Slot)
{
	switch (static_cast<EModelMaterialSlot>(Slot))
	{
		case EModelMaterialSlot::BaseColor: return Data.Albedo.Texture.Id;
		case EModelMaterialSlot::Normal: return Data.Normal.Texture.Id;
		case EModelMaterialSlot::MetallicRoughness: return Data.MetallicRoughnessTexture.Id;
		case EModelMaterialSlot::Emissive: return Data.Emissive.Texture.Id;
		case EModelMaterialSlot::Occlusion:
		default: return Data.Occlusion.Texture.Id;
	}
}

FString Number (float Value)
{
	FString text;
	reflect::AppendCanonicalNumber(text, Value);
	return text;
}
}


TEST(MaterialFromModelTest, EveryFactorAndSlotOfItsLabelsDescriptionLandsBitForBitWithEveryMaskBitSet)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	for (const EModelAlphaMode mode : { EModelAlphaMode::Opaque, EModelAlphaMode::Mask, EModelAlphaMode::Blend })
	{
		SModelMaterial body = BodyMaterial();
		body.AlphaMode = mode;
		body.bDoubleSided = mode != EModelAlphaMode::Opaque;
		const SModelMaterial materials[] = { DefaultMaterial(), body };
		const std::unique_ptr<CModelBuildContext> context = MakeSubAssetContext(BodyLabel, materials);
		AddMainTextures(*context);
		const std::optional<std::vector<uint8>> header = Build(*context);
		ASSERT_TRUE(header.has_value()) << context->Describe().CStr();
		EXPECT_TRUE(context->Diagnostics.empty()) << context->Describe().CStr();

		// It read the intermediate once and its schema; never its source, an upstream or a Remap.
		EXPECT_EQ(context->IntermediatesAsked, std::vector<FString> { FString(ModelIntermediateValue) });
		EXPECT_EQ(context->TypesAsked, std::vector<FString> { FString("frt.Material") });
		EXPECT_EQ(context->SourceReads, 0u) << "a model material never reads the model's file";
		EXPECT_TRUE(context->UpstreamsAsked.empty());
		EXPECT_TRUE(context->RemapsAsked.empty());

		const SDecoded decoded = Decode(*header, Guid(ModelGuid));
		EXPECT_EQ(decoded.Mask, graphics::MaterialAllLeavesMask) << "every leaf decided";
		const graphics::SMaterialData& data = decoded.Data;
		EXPECT_EQ(Bits(data.Albedo.Color.R), Bits(body.BaseColor[0]));
		EXPECT_EQ(Bits(data.Albedo.Color.G), Bits(body.BaseColor[1]));
		EXPECT_EQ(Bits(data.Albedo.Color.B), Bits(0.0f))
			<< "-0 cooks as +0, as every cooked float (Reflect/CookedWriter.h)";
		EXPECT_EQ(Bits(data.Albedo.Color.A), Bits(body.BaseColor[3]));
		EXPECT_EQ(Bits(data.Metallic), Bits(body.Metallic));
		EXPECT_EQ(Bits(data.Roughness), Bits(body.Roughness));
		EXPECT_EQ(Bits(data.Emissive.Color.R), Bits(body.Emissive[0]));
		EXPECT_EQ(Bits(data.Emissive.Color.G), Bits(body.Emissive[1]));
		EXPECT_EQ(Bits(data.Emissive.Color.B), Bits(body.Emissive[2]));
		EXPECT_EQ(Bits(data.Emissive.Color.A), Bits(1.0f)) << "ImportMaterial's emissive alpha";
		EXPECT_EQ(Bits(data.Emissive.Intensity), Bits(body.EmissiveIntensity));
		EXPECT_EQ(data.Alpha.Mode, static_cast<graphics::EAlphaMode>(static_cast<uint8>(mode)));
		EXPECT_EQ(Bits(data.Alpha.Cutoff), Bits(body.AlphaCutoff));
		EXPECT_EQ(data.bDoubleSided, body.bDoubleSided);
		EXPECT_EQ(Bits(data.Specular.Factor), Bits(body.SpecularFactor));
		EXPECT_EQ(Bits(data.Specular.Ior), Bits(body.Ior));
		EXPECT_EQ(Bits(data.Specular.Transmission), Bits(body.Transmission));
		EXPECT_EQ(Bits(data.Normal.Scale), Bits(1.0f)) << "the glTF import never reads it: the C++ default";
		EXPECT_EQ(Bits(data.Occlusion.Strength), Bits(1.0f)) << "the glTF import never reads it: the C++ default";
		for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
		{
			EXPECT_EQ(DecodedTexture(data, slot), TextureId(slot)) << "slot " << slot;
		}

		// The import table in first-use (descriptor) order, each texture a soft reference.
		const std::vector<SCookedImport> imports = {
			{ Guid(TextureGuids[0]), 0u },
			{ Guid(TextureGuids[3]), 0u },
			{ Guid(TextureGuids[2]), 0u },
			{ Guid(TextureGuids[1]), 0u },
			{ Guid(TextureGuids[4]), 0u },
		};
		EXPECT_EQ(decoded.Imports, imports);
		ASSERT_EQ(context->References.size(), imports.size());
		for (const auto& [id, flags] : context->References)
		{
			EXPECT_FALSE(HasAnyFlags(flags, EDepFlags::Hard)) << "a texture is a soft import";
		}

		// The Header a document stating the same value for every leaf builds into, byte for byte.
		const auto colour = [] (float R, float G, float B, float A)
		{
			return FString::Format("[{}, {}, {}, {}]", Number(R), Number(G), Number(B), Number(A));
		};
		const FString body18 = FString::Format(
			"albedo: {{ color: {}, texture: {{ $asset: {} }} }}\nmetallic: {}\nroughness: {}\n"
			"emissive: {{ color: {}, intensity: {}, texture: {{ $asset: {} }} }}\nmetallicRoughnessTexture: {{ $asset: {} }}\n"
			"normal: {{ texture: {{ $asset: {} }}, scale: 1 }}\nocclusion: {{ texture: {{ $asset: {} }}, strength: 1 }}\n"
			"alpha: {{ mode: {}, cutoff: {} }}\ndoubleSided: {}\nspecular: {{ factor: {}, ior: {}, transmission: {} }}\n",
			colour(body.BaseColor[0], body.BaseColor[1], body.BaseColor[2], body.BaseColor[3]), TextureGuids[0],
			Number(body.Metallic), Number(body.Roughness),
			colour(body.Emissive[0], body.Emissive[1], body.Emissive[2], 1.0f), Number(body.EmissiveIntensity),
			TextureGuids[3], TextureGuids[2], TextureGuids[1], TextureGuids[4],
			mode == EModelAlphaMode::Opaque ? "opaque" : mode == EModelAlphaMode::Mask ? "mask" : "blend",
			Number(body.AlphaCutoff), body.bDoubleSided ? "true" : "false", Number(body.SpecularFactor),
			Number(body.Ior), Number(body.Transmission));
		const std::unique_ptr<CModelBuildContext> document = MakeDocumentContext(body18.View());
		const std::optional<std::vector<uint8>> documentHeader = Build(*document);
		ASSERT_TRUE(documentHeader.has_value()) << document->Describe().CStr();
		EXPECT_EQ(Decode(*documentHeader, Guid(DocumentGuid)).Mask, graphics::MaterialAllLeavesMask);
		EXPECT_EQ(*header, *documentHeader)
			<< "a model material cooks exactly as a document deciding every leaf the same way";
	}
}

TEST(MaterialFromModelTest, AColourChannelKeepsItsBitsWhereItsShortestTextReadThroughADoubleWouldNot)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	// The builder writes a channel's shortest float text. Read as a double and narrowed, that text of these two floats rounds
	// twice and comes back one ulp up; SColor's reader (Reflect/CustomOps.h) reads it as a float.
	const float awkward = std::bit_cast<float>(uint32 { 0x15ae43fdu });
	const float negative = std::bit_cast<float>(uint32 { 0x95ae43fdu });
	for (const float value : { awkward, negative })
	{
		const FString text = Number(value);
		const FStringView view = text.View();
		double parsed = 0.0;
		const std::from_chars_result read = std::from_chars(view.GetData(), view.GetData() + view.Len(), parsed);
		ASSERT_EQ(read.ec, std::errc()) << text.CStr();
		EXPECT_NE(Bits(static_cast<float>(parsed)), Bits(value))
			<< "the premise: " << text.CStr() << " rounds twice through a double";
	}

	SModelMaterial body = BodyMaterial();
	body.BaseColor[0] = awkward;
	body.BaseColor[3] = negative;
	body.Emissive[1] = negative;
	body.Emissive[2] = awkward;
	const SModelMaterial materials[] = { body };
	const std::unique_ptr<CModelBuildContext> context = MakeSubAssetContext(BodyLabel, materials);
	AddMainTextures(*context);
	const std::optional<std::vector<uint8>> header = Build(*context);
	ASSERT_TRUE(header.has_value()) << context->Describe().CStr();
	EXPECT_TRUE(context->Diagnostics.empty()) << context->Describe().CStr();
	const graphics::SMaterialData data = Decode(*header, Guid(ModelGuid)).Data;
	EXPECT_EQ(Bits(data.Albedo.Color.R), 0x15ae43fdu);
	EXPECT_EQ(Bits(data.Albedo.Color.G), Bits(body.BaseColor[1]));
	EXPECT_EQ(Bits(data.Albedo.Color.A), 0x95ae43fdu);
	EXPECT_EQ(Bits(data.Emissive.Color.R), Bits(body.Emissive[0]));
	EXPECT_EQ(Bits(data.Emissive.Color.G), 0x95ae43fdu);
	EXPECT_EQ(Bits(data.Emissive.Color.B), 0x15ae43fdu);
}

TEST(MaterialFromModelTest, AMaterialTheImportSetsNothingOfStillDecidesEveryLeafAsTheCppDefaults)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const SModelMaterial materials[] = { BodyMaterial(), DefaultMaterial() };
	const std::unique_ptr<CModelBuildContext> context = MakeSubAssetContext(DefaultLabel, materials);
	AddMainTextures(*context);
	const std::optional<std::vector<uint8>> header = Build(*context);
	ASSERT_TRUE(header.has_value()) << context->Describe().CStr();
	EXPECT_TRUE(context->Diagnostics.empty()) << context->Describe().CStr();
	EXPECT_TRUE(context->PathsAsked.empty()) << "no slot holds a texture: nothing is resolved";
	const SDecoded decoded = Decode(*header, Guid(ModelGuid));
	EXPECT_EQ(decoded.Mask, graphics::MaterialAllLeavesMask)
		<< "Assimp's appended default decides every leaf too (§14.1)";
	EXPECT_TRUE(decoded.Imports.empty());

	const graphics::SMaterialData cpp;
	const graphics::SMaterialData& data = decoded.Data;
	for (const auto& [got, want] : std::initializer_list<std::pair<float, float>> {
		{ data.Albedo.Color.R, cpp.Albedo.Color.R },
		{ data.Albedo.Color.G, cpp.Albedo.Color.G },
		{ data.Albedo.Color.B, cpp.Albedo.Color.B },
		{ data.Albedo.Color.A, cpp.Albedo.Color.A },
		{ data.Metallic, cpp.Metallic },
		{ data.Roughness, cpp.Roughness },
		{ data.Emissive.Color.R, cpp.Emissive.Color.R },
		{ data.Emissive.Color.G, cpp.Emissive.Color.G },
		{ data.Emissive.Color.B, cpp.Emissive.Color.B },
		{ data.Emissive.Color.A, cpp.Emissive.Color.A },
		{ data.Emissive.Intensity, cpp.Emissive.Intensity },
		{ data.Normal.Scale, cpp.Normal.Scale },
		{ data.Occlusion.Strength, cpp.Occlusion.Strength },
		{ data.Alpha.Cutoff, cpp.Alpha.Cutoff },
		{ data.Specular.Factor, cpp.Specular.Factor },
		{ data.Specular.Ior, cpp.Specular.Ior },
		{ data.Specular.Transmission, cpp.Specular.Transmission }
	})
	{
		EXPECT_EQ(Bits(got), Bits(want));
	}
	EXPECT_EQ(data.Alpha.Mode, cpp.Alpha.Mode);
	EXPECT_EQ(data.bDoubleSided, cpp.bDoubleSided);
	for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
	{
		EXPECT_FALSE(DecodedTexture(data, slot).IsValid());
	}
}

TEST(MaterialFromModelTest, ASlotWhosePathNoRecordAnswersHasNoTextureAndNoErrorAndAnEmptySlotAsksNothing)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	SModelMaterial body = BodyMaterial();
	for (FString& path : body.SlotMountPaths)
	{
		path.Clear();
	}
	body.SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::BaseColor)] = "/Project/Моделі/Тіло/Gone.png";
	body.SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::Normal)] = "/Project/Моделі/Тіло/Unclaimed.ktx2";
	body.SlotMountPaths[static_cast<uint32>(EModelMaterialSlot::Occlusion)] = "/Project/Моделі/Тіло/Gone.png";
	const SModelMaterial materials[] = { body };
	const std::unique_ptr<CModelBuildContext> context = MakeSubAssetContext(BodyLabel, materials);
	AddMainTextures(*context);   // records at other paths
	const std::optional<std::vector<uint8>> header = Build(*context);
	ASSERT_TRUE(header.has_value()) << context->Describe().CStr();
	EXPECT_TRUE(context->Diagnostics.empty())
		<< "a texture no record answers is no error: " << context->Describe().CStr();
	const SDecoded decoded = Decode(*header, Guid(ModelGuid));
	EXPECT_EQ(decoded.Mask, graphics::MaterialAllLeavesMask);
	EXPECT_TRUE(decoded.Imports.empty());
	EXPECT_TRUE(context->References.empty());
	for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
	{
		EXPECT_FALSE(DecodedTexture(decoded.Data, slot).IsValid()) << "slot " << slot;
	}
	// Each probe is a recorded Build:Path input (so the file appearing rebuilds the material); the empty slots ask nothing.
	const std::vector<std::pair<FString, FString>> asked = {
		{ FString("/Project/Моделі/Тіло/Gone.png"), FString("variant:Srgb") },
		{ FString("/Project/Моделі/Тіло/Gone.png"), FString() },
		{ FString("/Project/Моделі/Тіло/Gone.png"), FString() },
		{ FString("/Project/Моделі/Тіло/Unclaimed.ktx2"), FString("variant:Normal") },
		{ FString("/Project/Моделі/Тіло/Unclaimed.ktx2"), FString() },
	};
	std::vector<std::pair<FString, FString>> sorted = context->PathsAsked;
	std::vector<std::pair<FString, FString>> want = asked;
	std::sort(sorted.begin(), sorted.end());
	std::sort(want.begin(), want.end());
	EXPECT_EQ(sorted, want);
}

TEST(MaterialFromModelTest, ASlotTakesTheVariantOfTheSpaceTheSceneClaimsItInElseTheMainAssetAndOcclusionTheMainAsset)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const SModelMaterial materials[] = { BodyMaterial() };
	constexpr ETextureColorSpace Spaces[] = {
		ETextureColorSpace::Srgb, ETextureColorSpace::Linear, ETextureColorSpace::Normal
	};

	// Every texture has every variant: each claimed slot takes its space's, occlusion its main asset.
	{
		const std::unique_ptr<CModelBuildContext> context = MakeSubAssetContext(BodyLabel, materials);
		AddMainTextures(*context);
		for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
		{
			for (const ETextureColorSpace space : Spaces)
			{
				context->AddTexture(TexturePaths[slot], TextureGuids[slot], TextureVariantLabel(space));
			}
		}
		const std::optional<std::vector<uint8>> header = Build(*context);
		ASSERT_TRUE(header.has_value()) << context->Describe().CStr();
		const SDecoded decoded = Decode(*header, Guid(ModelGuid));
		// The spaces are the GPU scene's claims (M8 decision 10), the labels TextureVariantLabel's.
		for (const SMaterialTextureSlot& claimed : MaterialTextureSlots)
		{
			const uint32 slot = IntermediateSlotOf(claimed.Leaf);
			EXPECT_EQ(DecodedTexture(decoded.Data, slot), TextureId(slot, TextureVariantLabel(claimed.Space)))
				<< claimed.Path.CStr();
		}
		const uint32 occlusion = static_cast<uint32>(EModelMaterialSlot::Occlusion);
		EXPECT_EQ(DecodedTexture(decoded.Data, occlusion), TextureId(occlusion)) << "occlusion is claimed in no space";
		EXPECT_EQ(std::count_if(context->PathsAsked.begin(), context->PathsAsked.end(), [] (const auto& Asked)
		{
			return Asked.first.View() == TexturePaths[static_cast<uint32>(EModelMaterialSlot::Occlusion)];
		}), 1) << "occlusion asks for its main asset only";
		EXPECT_TRUE(
			std::find(
				context->PathsAsked.begin(), context->PathsAsked.end(),
				std::pair<FString, FString>(FString(TexturePaths[occlusion]), FString())) != context->PathsAsked.end());
		ASSERT_EQ(decoded.Imports.size(), ModelMaterialSlotCount);
		EXPECT_EQ(
			decoded.Imports[0],
			(SCookedImport { Guid(TextureGuids[0]), MakeSubId(TextureVariantLabel(ETextureColorSpace::Srgb)) }))
			<< "the import keeps the variant's sub-id";
		EXPECT_TRUE(context->Diagnostics.empty()) << context->Describe().CStr();
	}

	// A texture whose only variant is another space's: the main asset (the variant asked for first).
	{
		const std::unique_ptr<CModelBuildContext> context = MakeSubAssetContext(BodyLabel, materials);
		AddMainTextures(*context);
		const uint32 normal = static_cast<uint32>(EModelMaterialSlot::Normal);
		context->AddTexture(
			TexturePaths[normal], TextureGuids[normal], TextureVariantLabel(ETextureColorSpace::Linear));
		const std::optional<std::vector<uint8>> header = Build(*context);
		ASSERT_TRUE(header.has_value()) << context->Describe().CStr();
		EXPECT_EQ(DecodedTexture(Decode(*header, Guid(ModelGuid)).Data, normal), TextureId(normal));
		const auto at = [&] (FStringView Label)
		{
			return std::find(
				context->PathsAsked.begin(), context->PathsAsked.end(),
				std::pair<FString, FString>(FString(TexturePaths[normal]), FString(Label)))
				- context->PathsAsked.begin();
		};
		EXPECT_LT(at(TextureVariantLabel(ETextureColorSpace::Normal)), at(FStringView()))
			<< "variant first, then the main asset";
		EXPECT_LT(at(FStringView()), static_cast<ptrdiff_t>(context->PathsAsked.size()));
	}
}

TEST(MaterialFromModelTest, ALabelledSlotNamesThatSubAssetOfItsFileAloneAndAnUnlabelledOneKeepsTheVariantFirstRule)
{
	// M9c decision 47 (FRMI v2): a slot whose intermediate holds a label - an embedded image, its model's own `image:<label>`
	// entry - is GetSubAssetId(Label) alone, never a path, a variant probe or the file's main asset, and writes that id: the
	// import is that sub-asset (the model's own, so a zero GUID), with the id it kept if it was renamed, even where a variant
	// or the main asset would answer; an unlabelled slot keeps the variant-first rule; a label that the model does not have is
	// no texture and no error.
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	constexpr FStringLiteral imageLabel = "image:Шкіра";
	constexpr uint32 baseColor = static_cast<uint32>(EModelMaterialSlot::BaseColor);
	constexpr uint32 normal = static_cast<uint32>(EModelMaterialSlot::Normal);
	constexpr uint32 emissive = static_cast<uint32>(EModelMaterialSlot::Emissive);
	SModelMaterial body = BodyMaterial();
	body.SlotMountPaths[baseColor] = FString(ModelPath);
	body.SlotLabels[baseColor] = FString(imageLabel);
	body.SlotMountPaths[emissive] = FString(ModelPath);
	body.SlotLabels[emissive] = "image:Немає";   // the model has none of that label
	const SModelMaterial materials[] = { body };
	const std::unique_ptr<CModelBuildContext> context = MakeSubAssetContext(BodyLabel, materials);
	AddMainTextures(*context);
	context->AddTexture(ModelPath, ModelGuid, imageLabel);
	context->Records.back().Id.SubId = MakeSubId("image:Стара");   // renamed: it kept its older label's id
	context->AddTexture(ModelPath, ModelGuid, "variant:Srgb");     // a variant probe would take this
	context->AddTexture(ModelPath, ModelGuid);                     // and the main asset this
	context->AddTexture(TexturePaths[normal], TextureGuids[normal], "variant:Normal");
	const std::optional<std::vector<uint8>> header = Build(*context);
	ASSERT_TRUE(header.has_value()) << context->Describe().CStr();
	EXPECT_TRUE(context->Diagnostics.empty()) << context->Describe().CStr();
	const SDecoded decoded = Decode(*header, Guid(ModelGuid));
	EXPECT_EQ(
		DecodedTexture(decoded.Data, baseColor), MakeAssetId64(SAssetId { Guid(ModelGuid), MakeSubId("image:Стара") }));
	EXPECT_FALSE(DecodedTexture(decoded.Data, emissive).IsValid()) << "a label the model does not have is no texture";
	EXPECT_EQ(DecodedTexture(decoded.Data, normal), TextureId(normal, "variant:Normal"))
		<< "an unlabelled slot: its space's variant";
	const auto import =
		std::find(decoded.Imports.begin(), decoded.Imports.end(), SCookedImport { SGuid {}, MakeSubId("image:Стара") });
	EXPECT_NE(import, decoded.Imports.end()) << "the model's own image entry: a zero GUID";
	// The labelled slots asked for their label alone, and for no path of the model's file.
	std::vector<FString> asked = context->LabelsAsked;
	std::sort(asked.begin(), asked.end());
	EXPECT_EQ(asked, (std::vector<FString> { FString("image:Немає"), FString(imageLabel) }));
	EXPECT_TRUE(std::none_of(
		context->PathsAsked.begin(), context->PathsAsked.end(),
		[] (const auto& Asked) { return Asked.first.View() == FStringView(ModelPath); }));
	EXPECT_NE(
		std::find(
			context->PathsAsked.begin(), context->PathsAsked.end(),
			std::pair<FString, FString>(FString(TexturePaths[normal]), FString("variant:Normal"))),
		context->PathsAsked.end());
}

TEST(MaterialFromModelTest, ADocumentWhoseBaseIsTheSubAssetOverridesItPerLeafAndKeepsEveryOtherLeafDecided)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const SModelMaterial materials[] = { BodyMaterial(), DefaultMaterial() };
	const std::unique_ptr<CModelBuildContext> sub = MakeSubAssetContext(BodyLabel, materials);
	AddMainTextures(*sub);
	const std::optional<std::vector<uint8>> base = Build(*sub);
	ASSERT_TRUE(base.has_value()) << sub->Describe().CStr();

	const std::unique_ptr<CModelBuildContext> document = MakeDocumentContext(
		FString::Format(
			"base: {{ $asset: {}, sub: \"{}\", path: {} }}\nalbedo: {{ color: [0, 1, 0, 1] }}\nroughness: 0.25\nnormal: {{ texture: ~ }}\n",
			ModelGuid, BodyLabel, ModelPath).View());
	document->Serve(SubAsset(BodyLabel), *base);
	const std::optional<std::vector<uint8>> header = Build(*document);
	ASSERT_TRUE(header.has_value()) << document->Describe().CStr();
	EXPECT_TRUE(document->Diagnostics.empty()) << document->Describe().CStr();
	ASSERT_EQ(document->UpstreamsAsked.size(), 1u);
	EXPECT_EQ(document->UpstreamsAsked[0].first, SubAsset(BodyLabel)) << "the sub-asset by its own id";
	EXPECT_EQ(document->UpstreamsAsked[0].second, FStringView("Header"));
	EXPECT_TRUE(document->IntermediatesAsked.empty()) << "a document reads its base's output, not the intermediate";

	const SDecoded decoded = Decode(*header, Guid(DocumentGuid));
	EXPECT_EQ(decoded.Mask, graphics::MaterialAllLeavesMask);
	const SModelMaterial body = BodyMaterial();
	const graphics::SMaterialData& data = decoded.Data;
	EXPECT_EQ(Bits(data.Albedo.Color.R), Bits(0.0f));
	EXPECT_EQ(Bits(data.Albedo.Color.G), Bits(1.0f)) << "the document's leaf";
	EXPECT_EQ(data.Albedo.Texture.Id, TextureId(0u)) << "the base's leaf of the same group";
	EXPECT_EQ(Bits(data.Roughness), Bits(0.25f));
	EXPECT_FALSE(data.Normal.Texture.Id.IsValid()) << "the document's null";
	EXPECT_EQ(Bits(data.Metallic), Bits(body.Metallic)) << "the base's";
	EXPECT_EQ(Bits(data.Emissive.Color.B), Bits(body.Emissive[2]));
	EXPECT_EQ(data.Emissive.Texture.Id, TextureId(3u));
	EXPECT_EQ(data.MetallicRoughnessTexture.Id, TextureId(2u));
	EXPECT_EQ(data.Occlusion.Texture.Id, TextureId(4u));
	EXPECT_EQ(data.Alpha.Mode, graphics::EAlphaMode::Mask);
	EXPECT_TRUE(data.bDoubleSided);
	EXPECT_EQ(Bits(data.Specular.Ior), Bits(body.Ior));
	const std::vector<SCookedImport> imports = {
		{ Guid(TextureGuids[0]), 0u }, { Guid(TextureGuids[3]), 0u }, { Guid(TextureGuids[2]), 0u },
		{ Guid(TextureGuids[4]), 0u },
	};
	EXPECT_EQ(decoded.Imports, imports) << "the base's surviving textures, the nulled normal map dropped";
}

TEST(MaterialFromModelTest, ABaseNamingAMeshAnImageOrAVariantIsBuild001NotAMaterialAndAsksForNothing)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	for (const FStringView label : {
		FStringView("mesh:#flat"), FStringView("mesh:Тіло"), FStringView("image:Колір"), FStringView("variant:Linear")
	})
	{
		const std::unique_ptr<CModelBuildContext> document =
			MakeDocumentContext(FString::Format("base: {{ $asset: {}, sub: \"{}\" }}\n", ModelGuid, label).View());
		EBuildResult result = EBuildResult::Ok;
		EXPECT_FALSE(Build(*document, &result).has_value());
		EXPECT_EQ(result, EBuildResult::Failed);
		ASSERT_EQ(document->Diagnostics.size(), 1u) << document->Describe().CStr();
		EXPECT_TRUE(document->Has(Build001, FString::Format("({}), not a material", label).View()))
			<< document->Describe().CStr();
		EXPECT_EQ(document->Diagnostics[0].FieldPath, FStringView("base"));
		EXPECT_EQ(document->Diagnostics[0].Subject, FStringView(DocumentPath));
		EXPECT_TRUE(document->UpstreamsAsked.empty()) << FString(label).CStr();
	}
}

TEST(MaterialFromModelTest, ABaseNamingASubAssetByItsNativeIdIsBuild001AskingForTheLabelAndAsksForNothing)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	// Asked for, an external `image:` entry (no build) would fail in the scheduler with no code and no field path, and a
	// `mesh:` entry would build the model's mesh first: the builder cannot tell a native id's kind, so it refuses every one,
	// a material's own id among them (the label is the way to name it).
	for (const uint64 id :
		{ uint64 { 0xffu }, MakeSubId(BodyLabel), MakeSubId("mesh:#flat"), MakeSubId("image:Колір") })
	{
		const std::unique_ptr<CModelBuildContext> document = MakeDocumentContext(
			FString::Format(
				"base: {{ $asset: {}, sub: ${:016x}, path: {} }}\nroughness: 0.5\n", ModelGuid, id, ModelPath).View());
		document->Serve(SubAsset(BodyLabel), {});
		EBuildResult result = EBuildResult::Ok;
		EXPECT_FALSE(Build(*document, &result).has_value());
		EXPECT_EQ(result, EBuildResult::Failed);
		ASSERT_EQ(document->Diagnostics.size(), 1u) << document->Describe().CStr();
		EXPECT_EQ(document->Diagnostics[0].Code, Build001);
		EXPECT_EQ(
			document->Diagnostics[0].Message,
			FString::Format(
				"base: names the sub-asset {}#{:016x} by its native id, which does not "
				"say it is a material: name a model's material by its label (sub: \"material:<label>\")",
				Guid(ModelGuid).ToString(), id).View())
			<< document->Describe().CStr();
		EXPECT_EQ(document->Diagnostics[0].FieldPath, FStringView("base"));
		EXPECT_EQ(document->Diagnostics[0].Subject, FStringView(DocumentPath));
		EXPECT_TRUE(document->UpstreamsAsked.empty()) << "refused before anything is asked for";
		EXPECT_TRUE(document->IntermediatesAsked.empty());
	}
}

TEST(MaterialFromModelTest, ABaseNamingALabelTheModelNoLongerHasIsBuild001AtBaseNamingTheLabelAndTheModel)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const std::pair<FString, FString> cases[] = {
		{
			FString::Format("sub: \"material:Gone\", path: {}", ModelPath),
			FString::Format(
				"base: names no sub-asset material:Gone of {} (path hint {})", Guid(ModelGuid).ToString(), ModelPath)
		},
		{
			FString("sub: \"material:Колишній\""),
			FString::Format(
				"base: names no sub-asset material:Колишній of {} (path hint none)", Guid(ModelGuid).ToString())
		},
	};
	for (const auto& [reference, message] : cases)
	{
		// The model's other material is there; the named one is not (GetUpstream: no record has it).
		const std::unique_ptr<CModelBuildContext> document = MakeDocumentContext(
			FString::Format("base: {{ $asset: {}, {} }}\nroughness: 0.5\n", ModelGuid, reference).View());
		document->Serve(SubAsset(BodyLabel), {});
		EBuildResult result = EBuildResult::Ok;
		EXPECT_FALSE(Build(*document, &result).has_value());
		EXPECT_EQ(result, EBuildResult::Failed);
		ASSERT_EQ(document->Diagnostics.size(), 1u) << document->Describe().CStr();
		EXPECT_EQ(document->Diagnostics[0].Code, Build001);
		EXPECT_EQ(document->Diagnostics[0].Message, message.View()) << document->Describe().CStr();
		EXPECT_EQ(document->Diagnostics[0].FieldPath, FStringView("base"));
		EXPECT_EQ(document->UpstreamsAsked.size(), 1u);
	}
}

TEST(MaterialFromModelTest, TheBaseNeverFollowsRemapSoADocumentThatIsItsModelsRemapTargetBuildsWithoutACycle)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	// The model's meta remaps material:Тіло to the document; the document's base is that very sub-asset.
	const std::pair<FString, SAssetId> remap { FString(BodyLabel), SAssetId { Guid(DocumentGuid), 0u } };
	const SModelMaterial materials[] = { BodyMaterial() };
	const std::unique_ptr<CModelBuildContext> sub = MakeSubAssetContext(BodyLabel, materials);
	sub->Remaps.push_back(remap);
	AddMainTextures(*sub);
	const std::optional<std::vector<uint8>> base = Build(*sub);
	ASSERT_TRUE(base.has_value()) << sub->Describe().CStr();
	EXPECT_TRUE(sub->RemapsAsked.empty())
		<< "the imported material is built from the intermediate, whatever the meta remaps";
	EXPECT_TRUE(sub->UpstreamsAsked.empty());

	const std::unique_ptr<CModelBuildContext> document = MakeDocumentContext(
		FString::Format("base: {{ $asset: {}, sub: \"{}\", path: {} }}\nmetallic: 1\n", ModelGuid, BodyLabel, ModelPath)
			.View());
	document->Remaps.push_back(remap);
	document->Serve(SubAsset(BodyLabel), *base);
	document->Serve(SAssetId { Guid(DocumentGuid), 0u }, *base);   // were it followed, the document would ask for itself
	const std::optional<std::vector<uint8>> header = Build(*document);
	ASSERT_TRUE(header.has_value()) << document->Describe().CStr();
	EXPECT_TRUE(document->RemapsAsked.empty()) << "base: never asks for a Remap";
	ASSERT_EQ(document->UpstreamsAsked.size(), 1u);
	EXPECT_EQ(document->UpstreamsAsked[0].first, SubAsset(BodyLabel))
		<< "the imported material, not the document itself: no cycle";
	EXPECT_EQ(Bits(Decode(*header, Guid(DocumentGuid)).Data.Metallic), Bits(1.0f));
}

TEST(MaterialFromModelTest, AnIntermediateNotCurrentGivesNeedInputsAndOneTheServiceCannotHandOverAddsNoSecondBuild001)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const SModelMaterial materials[] = { BodyMaterial(), DefaultMaterial() };
	{
		const std::unique_ptr<CModelBuildContext> context = MakeSubAssetContext(BodyLabel, materials);
		context->IntermediateResult = EInputResult::NotReady;
		EBuildResult result = EBuildResult::Ok;
		EXPECT_FALSE(Build(*context, &result).has_value());
		EXPECT_EQ(result, EBuildResult::NeedInputs);
		EXPECT_TRUE(context->Diagnostics.empty()) << context->Describe().CStr();
		EXPECT_EQ(context->IntermediatesAsked.size(), 1u);
		EXPECT_TRUE(context->PathsAsked.empty());
		EXPECT_TRUE(context->References.empty());
	}
	// The build service's answers (P9's GetIntermediate): Missing with its BUILD001 (no Translate step) or without a report
	// (the Translate step wrote no such value); Failed with its BUILD001 (built in memory only) or without (its DDC record
	// gone, repaired and run again). The builder adds one error of its own, the consequence, with no code.
	struct SCase
	{
		EInputResult Answer;
		bool bServiceReports;
		FStringLiteral Message;
	};
	constexpr FStringLiteral MissingMessage =
		"a model material is built from its model's intermediate, and this record has none: its "
		"importer has no Translate step (the build service's BUILD001 names it), or that step wrote no 'Intermediate' value";
	constexpr FStringLiteral FailedMessage =
		"a model material is built from its model's intermediate, which this build cannot read: "
		"its Translate step was built in memory only (the build service's BUILD001 names it) or its output is gone from the DDC";
	const SCase cases[] = {
		{ EInputResult::Missing, true, MissingMessage }, { EInputResult::Missing, false, MissingMessage },
		{ EInputResult::Failed, true, FailedMessage }, { EInputResult::Failed, false, FailedMessage },
	};
	for (const SCase& item : cases)
	{
		const std::unique_ptr<CModelBuildContext> context = MakeSubAssetContext(BodyLabel, materials);
		context->IntermediateResult = item.Answer;
		context->bIntermediateReports = item.bServiceReports;
		EBuildResult result = EBuildResult::Ok;
		EXPECT_FALSE(Build(*context, &result).has_value());
		EXPECT_EQ(result, EBuildResult::Failed);
		ASSERT_EQ(context->Diagnostics.size(), item.bServiceReports ? 2u : 1u) << context->Describe().CStr();
		EXPECT_EQ(
			std::count_if(
				context->Diagnostics.begin(), context->Diagnostics.end(),
				[] (const SDiagnostic& Diagnostic) { return Diagnostic.Code == Build001; }),
			item.bServiceReports ? 1 : 0)
			<< "one cause, one BUILD001: " << context->Describe().CStr();
		const SDiagnostic& own = context->Diagnostics.back();
		EXPECT_EQ(own.Code, 0u);
		EXPECT_EQ(own.Severity, ESeverity::Error);
		EXPECT_EQ(own.Message, FStringView(item.Message)) << context->Describe().CStr();
		EXPECT_EQ(own.Subject, context->Path.View());
		EXPECT_TRUE(context->PathsAsked.empty());
	}
}

TEST(MaterialFromModelTest, AnIntermediateThatDoesNotReadOrDescribesNoMaterialOrTwoOfTheLabelIsOneBuild001)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const SModelMaterial materials[] = { BodyMaterial(), DefaultMaterial() };
	{
		const std::unique_ptr<CModelBuildContext> context = MakeSubAssetContext(BodyLabel, materials);
		context->Intermediate = { 'F', 'R', 'M', 'I', 9u };
		EBuildResult result = EBuildResult::Ok;
		EXPECT_FALSE(Build(*context, &result).has_value());
		EXPECT_EQ(result, EBuildResult::Failed);
		ASSERT_EQ(context->Diagnostics.size(), 1u) << context->Describe().CStr();
		EXPECT_TRUE(context->Has(Build001, "its model's intermediate does not read: ")) << context->Describe().CStr();
	}
	{
		const std::unique_ptr<CModelBuildContext> context = MakeSubAssetContext("material:Other", materials);
		EBuildResult result = EBuildResult::Ok;
		EXPECT_FALSE(Build(*context, &result).has_value());
		EXPECT_EQ(result, EBuildResult::Failed);
		ASSERT_EQ(context->Diagnostics.size(), 1u) << context->Describe().CStr();
		EXPECT_TRUE(context->Has(
			Build001,
			FString::Format(
				"describes no material of this sub-asset's label (sub-id {:016x}; it describes {}, {})",
				MakeSubId("material:Other"), BodyLabel, DefaultLabel).View()))
			<< context->Describe().CStr();
		EXPECT_TRUE(context->PathsAsked.empty());
	}
	{
		const SModelMaterial twice[] = { BodyMaterial(), BodyMaterial() };
		const std::unique_ptr<CModelBuildContext> context = MakeSubAssetContext(BodyLabel, twice);
		EBuildResult result = EBuildResult::Ok;
		EXPECT_FALSE(Build(*context, &result).has_value());
		EXPECT_EQ(result, EBuildResult::Failed);
		EXPECT_TRUE(context->Has(Build001, FString::Format("describes 2 materials labelled {}", BodyLabel).View()))
			<< context->Describe().CStr();
	}
}
