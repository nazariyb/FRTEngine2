// The Material builder (Assets/Pipeline/Builders/MaterialBuilder.h; AssetManager-Design §7.3, §7.11, §11.3, §14.1; M7
// decisions 12, 13, 49 and the orchestrator's null-group decision; piece B7), driven directly through a fake build context
// (Core-Test/Assets/Types/DataTypesTestTypes.h: its GetUpstream serves a base's output). Invariants:
// - a material document builds into one Header chunk that is §11.3's container byte for byte (magic, versions, the
//   frt.Material TypeVersion and XXH3 id, the cook SchemaHash's first 8 bytes, no layout, no bulk, the texture imports)
//   whose payload is the present mask, then frt.Material's cooked stream;
// - the stream read back (reflect::ReadCookedTree) is the document's effective tree for every leaf combination tried
//   (none, each leaf, each group, all, all but one, and a fixed sample of others; values and present nulls), and the mask
//   is ComputeMaterialPresentMask of a document without `base:`: a null texture key and a null group set their bits;
// - `base:` (decision 13): the base's output (GetUpstream(base, "Header")) layers under the document, pruned to the leaves
//   its mask decides, and the output mask is the union; a null group in the document drops the base's values for that
//   group (C++ defaults, decided through a chain too); the base's surviving texture imports merge into the output's table,
//   its self-import naming the base; a base not built yet gives NeedInputs once and nothing else; BUILD001 for a base that
//   names nothing (its id and path hint said), one whose output is no frt.Material or not this build's, a model's
//   `material:` sub-asset (not even asked for), and one whose output the build service cannot hand over (one error, worded
//   as the consequence of the service's); DATA009 for a `base:` that is no asset reference; TYPE001 for a record or
//   document of another type;
// - the builder is facet None (one output for every target), buckets its values under "Material", carries its
//   BuilderVersions.inl row's GUID and is a Core builder of the registry in dev builds; its key golden: the KeyBlob part the
//   builder decides (its name, its row's version, the build system's, no settings, alike for Win64-D3D12 and
//   Win64-Headless) byte for byte, and the inputs a build records (the frt.Material Schema input, the base's Header, no
//   file or path for a `.frt` document).
// The builder is dev-only (Release registers none): every case that builds skips in Release; the two that read its info
// and its row run everywhere, as DataAssetBuilderTest's does. Its CBuildService cases (base chains, restarts, a base
// edit's rebuild) and its legacy input wait for piece L7's routing and conversion.
#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <map>
#include <vector>

#include "TestCommon.h"
#include "Assets/Types/DataTypesTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/BuildSystem.h"
#include "Assets/KeyWriter.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/DataAssetBuilder.h"
#include "Assets/Pipeline/Builders/MaterialBuilder.h"
#include "Assets/Types/CookedContainer.h"
#include "BuildConfig.h"
#include "Graphics/Render/MaterialData.h"
#include "Hash/StableHash.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::datatypes;


namespace
{
#if !FRT_WITH_DEV_TOOLS
#define FRT_SKIP_WITHOUT_DEV_TOOLS() GTEST_SKIP() << "the Material builder is dev-only: Release builds no asset"
#else
#define FRT_SKIP_WITHOUT_DEV_TOOLS() (void)0
#endif

constexpr uint32 Build001 = DiagnosticCode("BUILD001");

constexpr const char* MaterialGuid = "3f2e1d0c9b8a4766a5b4c3d2e1f00a1b";
constexpr const char* BaseGuid = "4a3b2c1d0e9f4877b6c5d4e3f2011b2c";
constexpr const char* RootGuid = "5b4c3d2e1f0a4988c7d6e5f40312c3d4";
constexpr const char* TextureGuids[] = {
	"60f1e2d3c4b54a99d8e7f60514233e4f", "71a2b3c4d5e64baae9f80716253440a1", "82b3c4d5e6f74cbbfa091827364551b2",
	"93c4d5e6f7084dcc0b1a29384756620c", "a4d5e6f708194edd1c2b3a495867731d",
};
constexpr FStringLiteral MaterialPath = "/Project/Materials/Rock.frt";
// The KeyBlob part the Material builder decides (TheKeyGolden...), as hex in KeyWriter's encoding (fields sorted by name):
// 4 fields; BuildSystem = the build system's GUID; Builder = "Material"; Settings = an empty record; Version = the Material
// row's GUID 12ab7aa4934743f5a2d6008fb9fd1867.
constexpr FStringLiteral MaterialKeyGolden =
	"04"
	"020b4275696c6453797374656d" "ce6d5c7337ad4744bc819ba8f40ed235"
	"01074275696c646572" "084d6174657269616c"
	"030853657474696e6773" "00"
	"020756657273696f6e" "12ab7aa4934743f5a2d6008fb9fd1867";
constexpr FStringLiteral BasePath = "/Project/Materials/Base.frt";

reflect::TypeId MaterialType ()
{
	return reflect::CTypeRegistry::Get().Find("frt.Material").Type;
}

FString Document (FStringView Body)
{
	return FString::Format("$type: frt.Material\n$version: 4\n{}", Body);
}

// A build context for a material document at Path whose asset is Guid.
CFakeBuildContext MakeContext (const FString& Text, FStringView Path = MaterialPath, const char* Guid = MaterialGuid)
{
	return CFakeBuildContext(Text.View(), Path, MakeGuid(Guid), MaterialType());
}

// A built Header read back: its mask, its imports (a zero GUID given the asset's own) and its stream as a tree.
struct SReadBack
{
	SCookedDataView View;
	uint64 Mask = 0u;
	std::vector<SAssetId> Imports;
	reflect::CDataTree Tree;
};

SReadBack ReadBack (const std::vector<uint8>& Header, const SGuid& Self)
{
	SReadBack out;
	EXPECT_TRUE(ReadCookedDataChunk(Header, out.View));
	EXPECT_GE(out.View.Payload.size(), 8u);
	if (out.View.Payload.size() < 8u)
	{
		return out;
	}
	out.Mask = ReadCookedLe(out.View.Payload, 0u, 8u);
	for (uint32 i = 0u; i < out.View.ImportCount; ++i)
	{
		const SCookedImport import = out.View.GetImport(i);
		out.Imports.push_back(SAssetId { import.Guid.IsValid() ? import.Guid : Self, import.SubId });
	}
	const std::span<const uint8> stream = out.View.Payload.subspan(8u);
	EXPECT_EQ(reflect::ReadCookedTree(MaterialType(), stream, out.Imports, out.Tree), stream.size());
	return out;
}

// Typed references as ReadCookedTree writes them: the GUID (and a sub-asset's native id), no path hint.
class CTextureText final : public reflect::IReferenceText
{
public:
	CTextureText ()
	{
		for (const char* guid : TextureGuids)
		{
			Add(SAssetId { MakeGuid(guid), 0u });
		}
		for (const char* guid : { MaterialGuid, BaseGuid, RootGuid })
		{
			Add(SAssetId { MakeGuid(guid), 0u });
		}
	}
	bool AssetToText (SAssetId64 Id, SArchiveRef& Out) const override
	{
		const auto found = Ids.find(Id.Value);
		if (found == Ids.end())
		{
			return false;
		}
		Out = SArchiveRef {};
		Out.Id = found->second;
		return true;
	}
	bool RowToText (const SRowKey&, SArchiveRef&) const override { return false; }

private:
	void Add (const SAssetId& Id) { Ids.emplace(MakeAssetId64(Id).Value, Id); }
	std::map<uint64, SAssetId> Ids;
};

// The effective value of a material document's body (its own layer over the C++ defaults: ReadEffective), as the full tree
// ReadCookedTree gives of a cooked stream.
reflect::CDataTree EffectiveTree (FStringView Body)
{
	const reflect::CDataTree document = ParseText(Document(Body).View());
	const reflect::HDataNode layers[] = { document.GetRoot() };
	graphics::SMaterialData data;
	EXPECT_TRUE(reflect::ReadEffective(MaterialType(), layers, &data));
	const CTextureText references;
	reflect::SWalkOptions options;
	options.References = &references;
	reflect::CDataTree tree;
	EXPECT_TRUE(reflect::WriteDefaultValueTree(MaterialType(), &data, tree, options));
	return tree;
}

FString TreeText (const reflect::CDataTree& Tree)
{
	FString text;
	SDiagnostic error;
	if (Tree.IsEmpty() || !reflect::EmitCanonical(Tree, reflect::SEmitPolicy {}, text, &error))
	{
		return FString("<no tree>");
	}
	return text;
}

// A leaf's present value in a document (decision 2's order), and the key it is written under in its group or the root.
struct SLeafValue
{
	FStringView Key;
	FString Value;
};

std::vector<SLeafValue> LeafValues ()
{
	return {
		{ "color", FString("[0.5, 0.25, 0.125, 1]") },
		{ "texture", FString::Format("{{ $asset: {}, path: /Project/T/A.png }}", TextureGuids[0]) },
		{ "metallic", FString("0.75") },
		{ "roughness", FString("0.25") },
		{ "color", FString("[1, 0.5, 0, 1]") },
		{ "intensity", FString("4") },
		{ "texture", FString::Format("{{ $asset: {} }}", TextureGuids[1]) },
		{ "metallicRoughnessTexture", FString::Format("{{ $asset: {} }}", TextureGuids[2]) },
		{ "texture", FString::Format("{{ $asset: {} }}", TextureGuids[3]) },
		{ "scale", FString("2") },
		{ "texture", FString::Format("{{ $asset: {} }}", TextureGuids[4]) },
		{ "strength", FString("0.5") },
		{ "mode", FString("blend") },
		{ "cutoff", FString("0.125") },
		{ "doubleSided", FString("true") },
		{ "factor", FString("0.5") },
		{ "ior", FString("1.25") },
		{ "transmission", FString("0.5") },
	};
}

// The body of a document holding exactly the leaves of Mask: each its value, or null (bNull).
FString BodyOf (uint64 Mask, bool bNull)
{
	const std::vector<SLeafValue> values = LeafValues();
	FString body;
	FStringView openGroup;
	FString groupText;
	const auto closeGroup = [&]
	{
		if (!openGroup.IsEmpty())
		{
			body.AppendFormat("{}: {{ {} }}\n", openGroup, groupText);
			openGroup = {};
			groupText.Clear();
		}
	};
	for (uint32 leaf = 0u; leaf < graphics::MaterialLeafCount; ++leaf)
	{
		if ((Mask & (uint64 { 1u } << leaf)) == 0u)
		{
			continue;
		}
		const FStringView path = graphics::MaterialLeafPaths[leaf];
		const uint32 dot = path.Find('.');
		const FString value = bNull ? FString("~") : values[leaf].Value;
		if (dot == FStringView::NotFound)
		{
			closeGroup();
			body.AppendFormat("{}: {}\n", path, value);
			continue;
		}
		if (openGroup != path.Left(dot))
		{
			closeGroup();
			openGroup = path.Left(dot);
		}
		groupText.AppendFormat("{}{}: {}", groupText.IsEmpty() ? "" : ", ", path.RightChop(dot + 1u), value);
	}
	closeGroup();
	return body;
}

bool HasMessage (const CFakeBuildContext& Context, uint32 Code, FStringView Part)
{
	return std::any_of(Context.Diagnostics.begin(), Context.Diagnostics.end(), [&] (const SDiagnostic& Diagnostic)
	{
		return Diagnostic.Code == Code && Diagnostic.Message.Contains(Part);
	});
}

// A base's Header, built from its body.
std::vector<uint8> BuildBase (FStringView Body, const char* Guid = BaseGuid, FStringView Path = BasePath)
{
	CFakeBuildContext context = MakeContext(Document(Body), Path, Guid);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetMaterialBuilder(), context);
	EXPECT_TRUE(header.has_value()) << context.Describe().CStr();
	return header.value_or(std::vector<uint8> {});
}

void ServeBase (CFakeBuildContext& Context, const char* Guid, std::vector<uint8> Header, EInputResult Result = EInputResult::Ok)
{
	Context.Upstreams.push_back(CFakeBuildContext::SUpstream { SAssetId { MakeGuid(Guid), 0u }, FString("Header"), std::move(Header), Result });
}

FString BaseLine (const char* Guid, FStringView Path = BasePath)
{
	return FString::Format("base: {{ $asset: {}, path: {} }}\n", Guid, Path);
}

void AppendFloat (std::vector<uint8>& Out, float Value)
{
	uint32 bits = 0u;
	std::memcpy(&bits, &Value, sizeof(bits));
	AppendCookedLe(Out, bits, 4u);
}
}


TEST(MaterialBuilderTest, TheHeaderIsTheCookedContainerAndThePayloadIsTheMaskThenTheStreamInGoldenBytes)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const FString text = Document(FString::Format(
		"albedo: {{ color: [0.5, 0.25, 1, 1], texture: {{ $asset: {}, path: /Project/T/Rock.png }} }}\nroughness: 0.5\nalpha: {{ mode: mask }}\n",
		TextureGuids[0]).View());
	CFakeBuildContext context = MakeContext(text);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetMaterialBuilder(), context);
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
	EXPECT_TRUE(context.Diagnostics.empty()) << context.Describe().CStr();
	EXPECT_EQ(context.SourceReads, 1u);

	const reflect::STypeInfo& info = *reflect::CTypeRegistry::Get().Get(MaterialType());
	std::vector<uint8> expected = { 'F', 'R', 'T', 'C', 1, 0, static_cast<uint8>(graphics::MaterialTypeVersion), 0, 0, 0, 0, 0, 1, 0, 0, 0 };
	AppendCookedLe(expected, hash::Xxh3_64(FStringView("frt.Material")), 8u);
	AppendCookedLe(expected, ReadCookedLe(std::span<const uint8>(info.Schema.SchemaHashCook.Bytes), 0u, 8u), 8u);
	AppendCookedLe(expected, 0u, 8u);     // LayoutHash
	AppendCookedLe(expected, 0u, 4u);     // BulkCount
	AppendCookedLe(expected, 80u, 4u);    // PayloadOffset: 52 + one 24-byte import, rounded up to 16
	AppendCookedLe(expected, 98u, 4u);    // PayloadSize: the mask and a 90-byte stream
	const SGuid texture = MakeGuid(TextureGuids[0]);
	expected.insert(expected.end(), std::begin(texture.Bytes), std::end(texture.Bytes));
	AppendCookedLe(expected, 0u, 8u);     // its SubId
	expected.resize(80u, 0u);
	// The mask: albedo.color (0), albedo.texture (1), roughness (3), alpha.mode (12).
	AppendCookedLe(expected, 0x100Bu, 8u);
	// The stream, decision 2's order: the document's values, the C++ defaults elsewhere, textures as import indices.
	for (const float channel : { 0.5f, 0.25f, 1.f, 1.f })
	{
		AppendFloat(expected, channel);
	}
	AppendCookedLe(expected, 0u, 4u);              // albedo.texture: import 0
	AppendFloat(expected, 0.f);                    // metallic
	AppendFloat(expected, 0.5f);                   // roughness
	for (const float channel : { 0.f, 0.f, 0.f, 1.f })
	{
		AppendFloat(expected, channel);            // emissive.color: black
	}
	AppendFloat(expected, 0.f);                    // emissive.intensity
	AppendCookedLe(expected, 0xFFFFFFFFu, 4u);     // emissive.texture: null
	AppendCookedLe(expected, 0xFFFFFFFFu, 4u);     // metallicRoughnessTexture
	AppendCookedLe(expected, 0xFFFFFFFFu, 4u);     // normal.texture
	AppendFloat(expected, 1.f);                    // normal.scale
	AppendCookedLe(expected, 0xFFFFFFFFu, 4u);     // occlusion.texture
	AppendFloat(expected, 1.f);                    // occlusion.strength
	AppendCookedLe(expected, 1u, 1u);              // alpha.mode: mask
	AppendFloat(expected, 0.5f);                   // alpha.cutoff
	AppendCookedLe(expected, 0u, 1u);              // doubleSided
	for (const float value : { 1.f, 1.5f, 0.f })
	{
		AppendFloat(expected, value);              // specular: factor, ior, transmission
	}
	EXPECT_EQ(*header, expected);

	ASSERT_EQ(context.References.size(), 1u) << "each import is an AddReference";
	EXPECT_EQ(context.References[0].first, (SAssetId { texture, 0u }));
	EXPECT_FALSE(HasAnyFlags(context.References[0].second, EDepFlags::Hard)) << "material textures are soft imports";
	ASSERT_EQ(context.TypesAsked.size(), 1u);
	EXPECT_EQ(context.TypesAsked[0], FStringView("frt.Material")) << "a recorded Schema input: the key follows the type's DefaultsHash";
	EXPECT_TRUE(context.UpstreamsAsked.empty()) << "no base: nothing upstream";
}

TEST(MaterialBuilderTest, TheStreamReadsBackAsTheDocumentsEffectiveTreeForEveryLeafCombinationTriedAndTheMaskIsItsKeys)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	std::vector<uint64> masks = { 0u, graphics::MaterialAllLeavesMask };
	for (uint32 leaf = 0u; leaf < graphics::MaterialLeafCount; ++leaf)
	{
		masks.push_back(uint64 { 1u } << leaf);
		masks.push_back(graphics::MaterialAllLeavesMask & ~(uint64 { 1u } << leaf));
	}
	for (const uint64 group : { 0x3ull, 0x70ull, 0x300ull, 0xC00ull, 0x3000ull, 0x38000ull })
	{
		masks.push_back(group);   // albedo, emissive, normal, occlusion, alpha, specular: each group whole
	}
	uint64 state = 0x9E3779B97F4A7C15ull;
	for (uint32 i = 0u; i < 48u; ++i)
	{
		state = state * 6364136223846793005ull + 1442695040888963407ull;   // a fixed sample of the other combinations
		masks.push_back((state >> 20u) & graphics::MaterialAllLeavesMask);
	}
	uint32 builds = 0u;
	for (const bool bNull : { false, true })
	{
		for (const uint64 mask : masks)
		{
			if (bNull && mask != graphics::MaterialAllLeavesMask && std::popcount(mask) > 1)
			{
				continue;   // present nulls: each leaf alone and all of them
			}
			const FString body = BodyOf(mask, bNull);
			SCOPED_TRACE(body.CStr());
			CFakeBuildContext context = MakeContext(Document(body.View()));
			const std::optional<std::vector<uint8>> header = BuildHeader(GetMaterialBuilder(), context);
			ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
			++builds;
			const SReadBack read = ReadBack(*header, MakeGuid(MaterialGuid));
			EXPECT_EQ(read.Mask, mask) << "each present key's bit, a null one's included";
			EXPECT_EQ(read.Mask, graphics::ComputeMaterialPresentMask(ParseText(Document(body.View()).View()).GetRoot()));
			const reflect::CDataTree expected = EffectiveTree(body.View());
			EXPECT_TRUE(reflect::IsSameContent(read.Tree, expected)) << "read back:\n" << TreeText(read.Tree).CStr() << "effective:\n"
				<< TreeText(expected).CStr();
		}
	}
	EXPECT_GT(builds, 100u);
}

TEST(MaterialBuilderTest, ANullTextureKeySetsItsBitAndOverridesAndANullGroupDecidesItsLeavesAsTheCppDefaults)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	CFakeBuildContext context = MakeContext(Document("metallicRoughnessTexture: ~\nalbedo: ~\nnormal: {}\n"));
	const std::optional<std::vector<uint8>> header = BuildHeader(GetMaterialBuilder(), context);
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
	const SReadBack read = ReadBack(*header, MakeGuid(MaterialGuid));
	EXPECT_EQ(read.Mask, graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::MetallicRoughnessTexture)
		| graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::AlbedoColor) | graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::AlbedoTexture))
		<< "a null texture and a null group are present keys; an empty group map decides nothing";
	EXPECT_TRUE(read.Tree.GetRoot().FindChild("metallicRoughnessTexture").IsNull());
	EXPECT_TRUE(reflect::IsSameContent(read.Tree, EffectiveTree(""))) << "every value is the C++ default's";
	EXPECT_EQ(read.View.ImportCount, 0u);
}

TEST(MaterialBuilderTest, ABaseLayersUnderTheDocumentPrunedToItsMaskAndTheOutputMaskIsTheUnion)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const std::vector<uint8> base = BuildBase("albedo: { color: [1, 0, 0, 1] }\nroughness: 0.25\nemissive: { intensity: 2 }\n");
	ASSERT_FALSE(base.empty());
	const uint64 baseMask = ReadBack(base, MakeGuid(BaseGuid)).Mask;
	EXPECT_EQ(baseMask, 0x29u) << "albedo.color, roughness, emissive.intensity";

	CFakeBuildContext context = MakeContext(Document((BaseLine(BaseGuid) + "roughness: 0.75\nmetallic: 1\n").View()));
	ServeBase(context, BaseGuid, base);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetMaterialBuilder(), context);
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
	EXPECT_TRUE(context.Diagnostics.empty()) << context.Describe().CStr();
	ASSERT_EQ(context.UpstreamsAsked.size(), 1u);
	EXPECT_EQ(context.UpstreamsAsked[0].first, (SAssetId { MakeGuid(BaseGuid), 0u }));
	EXPECT_EQ(context.UpstreamsAsked[0].second, FStringView("Header"));

	const SReadBack read = ReadBack(*header, MakeGuid(MaterialGuid));
	EXPECT_EQ(read.Mask, baseMask | 0xCu) << "the base's leaves and the document's own: metallic, roughness";
	const reflect::CDataTree expected = EffectiveTree("albedo: { color: [1, 0, 0, 1] }\nmetallic: 1\nroughness: 0.75\nemissive: { intensity: 2 }\n");
	EXPECT_TRUE(reflect::IsSameContent(read.Tree, expected)) << "read back:\n" << TreeText(read.Tree).CStr();
}

TEST(MaterialBuilderTest, ANullGroupInTheDocumentDropsTheBasesValuesForThatGroupAndAChainKeepsItDecided)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const FString textured = FString::Format("albedo: {{ color: [1, 0, 0, 1], texture: {{ $asset: {} }} }}\nroughness: 0.25\n", TextureGuids[0]);
	const std::vector<uint8> a = BuildBase(textured.View(), RootGuid, "/Project/Materials/A.frt");
	ASSERT_FALSE(a.empty());

	// B: base A, `albedo: ~`: the group's leaves decided, as the C++ defaults; A's texture not imported.
	CFakeBuildContext b = MakeContext(Document((BaseLine(RootGuid, "/Project/Materials/A.frt") + "albedo: ~\n").View()), BasePath, BaseGuid);
	ServeBase(b, RootGuid, a);
	const std::optional<std::vector<uint8>> bHeader = BuildHeader(GetMaterialBuilder(), b);
	ASSERT_TRUE(bHeader.has_value()) << b.Describe().CStr();
	const SReadBack bRead = ReadBack(*bHeader, MakeGuid(BaseGuid));
	EXPECT_EQ(bRead.Mask, 0xBu) << "albedo.color, albedo.texture (A's and the null group's), roughness (A's)";
	EXPECT_TRUE(reflect::IsSameContent(bRead.Tree, EffectiveTree("roughness: 0.25\n"))) << TreeText(bRead.Tree).CStr();
	EXPECT_EQ(bRead.View.ImportCount, 0u) << "the dropped texture is no import";
	EXPECT_TRUE(b.References.empty());

	// C: base B alone: B's decided C++ defaults stay decided (the façade overlays them on a caller's default).
	CFakeBuildContext c = MakeContext(Document(BaseLine(BaseGuid).View()));
	ServeBase(c, BaseGuid, *bHeader);
	const std::optional<std::vector<uint8>> cHeader = BuildHeader(GetMaterialBuilder(), c);
	ASSERT_TRUE(cHeader.has_value()) << c.Describe().CStr();
	const SReadBack cRead = ReadBack(*cHeader, MakeGuid(MaterialGuid));
	EXPECT_EQ(cRead.Mask, 0xBu);
	EXPECT_TRUE(reflect::IsSameContent(cRead.Tree, bRead.Tree));

	// The control: a group the document overrides per leaf keeps the base's other leaves (A's texture, imported).
	CFakeBuildContext d = MakeContext(Document((BaseLine(RootGuid, "/Project/Materials/A.frt") + "albedo: { color: [0, 1, 0, 1] }\n").View()));
	ServeBase(d, RootGuid, a);
	const std::optional<std::vector<uint8>> dHeader = BuildHeader(GetMaterialBuilder(), d);
	ASSERT_TRUE(dHeader.has_value()) << d.Describe().CStr();
	const SReadBack dRead = ReadBack(*dHeader, MakeGuid(MaterialGuid));
	EXPECT_EQ(dRead.Mask, 0xBu);
	EXPECT_TRUE(reflect::IsSameContent(dRead.Tree, EffectiveTree(FString::Format(
		"albedo: {{ color: [0, 1, 0, 1], texture: {{ $asset: {} }} }}\nroughness: 0.25\n", TextureGuids[0]).View()))) << TreeText(dRead.Tree).CStr();
}

TEST(MaterialBuilderTest, ABasesSurvivingTexturesMergeIntoTheImportTableAndItsSelfImportNamesTheBase)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	// The base imports a texture and itself (a zero GUID in its table).
	const std::vector<uint8> base = BuildBase(FString::Format("albedo: {{ texture: {{ $asset: {} }} }}\nnormal: {{ texture: {{ $asset: {} }} }}\n",
		TextureGuids[0], BaseGuid).View());
	ASSERT_FALSE(base.empty());
	SCookedDataView baseView;
	ASSERT_TRUE(ReadCookedDataChunk(base, baseView));
	ASSERT_EQ(baseView.ImportCount, 2u);
	EXPECT_EQ(baseView.GetImport(1u), (SCookedImport { SGuid {}, 0u })) << "the base names itself with a zero GUID";

	CFakeBuildContext context = MakeContext(Document((BaseLine(BaseGuid) + FString::Format("emissive: {{ texture: {{ $asset: {} }} }}\n",
		TextureGuids[1])).View()));
	ServeBase(context, BaseGuid, base);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetMaterialBuilder(), context);
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
	SCookedDataView view;
	ASSERT_TRUE(ReadCookedDataChunk(*header, view));
	// First use in descriptor order: albedo.texture (the base's), emissive.texture (its own), normal.texture (the base).
	ASSERT_EQ(view.ImportCount, 3u);
	EXPECT_EQ(view.GetImport(0u), (SCookedImport { MakeGuid(TextureGuids[0]), 0u }));
	EXPECT_EQ(view.GetImport(1u), (SCookedImport { MakeGuid(TextureGuids[1]), 0u }));
	EXPECT_EQ(view.GetImport(2u), (SCookedImport { MakeGuid(BaseGuid), 0u })) << "under this material the base is no zero GUID";
	ASSERT_EQ(context.References.size(), 3u);
	EXPECT_EQ(context.References[2].first, (SAssetId { MakeGuid(BaseGuid), 0u }));
}

TEST(MaterialBuilderTest, ABaseNotBuiltYetGivesNeedInputsOnceAndNothingElse)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	CFakeBuildContext context = MakeContext(Document((BaseLine(BaseGuid) + "roughness: 0.75\n").View()));
	ServeBase(context, BaseGuid, {}, EInputResult::NotReady);
	EBuildResult result = EBuildResult::Ok;
	SBuildOutputs outputs;
	result = GetMaterialBuilder().Build(context, SResolvedSettings {}, outputs);
	EXPECT_EQ(result, EBuildResult::NeedInputs);
	EXPECT_TRUE(outputs.Values.empty());
	EXPECT_TRUE(context.Diagnostics.empty()) << context.Describe().CStr();
	EXPECT_EQ(context.UpstreamsAsked.size(), 1u);
	EXPECT_TRUE(context.References.empty());
}

TEST(MaterialBuilderTest, ABaseNamingNothingFailsWithBuild001NamingItsIdAndPathHint)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	CFakeBuildContext context = MakeContext(Document(BaseLine(BaseGuid, "/Project/Materials/Gone.frt").View()));
	EBuildResult result = EBuildResult::Ok;
	EXPECT_FALSE(BuildHeader(GetMaterialBuilder(), context, {}, &result).has_value());
	EXPECT_EQ(result, EBuildResult::Failed);
	EXPECT_TRUE(HasMessage(context, Build001, "base: names nothing")) << context.Describe().CStr();
	EXPECT_TRUE(HasMessage(context, Build001, FStringView(BaseGuid)));
	EXPECT_TRUE(HasMessage(context, Build001, "/Project/Materials/Gone.frt"));
	ASSERT_FALSE(context.Diagnostics.empty());
	EXPECT_EQ(context.Diagnostics[0].FieldPath, FStringView("base"));
	EXPECT_EQ(context.Diagnostics[0].Subject, FStringView(MaterialPath));
}

// GetUpstream's Failed: the build service could not hand the base's output over (it reported a base built in memory only
// itself, or found the base's DDC record gone and reported nothing). The builder adds one BUILD001 at `base`, naming the
// base and worded as that failure's consequence, and writes nothing.
TEST(MaterialBuilderTest, ABaseWhoseOutputCannotBeHandedOverFailsWithOneBuild001NamingTheBaseAndWhy)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	CFakeBuildContext context = MakeContext(Document((BaseLine(BaseGuid) + "roughness: 0.75\n").View()));
	ServeBase(context, BaseGuid, {}, EInputResult::Failed);
	EBuildResult result = EBuildResult::Ok;
	EXPECT_FALSE(BuildHeader(GetMaterialBuilder(), context, {}, &result).has_value());
	EXPECT_EQ(result, EBuildResult::Failed);
	ASSERT_EQ(context.Diagnostics.size(), 1u) << context.Describe().CStr();
	EXPECT_TRUE(HasMessage(context, Build001, FStringView(BaseGuid))) << context.Describe().CStr();
	EXPECT_TRUE(HasMessage(context, Build001, BasePath));
	EXPECT_TRUE(HasMessage(context, Build001, "built in memory only (the build service's error names it) or gone from the DDC"));
	EXPECT_EQ(context.Diagnostics[0].FieldPath, FStringView("base"));
	EXPECT_EQ(context.UpstreamsAsked.size(), 1u);
	EXPECT_TRUE(context.References.empty());
}

TEST(MaterialBuilderTest, ABaseWhoseOutputIsNoMaterialOrNotThisBuildsFailsWithBuild001)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	FRT_TEST_MEMORY_POOL();
	STypes types;
	CFakeBuildContext simple("$type: H6Test.Simple\nValue: 3\n", BasePath, MakeGuid(BaseGuid), types.Simple);
	const std::optional<std::vector<uint8>> dataAsset = BuildHeader(GetDataAssetBuilder(), simple);
	ASSERT_TRUE(dataAsset.has_value()) << simple.Describe().CStr();

	const std::vector<uint8> material = BuildBase("roughness: 0.5\n");
	std::vector<uint8> otherSchema = material;
	otherSchema[24] ^= 0x01u;   // the SchemaHash
	const std::vector<uint8> garbage = { 1, 2, 3 };
	const std::pair<std::vector<uint8>, FStringView> cases[] = {
		{ *dataAsset, "base: names a H6Test.Simple, not a material" },
		{ otherSchema, "is not this build's frt.Material" },
		{ garbage, "is no cooked Header" },
	};
	for (const auto& [bytes, message] : cases)
	{
		CFakeBuildContext context = MakeContext(Document(BaseLine(BaseGuid).View()));
		ServeBase(context, BaseGuid, bytes);
		EBuildResult result = EBuildResult::Ok;
		EXPECT_FALSE(BuildHeader(GetMaterialBuilder(), context, {}, &result).has_value());
		EXPECT_EQ(result, EBuildResult::Failed);
		EXPECT_TRUE(HasMessage(context, Build001, message)) << context.Describe().CStr();
	}
}

TEST(MaterialBuilderTest, ABaseNamingAModelsMaterialSubAssetFailsWithTheM9aMessageWithoutAskingForIt)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const std::pair<FStringView, FStringView> cases[] = {
		{ "material:Body", "material sub-assets of models are built from M9a" },
		{ "$00000000000000ff", "material sub-assets of models are built from M9a" },
		{ "mesh:Body", "not a material" },
	};
	for (const auto& [sub, message] : cases)
	{
		CFakeBuildContext context = MakeContext(Document(FString::Format("base: {{ $asset: {}, sub: {} }}\n", BaseGuid, sub).View()));
		EBuildResult result = EBuildResult::Ok;
		EXPECT_FALSE(BuildHeader(GetMaterialBuilder(), context, {}, &result).has_value());
		EXPECT_EQ(result, EBuildResult::Failed);
		EXPECT_TRUE(HasMessage(context, Build001, message)) << context.Describe().CStr();
		EXPECT_TRUE(context.UpstreamsAsked.empty()) << "nothing builds it until M9a";
	}
}

TEST(MaterialBuilderTest, ABaseThatIsNoAssetReferenceIsData009AndADocumentOfAnotherTypeIsType001)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const FString cases[] = {
		FString("base: 5\n"),
		FString("base: /Project/Materials/Base.frt\n"),
		FString::Format("base: {{ $asset: {}, row: Heavy }}\n", BaseGuid),
		FString("base: { path: /Project/Materials/Base.frt }\n"),
	};
	for (const FString& body : cases)
	{
		CFakeBuildContext context = MakeContext(Document(body.View()));
		EBuildResult result = EBuildResult::Ok;
		EXPECT_FALSE(BuildHeader(GetMaterialBuilder(), context, {}, &result).has_value()) << body.CStr();
		EXPECT_EQ(result, EBuildResult::Failed);
		EXPECT_TRUE(context.HasCode(Data009)) << context.Describe().CStr();
		EXPECT_TRUE(context.UpstreamsAsked.empty());
	}
	{
		CFakeBuildContext context = MakeContext(Document("base: ~\nroughness: 0.5\n"));
		EXPECT_TRUE(BuildHeader(GetMaterialBuilder(), context).has_value()) << "a null base is none: " << context.Describe().CStr();
		EXPECT_TRUE(context.UpstreamsAsked.empty());
	}
	{
		CFakeBuildContext context = MakeContext(FString("$type: frt.DataTable\n"));
		EXPECT_FALSE(BuildHeader(GetMaterialBuilder(), context).has_value());
		EXPECT_TRUE(context.HasCode(Type001)) << context.Describe().CStr();
	}
	{
		FRT_TEST_MEMORY_POOL();
		STypes types;
		CFakeBuildContext context("$type: H6Test.Simple\n", MaterialPath, MakeGuid(MaterialGuid), types.Simple);
		EXPECT_FALSE(BuildHeader(GetMaterialBuilder(), context).has_value());
		EXPECT_TRUE(context.HasCode(Type001)) << "a record of another type: " << context.Describe().CStr();
	}
}

TEST(MaterialBuilderTest, TheBuilderIsFacetNoneAndBucketsItsValuesUnderMaterial)
{
	const SAssetBuilderInfo& info = GetMaterialBuilder().GetInfo();
	EXPECT_EQ(FStringView(info.Name), FStringView(MaterialBuilderName));
	EXPECT_EQ(FStringView(info.Name), FStringView("Material"));
	EXPECT_EQ(FStringView(info.Bucket), FStringView("Material"));
	EXPECT_EQ(info.Facet, ETargetFacet::None) << "one output for Win64-D3D12 and Win64-Headless alike";
	EXPECT_EQ(info.Cache, ECachePolicy::Store);
	EXPECT_TRUE(info.bDeterministic);
	EXPECT_FALSE(info.bNeedsRhi);
}

TEST(MaterialBuilderTest, TheBuilderCarriesItsRowsVersionAndIsACoreBuilder)
{
	const SAssetBuilderInfo& info = GetMaterialBuilder().GetInfo();
	const SBuilderInfo* const row = FindBuilder(MaterialBuilderName);
	ASSERT_NE(row, nullptr) << "Assets/BuilderVersions.inl has a Material row";
	EXPECT_EQ(info.Version, row->Version);
	EXPECT_TRUE(info.Version.IsValid());
	for (const SBuilderInfo& other : GetBuilders())
	{
		EXPECT_TRUE(FStringView(other.Name) == FStringView(row->Name) || other.Version != row->Version) << "a fresh GUID: " << other.Name.CStr();
	}
#if FRT_WITH_DEV_TOOLS
	const std::optional<SRegisteredBuilder> registered = CBuilderRegistry::Get().Find(MaterialBuilderName);
	ASSERT_TRUE(registered.has_value());
	EXPECT_EQ(registered->Builder, &GetMaterialBuilder());
	EXPECT_EQ(registered->Origin, EBuilderOrigin::Core);
#endif
}

TEST(MaterialBuilderTest, TheKeyGoldenIsTheRowsVersionNoSettingsForEveryTargetAndTheInputsABuildRecords)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	// What the build service's KeyBlob takes from the builder (BuildService.cpp MakeKeyBlob: the Core builder's header, then
	// its settings), for both targets of facet None: a material has no settings.
	const IAssetBuilder& builder = GetMaterialBuilder();
	const auto blobFor = [&] (const STargetView& Target)
	{
		CKeyWriter key;
		key.WriteStr("Builder", builder.GetInfo().Name);
		key.WriteGuid("Version", builder.GetInfo().Version);
		key.WriteGuid("BuildSystem", BuildSystemVersion);
		key.BeginRecord("Settings");
		builder.WriteKeySettings(SResolvedSettings {}, Target, key);
		key.EndRecord();
		return key.Finish().value_or(std::vector<uint8> {});
	};
	const std::vector<uint8> d3d12 = blobFor(STargetView { "D3D12", "Win64-D3D12" });
	const std::vector<uint8> headless = blobFor(STargetView { "None", "Win64-Headless" });
	EXPECT_EQ(d3d12, headless) << "facet None: one key for every target";
	FString hex;
	for (const uint8 byte : d3d12)
	{
		hex.AppendFormat("{:02x}", byte);
	}
	// The golden: changes with the row's GUID (C7d gives it another), the build system's version or the key encoding.
	EXPECT_EQ(hex, FStringView(MaterialKeyGolden)) << hex.CStr();

	// The inputs a build records besides its source: the type's schema and the base's output, nothing else for a document.
	const std::vector<uint8> base = BuildBase("roughness: 0.5\n");
	CFakeBuildContext context = MakeContext(Document(BaseLine(BaseGuid).View()));
	ServeBase(context, BaseGuid, base);
	ASSERT_TRUE(BuildHeader(builder, context).has_value()) << context.Describe().CStr();
	EXPECT_EQ(context.SourceReads, 1u);
	EXPECT_EQ(context.TypesAsked, std::vector<FString> { FString("frt.Material") });
	ASSERT_EQ(context.UpstreamsAsked.size(), 1u);
	EXPECT_EQ(context.UpstreamsAsked[0].first, (SAssetId { MakeGuid(BaseGuid), 0u }));
	EXPECT_TRUE(context.FilesAsked.empty());
	EXPECT_TRUE(context.PathsAsked.empty()) << "a .frt material's references are GUIDs: no Build:Path input";
}
