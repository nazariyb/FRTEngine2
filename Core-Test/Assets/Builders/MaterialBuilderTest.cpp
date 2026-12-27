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
//   its self-import naming the base; a base not built yet gives NeedInputs once and nothing else; a model's `material:`
//   sub-asset named by its label is asked for by its own id and layers as any base (M9a decisions 16, 17); BUILD001 for a
//   base that names nothing (its id and path hint said), one whose output is no frt.Material or not this build's, a
//   sub-asset of another kind or one named by its native id (neither asked for), and one whose output the build service
//   cannot hand over (one error, worded as the consequence of the service's); DATA009 for a `base:` that is no asset reference; TYPE001 for a record or
//   document of another type;
// - the builder is facet None (one output for every target), buckets its values under "Material", carries its
//   BuilderVersions.inl row's GUID and is a Core builder of the registry in dev builds; its key golden: the KeyBlob part the
//   builder decides (its name, its row's version, the build system's, no settings, alike for Win64-D3D12 and
//   Win64-Headless) byte for byte, and the inputs a build records (the frt.Material Schema input, the base's Header, no
//   file or path for a `.frt` document);
// - no legacy input (M7 decision 15, piece C7d): a Material.Legacy `.frtmat.yml`'s bytes (BASE's Sponza_mat3) handed to
//   the builder are no frt.Material document, so the build fails asking ResolvePath for none of its texture paths.
// Through the real build service over a scratch project (after piece L7: Document routes a frt.Material document to the
// builder, gathering declares `base:`), with a DDC of its own and the builder's runs counted per step:
// - a cold C -> B -> A restarts each dependent exactly once and builds A once; C's mask is the union of the chain's; a warm
//   start over the same BuildState and DDC runs no builder at all: every step of the chain is a main-thread state hit, an
//   Upstream input judged current from its upstream's entry (M9a decision 12), as C still is after an unrelated file's edit
//   (the key case below);
// - an edit of A rebuilds B and C, and the catalog lists A, B and C to a loader that asked for them, never an unrelated
//   material, which stays a BuildState hit;
// - a cycle of bases fails with the scheduler's cycle error naming the chain, and nothing waits; a base naming nothing is
//   BUILD001 naming its id and hint, recorded with the absent asset as an input, and builds once that asset is added; a base
//   naming a texture builds the texture (M8 piece K8b) and is BUILD001 as the builder refuses its output, a cooked texture
//   header with bulk chunks, as no material's (M8 decision 47); a base naming a model's `material:` sub-asset builds
//   from the model's intermediate (a test importer's Translate step through P9's seam, until K9b's Model.Gltf one): the
//   sub-asset's step translates the model once and C layers its material, an edit of the model's source rebuilds both,
//   and the start after is a main-thread state hit for C, the sub-asset and the Translate step;
// - a Material.Legacy `.frtmat.yml` record is a frt.Material asset that is never built (decision 15, piece C7d): its
//   importer names no build, so HasBuild is false, Ensure fails naming the importer and the builder never runs, nothing is
//   recorded for it, and its migrated `.frt` twin builds;
// - the key: the recorded frt.Material Schema input carries the type's cook schema, DefaultsHash and layout, the KeyBlob
//   the row's GUID and the Upstream input the base's output hash, so each changes the DDC Key; an unrelated file does not;
//   one key for Win64-D3D12 and Win64-Headless.
// The builder is dev-only (Release registers none): every case that builds skips in Release; the two that read its info
// and its row run everywhere, as DataAssetBuilderTest's does.
#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Types/DataTypesTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/BuildState.h"
#include "Assets/BuildSystem.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/KeyWriter.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/DataAssetBuilder.h"
#include "Assets/Pipeline/Builders/MaterialBuilder.h"
#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/CookedContainer.h"
#include "BuildConfig.h"
#include "Graphics/Render/MaterialData.h"
#include "Hash/Compression.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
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
// row's GUID e130069249c949bb929c91290b85bab8.
constexpr FStringLiteral MaterialKeyGolden =
	"04"
	"020b4275696c6453797374656d" "ce6d5c7337ad4744bc819ba8f40ed235"
	"01074275696c646572" "084d6174657269616c"
	"030853657474696e6773" "00"
	"020756657273696f6e" "e130069249c949bb929c91290b85bab8";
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

	virtual bool AssetToText (SAssetId64 Id, SArchiveRef& Out) const override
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

	virtual bool RowToText (const SRowKey&, SArchiveRef&) const override { return false; }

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
	return std::any_of(
		Context.Diagnostics.begin(), Context.Diagnostics.end(),
		[&] (const SDiagnostic& Diagnostic) { return Diagnostic.Code == Code && Diagnostic.Message.Contains(Part); });
}

// A base's Header, built from its body.
std::vector<uint8> BuildBase (FStringView Body, const char* Guid = BaseGuid, FStringView Path = BasePath)
{
	CFakeBuildContext context = MakeContext(Document(Body), Path, Guid);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetMaterialBuilder(), context);
	EXPECT_TRUE(header.has_value()) << context.Describe().CStr();
	return header.value_or(std::vector<uint8> {});
}

void ServeBase (
	CFakeBuildContext& Context,
	const char* Guid,
	std::vector<uint8> Header,
	EInputResult Result = EInputResult::Ok)
{
	Context.Upstreams.push_back(
		CFakeBuildContext::SUpstream { SAssetId { MakeGuid(Guid), 0u }, FString("Header"), std::move(Header), Result });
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
	const FString text = Document(
		FString::Format(
			"albedo: {{ color: [0.5, 0.25, 1, 1], texture: {{ $asset: {}, path: /Project/T/Rock.png }} }}\nroughness: 0.5\nalpha: {{ mode: mask }}\n",
			TextureGuids[0]).View());
	CFakeBuildContext context = MakeContext(text);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetMaterialBuilder(), context);
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
	EXPECT_TRUE(context.Diagnostics.empty()) << context.Describe().CStr();
	EXPECT_EQ(context.SourceReads, 1u);

	const reflect::STypeInfo& info = *reflect::CTypeRegistry::Get().Get(MaterialType());
	std::vector<uint8> expected = {
		'F', 'R', 'T', 'C', 1, 0, static_cast<uint8>(graphics::MaterialTypeVersion), 0, 0, 0, 0, 0, 1, 0, 0, 0
	};
	AppendCookedLe(expected, hash::Xxh3_64(FStringView("frt.Material")), 8u);
	AppendCookedLe(expected, ReadCookedLe(std::span<const uint8>(info.Schema.SchemaHashCook.Bytes), 0u, 8u), 8u);
	AppendCookedLe(expected, 0u, 8u);    // LayoutHash
	AppendCookedLe(expected, 0u, 4u);    // BulkCount
	AppendCookedLe(expected, 80u, 4u);   // PayloadOffset: 52 + one 24-byte import, rounded up to 16
	AppendCookedLe(expected, 98u, 4u);   // PayloadSize: the mask and a 90-byte stream
	const SGuid texture = MakeGuid(TextureGuids[0]);
	expected.insert(expected.end(), std::begin(texture.Bytes), std::end(texture.Bytes));
	AppendCookedLe(expected, 0u, 8u);   // its SubId
	expected.resize(80u, 0u);
	// The mask: albedo.color (0), albedo.texture (1), roughness (3), alpha.mode (12).
	AppendCookedLe(expected, 0x100Bu, 8u);
	// The stream, decision 2's order: the document's values, the C++ defaults elsewhere, textures as import indices.
	for (const float channel : { 0.5f, 0.25f, 1.f, 1.f })
	{
		AppendFloat(expected, channel);
	}
	AppendCookedLe(expected, 0u, 4u);   // albedo.texture: import 0
	AppendFloat(expected, 0.f);         // metallic
	AppendFloat(expected, 0.5f);        // roughness
	for (const float channel : { 0.f, 0.f, 0.f, 1.f })
	{
		AppendFloat(expected, channel);   // emissive.color: black
	}
	AppendFloat(expected, 0.f);                  // emissive.intensity
	AppendCookedLe(expected, 0xFFFFFFFFu, 4u);   // emissive.texture: null
	AppendCookedLe(expected, 0xFFFFFFFFu, 4u);   // metallicRoughnessTexture
	AppendCookedLe(expected, 0xFFFFFFFFu, 4u);   // normal.texture
	AppendFloat(expected, 1.f);                  // normal.scale
	AppendCookedLe(expected, 0xFFFFFFFFu, 4u);   // occlusion.texture
	AppendFloat(expected, 1.f);                  // occlusion.strength
	AppendCookedLe(expected, 1u, 1u);            // alpha.mode: mask
	AppendFloat(expected, 0.5f);                 // alpha.cutoff
	AppendCookedLe(expected, 0u, 1u);            // doubleSided
	for (const float value : { 1.f, 1.5f, 0.f })
	{
		AppendFloat(expected, value);   // specular: factor, ior, transmission
	}
	EXPECT_EQ(*header, expected);

	ASSERT_EQ(context.References.size(), 1u) << "each import is an AddReference";
	EXPECT_EQ(context.References[0].first, (SAssetId { texture, 0u }));
	EXPECT_FALSE(HasAnyFlags(context.References[0].second, EDepFlags::Hard)) << "material textures are soft imports";
	ASSERT_EQ(context.TypesAsked.size(), 1u);
	EXPECT_EQ(context.TypesAsked[0], FStringView("frt.Material"))
		<< "a recorded Schema input: the key follows the type's DefaultsHash";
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
			EXPECT_EQ(
				read.Mask, graphics::ComputeMaterialPresentMask(ParseText(Document(body.View()).View()).GetRoot()));
			const reflect::CDataTree expected = EffectiveTree(body.View());
			EXPECT_TRUE(reflect::IsSameContent(read.Tree, expected)) << "read back:\n"
				<< TreeText(read.Tree).CStr() << "effective:\n"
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
	EXPECT_EQ(
		read.Mask,
		graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::MetallicRoughnessTexture)
			| graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::AlbedoColor)
			| graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::AlbedoTexture))
		<< "a null texture and a null group are present keys; an empty group map decides nothing";
	EXPECT_TRUE(read.Tree.GetRoot().FindChild("metallicRoughnessTexture").IsNull());
	EXPECT_TRUE(reflect::IsSameContent(read.Tree, EffectiveTree(""))) << "every value is the C++ default's";
	EXPECT_EQ(read.View.ImportCount, 0u);
}

TEST(MaterialBuilderTest, ABaseLayersUnderTheDocumentPrunedToItsMaskAndTheOutputMaskIsTheUnion)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const std::vector<uint8> base =
		BuildBase("albedo: { color: [1, 0, 0, 1] }\nroughness: 0.25\nemissive: { intensity: 2 }\n");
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
	const reflect::CDataTree expected =
		EffectiveTree("albedo: { color: [1, 0, 0, 1] }\nmetallic: 1\nroughness: 0.75\nemissive: { intensity: 2 }\n");
	EXPECT_TRUE(reflect::IsSameContent(read.Tree, expected)) << "read back:\n" << TreeText(read.Tree).CStr();
}

TEST(MaterialBuilderTest, ANullGroupInTheDocumentDropsTheBasesValuesForThatGroupAndAChainKeepsItDecided)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	const FString textured = FString::Format(
		"albedo: {{ color: [1, 0, 0, 1], texture: {{ $asset: {} }} }}\nroughness: 0.25\n", TextureGuids[0]);
	const std::vector<uint8> a = BuildBase(textured.View(), RootGuid, "/Project/Materials/A.frt");
	ASSERT_FALSE(a.empty());

	// B: base A, `albedo: ~`: the group's leaves decided, as the C++ defaults; A's texture not imported.
	CFakeBuildContext b = MakeContext(
		Document((BaseLine(RootGuid, "/Project/Materials/A.frt") + "albedo: ~\n").View()), BasePath, BaseGuid);
	ServeBase(b, RootGuid, a);
	const std::optional<std::vector<uint8>> bHeader = BuildHeader(GetMaterialBuilder(), b);
	ASSERT_TRUE(bHeader.has_value()) << b.Describe().CStr();
	const SReadBack bRead = ReadBack(*bHeader, MakeGuid(BaseGuid));
	EXPECT_EQ(bRead.Mask, 0xBu) << "albedo.color, albedo.texture (A's and the null group's), roughness (A's)";
	EXPECT_TRUE(reflect::IsSameContent(bRead.Tree, EffectiveTree("roughness: 0.25\n"))) << TreeText(bRead.Tree).CStr();
	EXPECT_EQ(bRead.View.ImportCount, 0u) << "the dropped texture is no import";
	EXPECT_TRUE(b.References.empty());

	// C: base B alone: B's decided C++ defaults stay decided (a document's fields overlay them).
	CFakeBuildContext c = MakeContext(Document(BaseLine(BaseGuid).View()));
	ServeBase(c, BaseGuid, *bHeader);
	const std::optional<std::vector<uint8>> cHeader = BuildHeader(GetMaterialBuilder(), c);
	ASSERT_TRUE(cHeader.has_value()) << c.Describe().CStr();
	const SReadBack cRead = ReadBack(*cHeader, MakeGuid(MaterialGuid));
	EXPECT_EQ(cRead.Mask, 0xBu);
	EXPECT_TRUE(reflect::IsSameContent(cRead.Tree, bRead.Tree));

	// The control: a group the document overrides per leaf keeps the base's other leaves (A's texture, imported).
	CFakeBuildContext d = MakeContext(
		Document((BaseLine(RootGuid, "/Project/Materials/A.frt") + "albedo: { color: [0, 1, 0, 1] }\n").View()));
	ServeBase(d, RootGuid, a);
	const std::optional<std::vector<uint8>> dHeader = BuildHeader(GetMaterialBuilder(), d);
	ASSERT_TRUE(dHeader.has_value()) << d.Describe().CStr();
	const SReadBack dRead = ReadBack(*dHeader, MakeGuid(MaterialGuid));
	EXPECT_EQ(dRead.Mask, 0xBu);
	EXPECT_TRUE(reflect::IsSameContent(
		dRead.Tree,
		EffectiveTree(
			FString::Format(
				"albedo: {{ color: [0, 1, 0, 1], texture: {{ $asset: {} }} }}\nroughness: 0.25\n", TextureGuids[0])
				.View())))
		<< TreeText(dRead.Tree).CStr();
}

TEST(MaterialBuilderTest, ABasesSurvivingTexturesMergeIntoTheImportTableAndItsSelfImportNamesTheBase)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	// The base imports a texture and itself (a zero GUID in its table).
	const std::vector<uint8> base = BuildBase(FString::Format(
		"albedo: {{ texture: {{ $asset: {} }} }}\nnormal: {{ texture: {{ $asset: {} }} }}\n",
		TextureGuids[0], BaseGuid).View());
	ASSERT_FALSE(base.empty());
	SCookedDataView baseView;
	ASSERT_TRUE(ReadCookedDataChunk(base, baseView));
	ASSERT_EQ(baseView.ImportCount, 2u);
	EXPECT_EQ(baseView.GetImport(1u), (SCookedImport { SGuid {}, 0u })) << "the base names itself with a zero GUID";

	CFakeBuildContext context = MakeContext(Document(
		(BaseLine(BaseGuid) + FString::Format("emissive: {{ texture: {{ $asset: {} }} }}\n", TextureGuids[1])).View()));
	ServeBase(context, BaseGuid, base);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetMaterialBuilder(), context);
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
	SCookedDataView view;
	ASSERT_TRUE(ReadCookedDataChunk(*header, view));
	// First use in descriptor order: albedo.texture (the base's), emissive.texture (its own), normal.texture (the base).
	ASSERT_EQ(view.ImportCount, 3u);
	EXPECT_EQ(view.GetImport(0u), (SCookedImport { MakeGuid(TextureGuids[0]), 0u }));
	EXPECT_EQ(view.GetImport(1u), (SCookedImport { MakeGuid(TextureGuids[1]), 0u }));
	EXPECT_EQ(view.GetImport(2u), (SCookedImport { MakeGuid(BaseGuid), 0u }))
		<< "under this material the base is no zero GUID";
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
	EXPECT_TRUE(HasMessage(
		context, Build001, "built in memory only (the build service's error names it) or gone from the DDC"));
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

// M9a decisions 16, 17 (piece B9): a base naming a model's `material:` sub-asset by its label is asked for by the
// sub-asset's own id, its Header layered under the document as any base's (here a document's Header stands in for the
// sub-asset's, which MaterialFromModelTest builds from an intermediate and MaterialBuildServiceTest through the build
// service). A sub-asset of another kind, or one named by its native id (whose kind the builder cannot tell), is BUILD001
// at `base`, asking for nothing.
TEST(
	MaterialBuilderTest,
	ABaseNamingAModelsMaterialSubAssetReadsItsHeaderAndAnotherKindOrANativeIdFailsWithoutAskingForIt)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	{
		CFakeBuildContext context = MakeContext(
			Document(FString::Format("base: {{ $asset: {}, sub: material:Body }}\nmetallic: 1\n", BaseGuid).View()));
		const SAssetId sub { MakeGuid(BaseGuid), MakeSubId("material:Body") };
		context.Upstreams.push_back(
			CFakeBuildContext::SUpstream { sub, FString("Header"), BuildBase("roughness: 0.25\n") });
		const std::optional<std::vector<uint8>> header = BuildHeader(GetMaterialBuilder(), context);
		ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
		ASSERT_EQ(context.UpstreamsAsked.size(), 1u);
		EXPECT_EQ(context.UpstreamsAsked[0].first, sub) << "by the sub-asset's own id";
		EXPECT_EQ(context.UpstreamsAsked[0].second, FStringView("Header"));
		const SReadBack read = ReadBack(*header, MakeGuid(MaterialGuid));
		EXPECT_EQ(
			read.Mask,
			graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::Metallic)
				| graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::Roughness));
		EXPECT_EQ(read.Tree.Find("roughness").AsDouble(), std::optional<double>(0.25)) << "the base's";
		EXPECT_EQ(read.Tree.Find("metallic").AsDouble(), std::optional<double>(1.0)) << "the document's own";
	}
	const std::pair<FStringView, FStringView> refused[] = {
		{ "$00000000000000ff", "by its native id, which does not say it is a material" },
		{ "mesh:Body", "not a material" },
	};
	for (const auto& [sub, message] : refused)
	{
		CFakeBuildContext context =
			MakeContext(Document(FString::Format("base: {{ $asset: {}, sub: {} }}\n", BaseGuid, sub).View()));
		EBuildResult result = EBuildResult::Ok;
		EXPECT_FALSE(BuildHeader(GetMaterialBuilder(), context, {}, &result).has_value());
		EXPECT_EQ(result, EBuildResult::Failed);
		EXPECT_TRUE(HasMessage(context, Build001, message)) << context.Describe().CStr();
		ASSERT_FALSE(context.Diagnostics.empty());
		EXPECT_EQ(context.Diagnostics[0].FieldPath, FStringView("base"));
		EXPECT_TRUE(context.UpstreamsAsked.empty()) << "refused before anything is asked for";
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
		EXPECT_TRUE(BuildHeader(GetMaterialBuilder(), context).has_value())
			<< "a null base is none: " << context.Describe().CStr();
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
		EXPECT_TRUE(FStringView(other.Name) == FStringView(row->Name) || other.Version != row->Version)
			<< "a fresh GUID: " << other.Name.CStr();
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
	// What the build service's KeyBlob takes from the builder (BuildServicePlan.cpp MakeKeyBlob: the Core builder's header,
	// then its settings), for both targets of facet None: a material has no settings.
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


// ---------------- A legacy material, driven directly: no legacy input ----------------


namespace
{
// BASE's (0b338aa) bytes of a committed legacy material at its mount path: Sponza_mat3 (v3, three textures, the empty
// ones present nulls, every leaf written).
constexpr FStringLiteral SponzaMat3Path = "/Project/Models/Sponza/Sponza_mat3.frtmat.yml";
constexpr const char* SponzaMat3Guid = "276e19ddc6dc4e10bed94a8909b243b6";
constexpr FStringLiteral SponzaMat3Bytes =
	"version: 3\n"
	"name: Sponza_mat3\n"
	"shaders:\n"
	"  vertex: VertexShader\n"
	"  pixel: PixelShader\n"
	"albedo:\n"
	"  color: {r: 0.588, g: 0.588, b: 0.588, a: 1}\n"
	"  texture: 8750083169368950601.jpg\n"
	"metallic: 1\n"
	"roughness: 1\n"
	"emissive:\n"
	"  color: {r: 0, g: 0, b: 0, a: 1}\n"
	"  intensity: 0\n"
	"  texture: \"\"\n"
	"metallicRoughnessTexture: 16885566240357350108.jpg\n"
	"normal:\n"
	"  texture: 13982482287905699490.jpg\n"
	"  scale: 1\n"
	"occlusion:\n"
	"  texture: \"\"\n"
	"  strength: 1\n"
	"alpha:\n"
	"  mode: opaque\n"
	"  cutoff: 0.5\n"
	"doubleSided: false\n"
	"specular:\n"
	"  factor: 1\n"
	"  ior: 1.5\n"
	"  transmission: 0\n"
	"depth:\n"
	"  enable: true\n"
	"  write: true\n"
	"  func: less\n"
	"cull: none\n"
	"blend:\n"
	"  enable: false\n";


// The textures Sponza_mat3 names, with their committed GUIDs (their metas at BASE).
struct SLegacyTexture
{
	FStringLiteral Relative;   // below the project's content directory
	FStringLiteral MountPath;
	const char* Guid;
};


constexpr SLegacyTexture SponzaTextures[] = {
	{
		"Models/Sponza/8750083169368950601.jpg", "/Project/Models/Sponza/8750083169368950601.jpg",
		"fdd77f721b614f5db7440f2e03de9ef6"
	},
	{
		"Models/Sponza/16885566240357350108.jpg", "/Project/Models/Sponza/16885566240357350108.jpg",
		"3700d2cae60d48deb910806ae28b320f"
	},
	{
		"Models/Sponza/13982482287905699490.jpg", "/Project/Models/Sponza/13982482287905699490.jpg",
		"fae272afa5f548188abfb85d9e446475"
	},
};

// Sponza_mat3's migrated twin: the canonical `.frt` `migrate documents` writes for it (its v4 tree, emitted).
constexpr FStringLiteral SponzaMat3TwinPath = "/Project/Models/Sponza/Sponza_mat3 twin.frt";
constexpr FStringLiteral SponzaMat3Twin =
	"$type: frt.Material\n"
	"$version: 4\n"
	"albedo:\n"
	"  color: [ 0.588, 0.588, 0.588, 1 ]\n"
	"  texture: { $asset: fdd77f721b614f5db7440f2e03de9ef6, path: /Project/Models/Sponza/8750083169368950601.jpg }\n"
	"metallic: 1\n"
	"roughness: 1\n"
	"emissive:\n"
	"  color: [ 0, 0, 0, 1 ]\n"
	"  intensity: 0\n"
	"  texture: null\n"
	"metallicRoughnessTexture: { $asset: 3700d2cae60d48deb910806ae28b320f, path: /Project/Models/Sponza/16885566240357350108.jpg }\n"
	"normal:\n"
	"  texture: { $asset: fae272afa5f548188abfb85d9e446475, path: /Project/Models/Sponza/13982482287905699490.jpg }\n"
	"  scale: 1\n"
	"occlusion:\n"
	"  texture: null\n"
	"  strength: 1\n"
	"alpha:\n"
	"  mode: opaque\n"
	"  cutoff: 0.5\n"
	"doubleSided: false\n"
	"specular:\n"
	"  factor: 1\n"
	"  ior: 1.5\n"
	"  transmission: 0\n";
}


// M7 decision 15 (piece C7d): the builder has no legacy input. A `.frtmat.yml`'s bytes handed to it (the build service never
// does: Material.Legacy names no build) are no frt.Material document - no `$type` - so the build fails with TYPE001 and
// asks ResolvePath for none of the legacy texture paths, which the deleted legacy input resolved (a Build:Path input each).
TEST(MaterialBuilderTest, ALegacyMaterialsBytesAreNoDocumentToTheBuilderWhichAsksForNoTexturePath)
{
	FRT_SKIP_WITHOUT_DEV_TOOLS();
	CFakeBuildContext context(SponzaMat3Bytes, SponzaMat3Path, MakeGuid(SponzaMat3Guid), MaterialType());
	for (const SLegacyTexture& texture : SponzaTextures)
	{
		context.Paths.emplace_back(FString(texture.MountPath), SAssetId { MakeGuid(texture.Guid), 0u });
	}
	EBuildResult result = EBuildResult::Ok;
	EXPECT_FALSE(BuildHeader(GetMaterialBuilder(), context, {}, &result).has_value());
	EXPECT_EQ(result, EBuildResult::Failed);
	ASSERT_EQ(context.Diagnostics.size(), 1u) << context.Describe().CStr();
	EXPECT_EQ(context.Diagnostics[0].Code, Type001) << context.Describe().CStr();
	EXPECT_EQ(context.Diagnostics[0].Severity, ESeverity::Error);
	EXPECT_TRUE(context.PathsAsked.empty()) << "no legacy texture path resolved";
	EXPECT_TRUE(context.References.empty());
}


// ---------------- Through the build service, over a scratch project ----------------


namespace
{
// Builder runs per step (its asset's GUID), counted inside IBuildContext::ReadSource through the service's test hook: the
// Material builder reads its source first, so a run that returns NeedInputs counts too. A dependent's first run in a step
// always returns NeedInputs (no step starts holding its upstream's summary), so one run is no output built.
std::mutex GRunsMutex;
std::vector<std::pair<FString, uint32>> GRuns;   // a step's asset (its GUID's text) and its runs; a handful of steps

void CountBuilderRun (const SBuildStepId& Step)
{
	const std::lock_guard<std::mutex> lock(GRunsMutex);
	for (auto& [asset, runs] : GRuns)
	{
		if (asset == Step.Asset)
		{
			++runs;
			return;
		}
	}
	GRuns.emplace_back(Step.Asset, 1u);
}

void ResetRuns ()
{
	const std::lock_guard<std::mutex> lock(GRunsMutex);
	GRuns.clear();
}

uint32 RunsOf (const char* Guid)
{
	const FString asset = MakeGuid(Guid).ToString();
	const std::lock_guard<std::mutex> lock(GRunsMutex);
	for (const auto& [step, runs] : GRuns)
	{
		if (step == asset)
		{
			return runs;
		}
	}
	return 0u;
}

constexpr const char* UnrelatedGuid = "6c5d4e3f2a1b4c99d8e7f6a5b4c3d2e1";
constexpr const char* LateGuid = "7d6e5f4a3b2c4daae9f8a7b6c5d4e3f2";
constexpr const char* PictureGuid = "8e7f6a5b4c3d4ebbfa09b8c7d6e5f403";
constexpr const char* ModelGuid = "9f8a7b6c5d4e4fcc0b1ac9d8e7f6a514";

// The chain's documents: C -> B -> A, each deciding leaves of its own, and an unrelated material U.
constexpr FStringLiteral ChainA = "Матеріали/A.frt";
constexpr FStringLiteral ChainB = "Матеріали/B.frt";
constexpr FStringLiteral ChainC = "Матеріали/C.frt";
constexpr FStringLiteral ChainU = "Матеріали/U.frt";
constexpr FStringLiteral ChainAPath = "/Project/Матеріали/A.frt";
constexpr FStringLiteral ChainBPath = "/Project/Матеріали/B.frt";
constexpr FStringLiteral ChainCPath = "/Project/Матеріали/C.frt";
constexpr FStringLiteral ChainAOwn = "albedo: { color: [1, 0, 0, 1] }\nroughness: 0.25\n";
constexpr uint64 ChainAMask = 0x9u;    // albedo.color, roughness
constexpr uint64 ChainBMask = 0xDu;    // ... and metallic
constexpr uint64 ChainCMask = 0x2Du;   // ... and emissive.intensity
constexpr FStringLiteral ChainCEffective =
	"albedo: { color: [1, 0, 0, 1] }\nmetallic: 1\nroughness: 0.25\nemissive: { intensity: 2 }\n";

SAssetId64 IdOfGuid (const char* Guid)
{
	return MakeAssetId64(SAssetId { MakeGuid(Guid), 0u });
}

std::vector<uint8> TextBytes (FStringView Text)
{
	return std::vector<uint8>(
		reinterpret_cast<const uint8*>(Text.GetData()), reinterpret_cast<const uint8*>(Text.GetData()) + Text.Len());
}

// A PNG's and a JPEG's header as stb_image's info reads them (the Texture importer's Analyze): a 1x1 image each.
std::vector<uint8> MakePng ()
{
	std::vector<uint8> png = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	const auto u32 = [&] (uint32 Value)
	{
		png.insert(png.end(), { uint8(Value >> 24u), uint8(Value >> 16u), uint8(Value >> 8u), uint8(Value) });
	};
	u32(13u);
	png.insert(png.end(), { 'I', 'H', 'D', 'R' });
	u32(1u);
	u32(1u);
	png.insert(png.end(), { 8u, 6u, 0u, 0u, 0u });
	u32(0u);
	for (const char* type : { "IDAT", "IEND" })
	{
		u32(0u);
		png.insert(png.end(), type, type + 4);
		u32(0u);
	}
	return png;
}

std::vector<uint8> MakeJpeg ()
{
	// SOI, then SOF0: 8-bit, 1x1, three components sampled 1x1 with quantisation tables 0; EOI.
	return {
		0xFF, 0xD8, 0xFF, 0xC0, 0x00, 0x11, 0x08, 0x00, 0x01, 0x00, 0x01, 0x03, 0x01, 0x11, 0x00, 0x02, 0x11, 0x00,
		0x03, 0x11, 0x00, 0xFF, 0xD9
	};
}

// A chunk's raw bytes as a loader reads them: through the chunk source's location, from its file (a zstd value inflated).
std::optional<std::vector<uint8>> ReadHeaderChunk (const CDdcChunkSource& Chunks, SAssetId64 Id)
{
	SIoChunkLocation location;
	if (!Chunks.Resolve(SIoChunkId::Make(Id, 0u, EIoChunkKind::Header), location))
	{
		return std::nullopt;
	}
	if (location.IsMemory())
	{
		const std::span<const uint8> bytes = location.Memory.GetBytes();
		return std::vector<uint8>(bytes.begin(), bytes.end());
	}
	FString path;
	if (!Chunks.OpenFile(location.FileIndex, path))
	{
		return std::nullopt;
	}
	const std::optional<std::vector<uint8>> file = platform::ReadFileBytes(path.ToPath());
	if (!file || location.Offset + location.StoredSize > file->size())
	{
		return std::nullopt;
	}
	std::vector<uint8> stored(
		file->begin() + static_cast<ptrdiff_t>(location.Offset),
		file->begin() + static_cast<ptrdiff_t>(location.Offset + location.StoredSize));
	if (location.Codec == EChunkCodec::Zstd)
	{
		return compression::DecompressZstd(stored, location.RawSize);
	}
	return location.Codec == EChunkCodec::None ? std::optional<std::vector<uint8>>(std::move(stored)) : std::nullopt;
}

// A model's materials through the real build service before K9b's Model.Gltf Translate and GetBuilds exist: ".tmatmodel"
// files are frt.Raw records with one sub-asset, material:Body (an frt.Material), which GetBuilds names the Material builder
// for, as Model.Gltf's does a glTF's `material:` entries (M9a decision 17). The importer's Translate step (through P9's test
// seam, CScopedTranslateRowForTest) writes a model intermediate (WriteModelIntermediate: one triangle and the material
// material:Body, whose roughness is the source's text, every other factor the intermediate's default).
constexpr FStringLiteral ModelMaterialsImporterName = "Test.ModelMaterials";
constexpr FStringLiteral ModelMaterialsTranslateName = "Translate:Test.ModelMaterials";
constexpr FStringLiteral ModelMaterialsExtensions[] = { ".tmatmodel" };
constexpr FStringLiteral ModelBodyLabel = "material:Body";


class CModelMaterialsImporter final : public IAssetImporter
{
public:
	CModelMaterialsImporter ()
	{
		Desc.Name = ModelMaterialsImporterName;
		Desc.Extensions = ModelMaterialsExtensions;
		Desc.AnalyzeVersion = SGuid::Parse("5e3f7a9b1c2d4e6f8a0b1c2d3e4f5a6b").value_or(SGuid {});
		Desc.MainType = EAssetTypeIndex::Raw;
		Desc.bAvailable = true;
	}

	virtual const SImporterDesc& GetInfo () const noexcept override { return Desc; }

	virtual bool Analyze (
		const SAnalyzeInput& In,
		const SResolvedSettings& /*Settings*/,
		SAnalyzeResult& Out) const override
	{
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(In.Path);
		if (!bytes)
		{
			return false;
		}
		Out.ContentHash = hash::HashContent(*bytes);
		SSubEntryDecl& sub = Out.SubEntries.emplace_back();
		sub.Label = ModelBodyLabel;
		sub.SubId = MakeSubId(ModelBodyLabel);
		sub.Type = GetReflectedTypeOf(EAssetTypeIndex::Material);
		return true;
	}

	virtual void GetBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out) const override
	{
		for (const SSubEntryDecl& sub : Analysis.SubEntries)
		{
			if (sub.Label.View().StartsWith("material:"))
			{
				Out.push_back(SBuildRequest { MaterialBuilderName, sub.SubId });
			}
		}
	}

	virtual EBuildResult Translate (
		IBuildContext& Context,
		const SResolvedSettings& /*Settings*/,
		SBuildOutputs& Out) const override
	{
		const std::span<const uint8> source = Context.ReadSource();
		SModelMaterial material;
		material.Label = ModelBodyLabel;
		material.GltfIndex = 0u;
		const char* const first = reinterpret_cast<const char*>(source.data());
		if (std::from_chars(first, first + source.size(), material.Roughness).ec != std::errc {})
		{
			SDiagnostic diagnostic;
			diagnostic.Code = Build001;
			diagnostic.Severity = ESeverity::Error;
			diagnostic.Message = "Test.ModelMaterials: the source is no roughness";
			Context.Report(diagnostic);
			return EBuildResult::Failed;
		}
		const std::vector<graphics::SVertex> vertices(3u);
		const uint32 indices[] = { 0u, 1u, 2u };
		const SModelSection sections[] = { { 0u, 3u, 0u, 3u, 0u } };
		FString error;
		const bool bWritten = WriteModelIntermediate(
			SModelSettingsEcho {}, vertices, indices, sections, std::span<const SModelMaterial>(&material, 1u),
			Out.Add(ModelIntermediateValue), &error);
		EXPECT_TRUE(bWritten) << error.CStr();
		return bWritten ? EBuildResult::Ok : EBuildResult::Failed;
	}

private:
	SImporterDesc Desc {};
};


const CModelMaterialsImporter GModelMaterialsImporter;


class MaterialBuildServiceTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
#if !FRT_WITH_DEV_TOOLS
		GTEST_SKIP() << "the Material builder and the build service are dev tools: Release builds no asset";
#else
		// A short tag of the test's name: the scratch tree's paths stay well inside MAX_PATH.
		const FStringView name = ::testing::UnitTest::GetInstance()->current_test_info()->name();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Матеріал 材质 {}", name.Left(24u)).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules("FormatVersion: 1\n");
		FString error;
		ASSERT_TRUE(Ddc.Open(Tree->Tree.Root / FStringView("Кеш DDC 缓存").ToPath(), &error)) << error.CStr();
		Pool = std::make_unique<jobs::CWorkerPool>(jobs::SWorkerPoolDesc { .ThreadCount = 4u });
		ResetRuns();
#endif
	}

	virtual void TearDown () override
	{
		Catalog.reset();
		Services.clear();
		Chunks.clear();
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
		Pool.reset();
#if FRT_WITH_DEV_TOOLS
		TranslateSeam.reset();
#endif
		if (bModelMaterialsImporter)
		{
			(void)UnregisterGameImporter(GModelMaterialsImporter);
		}
		Ddc.Close();
		Tree.reset();
	}

	// ".tmatmodel" records and their Translate step (CModelMaterialsImporter), until TearDown. Before StartRegistry.
	void UseModelMaterialsImporter ()
	{
		static const reflect::SRegisterContext context = []
		{
			reflect::SRegisterContext out;
			out.ModuleName = "Core-Test.ModelMaterials";
			for (uint8& byte : out.CodeStamp.Bytes)
			{
				byte = 0x5Eu;
			}
			return out;
		}();
		bModelMaterialsImporter = true;   // TearDown unregisters it (an unregistered one is refused harmlessly)
		ASSERT_TRUE(RegisterGameImporter(GModelMaterialsImporter, context));
#if FRT_WITH_DEV_TOOLS
		SBuilderKeyVersion version;
		version.Version = SGuid::Parse("6f4a8b0c2d3e4f5a9b1c2d3e4f5a6b7c").value_or(SGuid {});
		TranslateSeam.emplace(ModelMaterialsImporterName, ModelMaterialsTranslateName, version);
#endif
	}

	[[nodiscard]] std::filesystem::path ProjectDir () const { return Tree->Tree.ProjectDir(); }

	void WriteContent (FStringView Relative, std::span<const uint8> Bytes) const
	{
		const std::filesystem::path path = Tree->Tree.ProjectContent() / Relative.ToPath();
		std::error_code ec;
		std::filesystem::create_directories(path.parent_path(), ec);
		ASSERT_TRUE(platform::WriteFileBytes(path, Bytes)) << FString::FromPath(path).CStr();
	}

	void WriteMeta (FStringView Relative, const char* Guid) const
	{
		WriteContent(
			FString::Format("{}.meta", Relative).View(),
			TextBytes(FString::Format("FormatVersion: 1\nGuid: {}\n", Guid).View()));
	}

	// A file and its meta (so its GUID is known up front).
	void WriteAsset (FStringView Relative, const char* Guid, std::span<const uint8> Bytes) const
	{
		WriteContent(Relative, Bytes);
		WriteMeta(Relative, Guid);
	}

	void WriteMaterial (FStringView Relative, const char* Guid, FStringView Body) const
	{
		WriteAsset(Relative, Guid, TextBytes(Document(Body).View()));
	}

	// C -> B -> A and U, at ChainA..ChainU.
	void WriteChain () const
	{
		WriteMaterial(ChainA, RootGuid, ChainAOwn);
		WriteMaterial(ChainB, BaseGuid, (BaseLine(RootGuid, ChainAPath) + "metallic: 1\n").View());
		WriteMaterial(ChainC, MaterialGuid, (BaseLine(BaseGuid, ChainBPath) + "emissive: { intensity: 2 }\n").View());
		WriteMaterial(ChainU, UnrelatedGuid, "roughness: 0.75\n");
	}

	CAssetRegistry& StartRegistry ()
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		desc.Pool = Pool.get();
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		EXPECT_TRUE(Registry->WaitForInitialScan(60.0));
		EXPECT_TRUE(test::WaitUntil([this]
		{
			Pool->PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60)));
		return *Registry;
	}

	void Rescan (FStringView MountPath)
	{
		const std::vector<FString> paths { FString(MountPath) };
		ASSERT_TRUE(Registry->ScanPathsSynchronous(paths, 60.0));
	}

	// The record at MountPath is the asset its meta names, of type frt.Material when bMaterial.
	void ExpectRecord (FStringView MountPath, const char* Guid, bool bMaterial = true) const
	{
		const CRegistryView& view = Registry->Live();
		SAssetData data;
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		ASSERT_TRUE(record && view.GetRecord(*record, data)) << FString(MountPath).CStr() << " has no record";
		EXPECT_EQ(data.Id.Guid, MakeGuid(Guid)) << FString(MountPath).CStr();
		if (bMaterial)
		{
			EXPECT_EQ(data.AssetType, EAssetTypeIndex::Material) << FString(MountPath).CStr();
		}
	}


	struct SServiceOptions
	{
		bool bState = true;   // false: no StateRoot, every entry in memory
		ETarget Target = ETarget::Win64_D3D12;
	};


	CBuildService& MakeService (const SServiceOptions& Options)
	{
		Chunks.push_back(std::make_unique<CDdcChunkSource>(Ddc.GetRoot()));
		SBuildServiceDesc desc;
		desc.Ddc = &Ddc;
		desc.Registry = Registry.get();
		desc.Pool = Pool.get();
		desc.ChunkSource = Chunks.back().get();
		desc.Heap = &Heap;
		desc.StateRoot = Options.bState ? ProjectDir() : std::filesystem::path();
		desc.bWriter = true;
		desc.Target = Options.Target;
		FString error;
		std::unique_ptr<CBuildService> service = CreateBuildService(desc, &error);
		EXPECT_NE(service, nullptr) << error.CStr();
		service->SetReadSourceHookForTest(&CountBuilderRun);
		Services.push_back(std::move(service));
		return *Services.back();
	}

	CBuildService& MakeService () { return MakeService(SServiceOptions {}); }
	[[nodiscard]] CDdcChunkSource& LastChunks () const { return *Chunks.back(); }

	// EnsureNow with a deadline: a step that waits for good fails the test instead of hanging it.
	static EEnsureResult Build (CBuildService& Service, SAssetId64 Id)
	{
		return Service.EnsureNow(Id, EBuildPriority::Escalated, EBuildCheck::None, 30.0);
	}

	static FString Failure (CBuildService& Service, SAssetId64 Id)
	{
		FString why;
		(void)Service.GetFailure(Id, why);
		return why;
	}

	[[nodiscard]] std::vector<uint8> HeaderOf (SAssetId64 Id) const
	{
		std::optional<std::vector<uint8>> header = ReadHeaderChunk(LastChunks(), Id);
		EXPECT_TRUE(header.has_value()) << "no Header chunk published for " << Id.Value;
		return header.value_or(std::vector<uint8> {});
	}

	// The project's BuildState entry of the asset's Material step (its latest record).
	[[nodiscard]] std::optional<SBuildStateEntry> EntryOf (const char* Guid) const
	{
		std::optional<SBuildStateEntry> found;
		const FString asset = MakeGuid(Guid).ToString();
		(void)CBuildStateLog::ReadEntries(GetBuildStatePath(ProjectDir()), [&] (const SBuildStateEntry& Entry)
		{
			if (Entry.Step.Asset == asset && Entry.Step.Builder == FStringView(MaterialBuilderName))
			{
				found = Entry;
			}
		});
		return found;
	}

	static std::vector<SDdcInput> InputsOfKind (const SBuildStateEntry& Entry, FStringView Kind)
	{
		std::vector<SDdcInput> out;
		for (const SDdcInput& input : Entry.Inputs)
		{
			if (input.Kind == Kind)
			{
				out.push_back(input);
			}
		}
		return out;
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	CDerivedDataCache Ddc;
	CAssetHeap Heap;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CAssetRegistry> Registry;
	std::unique_ptr<CRegistryCatalog> Catalog;
	std::vector<std::unique_ptr<CDdcChunkSource>> Chunks;
	std::vector<std::unique_ptr<CBuildService>> Services;
#if FRT_WITH_DEV_TOOLS
	std::optional<CScopedTranslateRowForTest> TranslateSeam;   // UseModelMaterialsImporter's (dev only, as the seam is)
#endif
	bool bModelMaterialsImporter = false;
};
}


// M7 decision 13: a cold C -> B -> A built for C alone restarts each dependent exactly once - its first run returns
// NeedInputs, the scheduler builds its base, the run after builds it - and builds the root once; C's output layers B and A
// under its own keys and its mask is the union. B's and A's steps, built only as upstreams, record their BuildState entries
// as C's does (M9a decision 12), so a warm start (a new service over the same BuildState and DDC) runs no builder at all:
// C is a main-thread state hit, its Upstream input on B judged current from B's entry, B's on A from A's - every step of the
// chain a main-thread state hit (StateHits 3), no step on a worker. (Before M9a an Upstream input was never current on the
// main thread, so B and C each ran once to NeedInputs: the failure this case was seen in on the S0 tip 4548653.)
TEST_F(MaterialBuildServiceTest, AColdBaseChainRestartsEachDependentOnceAndAWarmOneBuildsNoOutputAgain)
{
	WriteChain();
	StartRegistry();
	ExpectRecord(ChainCPath, MaterialGuid);
	const SAssetId64 c = IdOfGuid(MaterialGuid);

	CBuildService& cold = MakeService();
	ASSERT_EQ(Build(cold, c), EEnsureResult::Ready) << Failure(cold, c).CStr();
	EXPECT_EQ(RunsOf(MaterialGuid), 2u) << "C: NeedInputs once, then built";
	EXPECT_EQ(RunsOf(BaseGuid), 2u) << "B: NeedInputs once, then built";
	EXPECT_EQ(RunsOf(RootGuid), 1u) << "A: no base, built once";
	EXPECT_EQ(RunsOf(UnrelatedGuid), 0u);
	const SBuildServiceCounters coldCounters = cold.GetCounters();
	EXPECT_EQ(coldCounters.Restarts, 1u)
		<< "the service counts the requested step's restarts: C's; B's restart is its upstream step's";
	EXPECT_EQ(coldCounters.Failed, 0u);

	const std::vector<uint8> header = HeaderOf(c);   // the read-back's view points into it
	const SReadBack read = ReadBack(header, MakeGuid(MaterialGuid));
	EXPECT_EQ(read.Mask, ChainCMask) << "C's own key, B's and A's: the union down the chain";
	EXPECT_TRUE(reflect::IsSameContent(read.Tree, EffectiveTree(ChainCEffective))) << TreeText(read.Tree).CStr();
	const std::optional<std::vector<SDdcValueLocation>> coldLocations = cold.GetLocations(c);
	ASSERT_TRUE(coldLocations.has_value());
	Services.clear();

	ResetRuns();
	CBuildService& warm = MakeService();
	EXPECT_EQ(warm.Ensure(c, EBuildPriority::Visible), EEnsureResult::Ready)
		<< "Ready from Ensure itself: " << Failure(warm, c).CStr();
	EXPECT_EQ(warm.GetLocations(c), coldLocations) << "the same output, served";
	EXPECT_EQ(RunsOf(RootGuid), 0u) << "A: its entry current";
	EXPECT_EQ(RunsOf(BaseGuid), 0u) << "B: its entry current, its Upstream input on A's judged on the main thread";
	EXPECT_EQ(RunsOf(MaterialGuid), 0u) << "C: likewise, on B's";
	const SBuildServiceCounters warmCounters = warm.GetCounters();
	EXPECT_EQ(warmCounters.StateHits, 3u) << "every step of the chain a main-thread state hit";
	EXPECT_EQ(warmCounters.Steps, 0u) << "no step on a worker";
	EXPECT_EQ(warmCounters.Builds, 0u);
	EXPECT_EQ(warmCounters.Restarts, 0u);
	EXPECT_EQ(warmCounters.WorkerStateHits + warmCounters.DdcHits, 0u);
	EXPECT_EQ(warmCounters.StateAppends, 0u) << "nothing new to record";
	EXPECT_TRUE(warm.IsIdle());
}

// M9a decision 12: an edit of A's source with only C requested. C's and B's Upstream inputs are no longer current on the
// main thread (A's entry no longer matches its source), so C's step runs: B and A are built as its upstreams, B and C with
// A's new value, and every one of the three records its entry - so the next start, over that BuildState, is again a
// main-thread state hit for the whole chain with no builder run.
TEST_F(MaterialBuildServiceTest, AnEditOfTheRootsSourceRebuildsTheChainForItsHeadAndTheNextStartHitsOnTheMainThread)
{
	WriteChain();
	StartRegistry();
	ExpectRecord(ChainCPath, MaterialGuid);
	const SAssetId64 c = IdOfGuid(MaterialGuid);
	{
		CBuildService& cold = MakeService();
		ASSERT_EQ(Build(cold, c), EEnsureResult::Ready) << Failure(cold, c).CStr();
		Services.clear();
	}
	const std::optional<SBuildStateEntry> bBefore = EntryOf(BaseGuid);
	const std::optional<SBuildStateEntry> cBefore = EntryOf(MaterialGuid);
	ASSERT_TRUE(bBefore && cBefore);
	ASSERT_TRUE(EntryOf(RootGuid).has_value()) << "A, built only as B's upstream, recorded its entry";

	WriteMaterial(ChainA, RootGuid, "albedo: { color: [1, 0, 0, 1] }\nroughness: 0.5\n");
	Rescan(ChainAPath);
	ResetRuns();
	{
		CBuildService& edited = MakeService();
		EXPECT_EQ(edited.Ensure(c, EBuildPriority::Visible), EEnsureResult::Building)
			<< "not current on the main thread";
		ASSERT_EQ(Build(edited, c), EEnsureResult::Ready) << Failure(edited, c).CStr();
		EXPECT_EQ(RunsOf(RootGuid), 1u) << "A: its source changed";
		EXPECT_EQ(RunsOf(BaseGuid), 2u) << "B: NeedInputs, then rebuilt over A's new output";
		EXPECT_EQ(RunsOf(MaterialGuid), 2u) << "C: NeedInputs, then rebuilt over B's";
		EXPECT_EQ(edited.GetCounters().StateHits, 0u);
		const std::vector<uint8> cHeader = HeaderOf(c);
		EXPECT_EQ(
			ReadBack(cHeader, MakeGuid(MaterialGuid)).Tree.Find("roughness").AsDouble(), std::optional<double>(0.5))
			<< "A's new roughness, through B";
		EXPECT_NE(EntryOf(BaseGuid)->Key, bBefore->Key) << "B, built only as C's upstream, recorded its new entry";
		EXPECT_NE(EntryOf(MaterialGuid)->Key, cBefore->Key);
		Services.clear();
	}

	ResetRuns();
	CBuildService& next = MakeService();
	EXPECT_EQ(next.Ensure(c, EBuildPriority::Visible), EEnsureResult::Ready) << Failure(next, c).CStr();
	EXPECT_EQ(next.GetCounters().StateHits, 3u);
	EXPECT_EQ(next.GetCounters().Steps, 0u);
	EXPECT_EQ(RunsOf(RootGuid) + RunsOf(BaseGuid) + RunsOf(MaterialGuid), 0u);
	EXPECT_EQ(
		ReadBack(HeaderOf(c), MakeGuid(MaterialGuid)).Tree.Find("roughness").AsDouble(), std::optional<double>(0.5));
}

// M7 decision 13's propagation, end to end: L7's gathered `base:` edges, the build service and the catalog. An edit of A
// rebuilds B and C (their Upstream inputs changed) with A's new value in both, while the unrelated U stays a BuildState
// hit; and the catalog lists A, B and C to a loader that asked for all four - B's and C's inputs changed through the fold of
// their bases' - but never U. (B's builder also runs once more as C's upstream step, to NeedInputs: as on a warm start.)
TEST_F(MaterialBuildServiceTest, ABaseEditRebuildsItsDependentsAndTheCatalogListsThemButNotAnUnrelatedMaterial)
{
	WriteChain();
	StartRegistry();
	Catalog = std::make_unique<CRegistryCatalog>(*Registry);
	const SAssetId64 ids[] = {
		IdOfGuid(RootGuid), IdOfGuid(BaseGuid), IdOfGuid(MaterialGuid), IdOfGuid(UnrelatedGuid)
	};
	const SAssetId64 a = ids[0];
	const SAssetId64 b = ids[1];
	const SAssetId64 c = ids[2];
	const SAssetId64 u = ids[3];
	CBuildService& service = MakeService();
	for (const SAssetId64 id : ids)
	{
		ASSERT_EQ(Build(service, id), EEnsureResult::Ready) << Failure(service, id).CStr();
		ASSERT_TRUE(Catalog->Find(id).has_value()) << "the loader asks for it";
	}
	const auto drain = [&]
	{
		std::set<uint64> changed;
		Catalog->Tick(EPumpScope::Frame);
		Catalog->DrainChanged([&] (SAssetId64 Id) { changed.insert(Id.Value); });
		return changed;
	};
	(void)drain();
	const std::vector<uint8> uBefore = HeaderOf(u);
	const std::optional<SBuildStateEntry> bBefore = EntryOf(BaseGuid);
	const std::optional<SBuildStateEntry> cBefore = EntryOf(MaterialGuid);
	ASSERT_TRUE(bBefore && cBefore);

	WriteMaterial(ChainA, RootGuid, "albedo: { color: [1, 0, 0, 1] }\nroughness: 0.5\n");
	Rescan(ChainAPath);
	EXPECT_EQ(drain(), (std::set<uint64> { a.Value, b.Value, c.Value }))
		<< "A, and what reaches it through `base:`; never U";

	ResetRuns();
	service.ResetCounters();
	for (const SAssetId64 id : ids)
	{
		ASSERT_EQ(Build(service, id), EEnsureResult::Ready) << Failure(service, id).CStr();
	}
	EXPECT_EQ(RunsOf(RootGuid), 1u) << "A: its source changed";
	EXPECT_EQ(RunsOf(BaseGuid), 3u)
		<< "B: NeedInputs, then rebuilt over A's new output; then NeedInputs again as C's upstream step";
	EXPECT_EQ(RunsOf(MaterialGuid), 2u) << "C: NeedInputs, then rebuilt over B's";
	EXPECT_EQ(RunsOf(UnrelatedGuid), 0u) << "U: nothing it reads changed";
	EXPECT_EQ(service.GetCounters().StateHits, 1u) << "U, judged on the main thread";
	EXPECT_EQ(HeaderOf(u), uBefore);
	EXPECT_NE(EntryOf(BaseGuid)->Key, bBefore->Key);
	EXPECT_NE(EntryOf(MaterialGuid)->Key, cBefore->Key);
	const std::vector<uint8> cHeader = HeaderOf(c);
	const SReadBack read = ReadBack(cHeader, MakeGuid(MaterialGuid));
	EXPECT_EQ(read.Mask, ChainCMask);
	EXPECT_EQ(read.Tree.Find("roughness").AsDouble(), std::optional<double>(0.5)) << "A's new roughness, through B";
	EXPECT_EQ(ReadBack(HeaderOf(b), MakeGuid(BaseGuid)).Tree.Find("roughness").AsDouble(), std::optional<double>(0.5));
}

// Decision 13: a cycle needs no check of its own - the scheduler refuses it with its cycle error, which names the chain of
// step keys, and nothing waits. A material that is its own base, and two that are each other's. The error carries no
// diagnostic code (BuildScheduler.cpp's Fail takes a plain line): the brief's "BUILD001 naming the chain" needs the
// scheduler or the service to code it.
TEST_F(MaterialBuildServiceTest, ACycleOfBasesFailsWithTheSchedulersErrorNamingTheChainAndNothingWaits)
{
	WriteMaterial(
		"Цикл/Self.frt", MaterialGuid, (BaseLine(MaterialGuid, "/Project/Цикл/Self.frt") + "roughness: 0.5\n").View());
	WriteMaterial("Цикл/X.frt", BaseGuid, BaseLine(RootGuid, "/Project/Цикл/Y.frt").View());
	WriteMaterial("Цикл/Y.frt", RootGuid, BaseLine(BaseGuid, "/Project/Цикл/X.frt").View());
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 self = IdOfGuid(MaterialGuid);
	const SAssetId64 x = IdOfGuid(BaseGuid);
	const SAssetId64 y = IdOfGuid(RootGuid);
	const auto key = [] (SAssetId64 Id) { return FString::Format("A:{:016x}", Id.Value); };

	EXPECT_EQ(Build(service, self), EEnsureResult::Failed);
	EXPECT_TRUE(Failure(service, self).Contains(FString::Format("cycle: {} -> {}", key(self), key(self)).View()))
		<< Failure(service, self).CStr();

	EXPECT_EQ(service.Ensure(x, EBuildPriority::Escalated), EEnsureResult::Building);
	EXPECT_EQ(service.Ensure(y, EBuildPriority::Escalated), EEnsureResult::Building);
	(void)service.PumpUntil([&] { return service.IsIdle(); }, 30.0);
	EXPECT_EQ(service.Ensure(x, EBuildPriority::Escalated), EEnsureResult::Failed);
	EXPECT_EQ(service.Ensure(y, EBuildPriority::Escalated), EEnsureResult::Failed);
	const FString both = Failure(service, x) + "\n" + Failure(service, y);
	EXPECT_TRUE(both.Contains("cycle: ")) << both.CStr();
	EXPECT_TRUE(both.Contains(key(x).View()) && both.Contains(key(y).View())) << both.CStr();
	EXPECT_FALSE(both.Contains("BUILD001")) << "the scheduler's line has no code";
	EXPECT_TRUE(service.IsIdle());
	EXPECT_FALSE(EntryOf(MaterialGuid).has_value())
		<< "a scheduler's failure is not recorded: the next Ensure plans anew";
}

// Decision 13: a base that names nothing is BUILD001 naming its id and path hint, at the `base` field. The failure is
// recorded with the absent asset as an "Asset" input, so an unchanged project answers it on the main thread without a
// build, and the material builds without a Retry once a record has that GUID.
TEST_F(MaterialBuildServiceTest, ABaseNamingNothingFailsWithBuild001AndBuildsOnceTheTargetIsAdded)
{
	WriteMaterial(
		"Матеріали/C.frt", MaterialGuid, (BaseLine(LateGuid, "/Project/Матеріали/Late.frt") + "metallic: 1\n").View());
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 c = IdOfGuid(MaterialGuid);
	EXPECT_EQ(Build(service, c), EEnsureResult::Failed);
	const FString why = Failure(service, c);
	EXPECT_TRUE(why.Contains(FString::Format(
		"BUILD001 error base: base: names nothing ({}, path hint /Project/Матеріали/Late.frt)",
		MakeGuid(LateGuid).ToString()).View()))
		<< why.CStr();
	const std::optional<SBuildStateEntry> failed = EntryOf(MaterialGuid);
	ASSERT_TRUE(failed.has_value());
	EXPECT_EQ(failed->Status, EBuildStatus::Failed);
	const std::vector<SDdcInput> absent = InputsOfKind(*failed, "Asset");
	ASSERT_EQ(absent.size(), 1u);
	EXPECT_EQ(absent[0].Name, FString::Format("{}/{:016x}", MakeGuid(LateGuid).ToString(), 0u))
		<< "the whole id, not its 64-bit hash: the alias index is asked for it again";
	EXPECT_FALSE(absent[0].Hash.IsValid());

	ResetRuns();
	WriteContent("Матеріали/Unrelated.bin", TextBytes("x"));
	Rescan("/Project/Матеріали/Unrelated.bin");
	EXPECT_EQ(service.Ensure(c, EBuildPriority::Visible), EEnsureResult::Failed) << "the recorded failure holds";
	EXPECT_EQ(RunsOf(MaterialGuid), 0u);

	WriteMaterial("Матеріали/Late.frt", LateGuid, "roughness: 0.25\n");
	Rescan("/Project/Матеріали");
	ASSERT_EQ(Build(service, c), EEnsureResult::Ready) << Failure(service, c).CStr();
	EXPECT_EQ(RunsOf(MaterialGuid), 2u) << "NeedInputs once (the base not built yet), then built";
	EXPECT_EQ(RunsOf(LateGuid), 1u);
	EXPECT_EQ(
		ReadBack(HeaderOf(c), MakeGuid(MaterialGuid)).Mask,
		graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::Metallic)
			| graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::Roughness));
	EXPECT_TRUE(service.GetProblems().empty());
}

// M8 decision 47 (piece K8b): a base naming a texture. The texture has a build step since K8b (its importer names the
// Texture builder), so the material's first run returns NeedInputs, the scheduler builds the texture, and the run after
// reads the texture's Header through ReadCookedDataChunk (the data and material decoders' reader), which refuses a header
// with bulk chunks: BUILD001 "base: the output of <id> is no cooked Header: a reflected payload has bulk chunks" at the
// `base` field, not the scheduler's "no build step" of M7. The texture itself is built and Ready. The image decodes (a
// 4x4 PNG, stored deflate): an undecodable one would fail the texture's step instead, and the material on it.
TEST_F(MaterialBuildServiceTest, ABaseNamingATextureBuildsTheTextureAndTheBuilderRefusesItsHeaderWithBuild001)
{
	// A 4x4 RGBA PNG stb_image decodes: one IDAT of stored deflate blocks, CRCs and the Adler-32 written.
	const auto makeDecodablePng = [] ()
	{
		constexpr uint32 Side = 4u;
		std::vector<uint8> raw;
		for (uint32 y = 0u; y < Side; ++y)
		{
			raw.push_back(0u);   // filter: none
			for (uint32 x = 0u; x < Side; ++x)
			{
				raw.insert(raw.end(), { uint8(40u * x), uint8(60u * y), 200u, 255u });
			}
		}
		uint32 a = 1u;
		uint32 b = 0u;
		for (const uint8 byte : raw)
		{
			a = (a + byte) % 65521u;
			b = (b + a) % 65521u;
		}
		std::vector<uint8> zlib = {
			0x78, 0x01, 0x01, uint8(raw.size()), uint8(raw.size() >> 8u), uint8(~raw.size()), uint8(~raw.size() >> 8u)
		};
		zlib.insert(zlib.end(), raw.begin(), raw.end());
		const uint32 adler = (b << 16u) | a;
		zlib.insert(zlib.end(), { uint8(adler >> 24u), uint8(adler >> 16u), uint8(adler >> 8u), uint8(adler) });
		std::vector<uint8> png = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
		const auto u32 = [&] (uint32 Value)
		{
			png.insert(png.end(), { uint8(Value >> 24u), uint8(Value >> 16u), uint8(Value >> 8u), uint8(Value) });
		};
		const auto chunk = [&] (const char* Type, std::span<const uint8> Data)
		{
			u32(static_cast<uint32>(Data.size()));
			const size_t typeAt = png.size();
			png.insert(png.end(), Type, Type + 4);
			png.insert(png.end(), Data.begin(), Data.end());
			uint32 crc = 0xFFFFFFFFu;
			for (size_t i = typeAt; i < png.size(); ++i)
			{
				crc ^= png[i];
				for (uint32 bit = 0u; bit < 8u; ++bit)
				{
					crc = (crc >> 1u) ^ (0xEDB88320u & (0u - (crc & 1u)));
				}
			}
			u32(~crc);
		};
		const uint8 header[] = { 0, 0, 0, Side, 0, 0, 0, Side, 8u, 6u, 0u, 0u, 0u };
		chunk("IHDR", header);
		chunk("IDAT", zlib);
		chunk("IEND", {});
		return png;
	};
	WriteAsset("Текстури/Rock.png", PictureGuid, makeDecodablePng());
	WriteMaterial("Матеріали/C.frt", MaterialGuid, BaseLine(PictureGuid, "/Project/Текстури/Rock.png").View());
	StartRegistry();
	ExpectRecord("/Project/Текстури/Rock.png", PictureGuid, false);
	CBuildService& service = MakeService();
	EXPECT_TRUE(service.HasBuild(IdOfGuid(PictureGuid))) << "a texture builds since M8";
	const SAssetId64 c = IdOfGuid(MaterialGuid);
	EXPECT_EQ(Build(service, c), EEnsureResult::Failed);
	const FString why = Failure(service, c);
	EXPECT_TRUE(why.Contains(
		FString::Format(
			"BUILD001 error base: base: the output of {} is no cooked Header: a reflected payload has bulk "
			"chunks",
			MakeGuid(PictureGuid).ToString()).View()))
		<< why.CStr();
	EXPECT_FALSE(why.Contains("no build step")) << why.CStr();
	EXPECT_EQ(RunsOf(MaterialGuid), 2u)
		<< "NeedInputs once (the texture not built yet), then the run that refused its header";
	EXPECT_EQ(RunsOf(PictureGuid), 1u) << "the texture built once";
	EXPECT_EQ(Build(service, IdOfGuid(PictureGuid)), EEnsureResult::Ready)
		<< Failure(service, IdOfGuid(PictureGuid)).CStr();
	EXPECT_EQ(RunsOf(PictureGuid), 1u) << "and is current";
}

// M9a decisions 12, 16, 17 (pieces P9, B9): a base naming a model's `material:` sub-asset builds from the model's
// intermediate. C's first run asks for the sub-asset's Header and returns NeedInputs; the scheduler builds the sub-asset's
// step, whose Material builder needs the record's Translate step (it translates once) and builds the material from its
// description; C's run after layers it under C's own leaves. C's mask is every leaf (the sub-asset decides them all). An
// edit of the model's source translates again and rebuilds the sub-asset and C with the new value; the start after, over
// that BuildState, is a main-thread state hit for C, the sub-asset and the Translate step, translating nothing.
TEST_F(MaterialBuildServiceTest, ABaseNamingAModelsMaterialSubAssetBuildsFromTheModelsIntermediate)
{
	constexpr FStringLiteral modelFile = "Моделі/Тіло.tmatmodel";
	constexpr FStringLiteral modelPath = "/Project/Моделі/Тіло.tmatmodel";
	WriteAsset(modelFile, ModelGuid, TextBytes("0.25"));
	WriteMaterial(
		"Матеріали/C.frt", MaterialGuid,
		FString::Format("base: {{ $asset: {}, sub: {} }}\nmetallic: 1\n", ModelGuid, ModelBodyLabel).View());
	UseModelMaterialsImporter();
	StartRegistry();
	ExpectRecord(modelPath, ModelGuid, false);
	const SAssetId64 sub = MakeAssetId64(SAssetId { MakeGuid(ModelGuid), MakeSubId(ModelBodyLabel) });
	EXPECT_TRUE(Registry->Live().Find(sub).has_value()) << "the model's material sub-entry is recorded";
	const SAssetId64 c = IdOfGuid(MaterialGuid);
	const auto expectValues = [&] (CBuildService& Service, double Roughness)
	{
		const SReadBack read = ReadBack(HeaderOf(c), MakeGuid(MaterialGuid));
		EXPECT_EQ(read.Mask, graphics::MaterialAllLeavesMask) << "the sub-asset decides every leaf";
		EXPECT_EQ(read.Tree.Find("roughness").AsDouble(), std::optional<double>(Roughness))
			<< "the model's, through its intermediate";
		EXPECT_EQ(read.Tree.Find("metallic").AsDouble(), std::optional<double>(1.0)) << "C's own";
		// The sub-asset, built only as C's upstream, publishes nothing until requested (current: nothing builds again).
		const uint64 builds = Service.GetCounters().Builds;
		EXPECT_EQ(Build(Service, sub), EEnsureResult::Ready) << Failure(Service, sub).CStr();
		EXPECT_EQ(Service.GetCounters().Builds, builds);
		const SReadBack model = ReadBack(HeaderOf(sub), MakeGuid(ModelGuid));
		EXPECT_EQ(model.Tree.Find("roughness").AsDouble(), std::optional<double>(Roughness));
		EXPECT_EQ(model.Tree.Find("metallic").AsDouble(), std::optional<double>(0.0)) << "the intermediate's default";
		EXPECT_TRUE(Service.GetProblems().empty());
	};
	{
		CBuildService& cold = MakeService();
		EXPECT_TRUE(cold.HasBuild(sub)) << "the importer names the Material builder for it";
		ASSERT_EQ(Build(cold, c), EEnsureResult::Ready) << Failure(cold, c).CStr();
		EXPECT_EQ(RunsOf(MaterialGuid), 2u) << "NeedInputs once (the sub-asset not built yet), then built";
		EXPECT_EQ(cold.GetCounters().Translated, 1u) << "the model translated once, for its sub-asset";
		expectValues(cold, 0.25);
		Services.clear();
	}

	WriteContent(modelFile, TextBytes("0.5"));
	Rescan(modelPath);
	ResetRuns();
	{
		CBuildService& edited = MakeService();
		EXPECT_EQ(edited.Ensure(c, EBuildPriority::Visible), EEnsureResult::Building)
			<< "not current on the main thread";
		ASSERT_EQ(Build(edited, c), EEnsureResult::Ready) << Failure(edited, c).CStr();
		EXPECT_EQ(edited.GetCounters().Translated, 1u) << "its source changed";
		EXPECT_EQ(RunsOf(MaterialGuid), 2u) << "NeedInputs, then rebuilt over the sub-asset's new output";
		expectValues(edited, 0.5);
		Services.clear();
	}

	ResetRuns();
	CBuildService& warm = MakeService();
	EXPECT_EQ(warm.Ensure(c, EBuildPriority::Visible), EEnsureResult::Ready) << Failure(warm, c).CStr();
	const SBuildServiceCounters counters = warm.GetCounters();
	EXPECT_EQ(counters.StateHits, 3u) << "C, the sub-asset and the Translate step, each judged on the main thread";
	EXPECT_EQ(counters.Steps, 0u);
	EXPECT_EQ(counters.Translated, 0u);
	EXPECT_EQ(RunsOf(MaterialGuid) + RunsOf(ModelGuid), 0u) << "no builder run and no source read";
	expectValues(warm, 0.5);
}

// M7 decision 15 (piece C7d): a Material.Legacy `.frtmat.yml` (BASE's Sponza_mat3, its textures present) is still
// analyzed into a frt.Material record, but it is never built: its importer names no build, so HasBuild is false and
// Ensure fails at once naming the importer, with no step planned, no builder run and nothing in BuildState, while its
// migrated `.frt` twin builds.
TEST_F(MaterialBuildServiceTest, ALegacyMaterialRecordIsNeverBuiltAsItsImporterNamesNoBuildWhileItsFrtTwinBuilds)
{
	WriteAsset("Models/Sponza/Sponza_mat3.frtmat.yml", SponzaMat3Guid, TextBytes(SponzaMat3Bytes));
	WriteAsset("Models/Sponza/Sponza_mat3 twin.frt", MaterialGuid, TextBytes(SponzaMat3Twin));
	for (const SLegacyTexture& texture : SponzaTextures)
	{
		WriteAsset(texture.Relative, texture.Guid, MakeJpeg());
	}
	StartRegistry();
	ExpectRecord(SponzaMat3Path, SponzaMat3Guid);
	ExpectRecord(SponzaMat3TwinPath, MaterialGuid);
	const SAssetId64 legacy = IdOfGuid(SponzaMat3Guid);
	const SAssetId64 twin = IdOfGuid(MaterialGuid);
	CBuildService& service = MakeService();
	EXPECT_FALSE(service.HasBuild(legacy)) << "Material.Legacy names no build";
	EXPECT_TRUE(service.HasBuild(twin));
	EXPECT_EQ(Build(service, legacy), EEnsureResult::Failed);
	const FString why = Failure(service, legacy);
	EXPECT_TRUE(why.Contains(
		FString::Format("{}: its importer Material.Legacy names no build for it", FStringView(SponzaMat3Path)).View()))
		<< why.CStr();
	EXPECT_FALSE(service.FindStep(legacy).has_value()) << "no step was planned";
	ASSERT_EQ(Build(service, twin), EEnsureResult::Ready) << Failure(service, twin).CStr();
	EXPECT_EQ(service.FindStep(twin)->Builder, FStringView(MaterialBuilderName));
	EXPECT_EQ(RunsOf(SponzaMat3Guid), 0u) << "the builder never ran for it";
	EXPECT_EQ(RunsOf(MaterialGuid), 1u);
	Services.clear();
	EXPECT_FALSE(EntryOf(SponzaMat3Guid).has_value()) << "nothing recorded for it";
	EXPECT_TRUE(EntryOf(MaterialGuid).has_value());
}

// The key (decisions 13, 49; §7.3): the frt.Material Schema input a build records hashes the type's cook schema,
// DefaultsHash and layout, the KeyBlob holds the Material row's GUID, and the Upstream input holds the base's output hash;
// the DDC Key is ComputeKey(StaticKey, inputs), so a changed DefaultsHash, row GUID or base output changes it. A file the
// build does not read leaves it as it was.
TEST_F(MaterialBuildServiceTest, TheKeyFollowsTheSchemaInputTheRowsGuidAndTheBasesOutputAndNotAnUnrelatedFile)
{
	WriteChain();
	StartRegistry();
	const SAssetId64 b = IdOfGuid(BaseGuid);
	const SAssetId64 c = IdOfGuid(MaterialGuid);
	std::vector<uint8> bHeader;
	{
		CBuildService& service = MakeService();
		ASSERT_EQ(Build(service, b), EEnsureResult::Ready) << Failure(service, b).CStr();
		ASSERT_EQ(Build(service, c), EEnsureResult::Ready) << Failure(service, c).CStr();
		bHeader = HeaderOf(b);
		Services.clear();
	}
	const std::optional<SBuildStateEntry> entry = EntryOf(MaterialGuid);
	ASSERT_TRUE(entry.has_value());
	EXPECT_EQ(entry->Key, CDerivedDataCache::ComputeKey(entry->StaticKey, entry->Inputs));
	EXPECT_TRUE(InputsOfKind(*entry, "File").empty());
	EXPECT_TRUE(InputsOfKind(*entry, "Path").empty());

	// The Schema input: frt.Material's cook schema, defaults and layout (BuildService.cpp HashSchemaInput).
	const std::vector<SDdcInput> schema = InputsOfKind(*entry, "Schema");
	ASSERT_EQ(schema.size(), 1u);
	EXPECT_EQ(schema[0].Name, FStringView("frt.Material"));
	const auto hashSchema = [] (reflect::SSchemaRecord Record)
	{
		hash::CContentHasher hasher;
		hasher.Update(std::span<const uint8>(Record.SchemaHashCook.Bytes));
		hasher.Update(std::span<const uint8>(Record.DefaultsHash.Bytes));
		hasher.Update(std::span<const uint8>(Record.LayoutHash.Bytes));
		return hasher.Finalize();
	};
	reflect::SSchemaRecord record = reflect::CTypeRegistry::Get().Get(MaterialType())->Schema;
	EXPECT_EQ(schema[0].Hash, hashSchema(record));
	record.DefaultsHash.Bytes[0] ^= 0x01u;
	std::vector<SDdcInput> otherDefaults = entry->Inputs;
	for (SDdcInput& input : otherDefaults)
	{
		input.Hash = input.Kind == "Schema" ? hashSchema(record) : input.Hash;
	}
	EXPECT_NE(CDerivedDataCache::ComputeKey(entry->StaticKey, otherDefaults), entry->Key)
		<< "another DefaultsHash, another Key";

	// The Upstream input: B's Header, by its content hash.
	const std::vector<SDdcInput> upstream = InputsOfKind(*entry, "Upstream");
	ASSERT_EQ(upstream.size(), 1u);
	EXPECT_EQ(upstream[0].Name, FString::Format("{:016x}/Header", b.Value));
	EXPECT_EQ(upstream[0].Hash, hash::HashContent(bHeader));
	EXPECT_EQ(upstream[0].Size, bHeader.size());
	std::vector<SDdcInput> otherBase = entry->Inputs;
	for (SDdcInput& input : otherBase)
	{
		input.Hash = input.Kind == "Upstream" ? hash::HashContent(TextBytes("another base output")) : input.Hash;
	}
	EXPECT_NE(CDerivedDataCache::ComputeKey(entry->StaticKey, otherBase), entry->Key)
		<< "another base output, another Key";

	// The KeyBlob: the Material row's GUID as its Version field (KeyWriter's encoding, as MaterialKeyGolden spells it).
	{
		CBuildStateLog log;
		ASSERT_TRUE(log.Open(GetBuildStatePath(ProjectDir())));
		const std::optional<std::vector<uint8>> blob = log.FindKeyBlob(entry->StaticKey);
		ASSERT_TRUE(blob.has_value());
		EXPECT_EQ(MakeStaticKey(*blob), entry->StaticKey);
		const SBuilderInfo* const row = FindBuilder(MaterialBuilderName);
		ASSERT_NE(row, nullptr);
		std::vector<uint8> field = TextBytes("\x02\x07Version");
		field.insert(field.end(), std::begin(row->Version.Bytes), std::end(row->Version.Bytes));
		const auto at = std::search(blob->begin(), blob->end(), field.begin(), field.end());
		ASSERT_NE(at, blob->end()) << "the KeyBlob holds Version = the Material row's GUID";
		std::vector<uint8> otherGuid = *blob;
		otherGuid[static_cast<size_t>(at - blob->begin()) + field.size() - 1u] ^= 0x01u;
		EXPECT_NE(MakeStaticKey(otherGuid), entry->StaticKey)
			<< "another row GUID, another StaticKey and so another Key";
		log.Close();
	}

	// A file the build does not read: C's Key stays.
	WriteContent("Матеріали/Unrelated.bin", TextBytes("unrelated"));
	Rescan("/Project/Матеріали/Unrelated.bin");
	ResetRuns();
	CBuildService& again = MakeService();
	ASSERT_EQ(Build(again, c), EEnsureResult::Ready) << Failure(again, c).CStr();
	EXPECT_EQ(EntryOf(MaterialGuid)->Key, entry->Key);
	EXPECT_EQ(RunsOf(MaterialGuid), 0u)
		<< "a main-thread state hit: its Upstream input judged current from B's entry (M9a decision 12)";
}

// Facet None (decision 13): one key for Win64-D3D12 and Win64-Headless, so a Headless service is served the D3D12 build
// from the DDC - a material without a base at once, and a chain's head with no output built again.
TEST_F(MaterialBuildServiceTest, AMaterialKeysAlikeForWin64D3D12AndWin64HeadlessAndSoDoesItsChain)
{
	WriteChain();
	StartRegistry();
	const SAssetId64 c = IdOfGuid(MaterialGuid);
	const SAssetId64 u = IdOfGuid(UnrelatedGuid);
	SServiceOptions d3d12;
	d3d12.bState = false;
	CBuildService& client = MakeService(d3d12);
	ASSERT_EQ(Build(client, u), EEnsureResult::Ready) << Failure(client, u).CStr();
	ASSERT_EQ(Build(client, c), EEnsureResult::Ready) << Failure(client, c).CStr();
	EXPECT_EQ(client.FindStep(u)->Target, FString()) << "facet None: no target part in the step";

	SServiceOptions headless = d3d12;
	headless.Target = ETarget::Win64_Headless;
	ResetRuns();
	CBuildService& server = MakeService(headless);
	ASSERT_EQ(Build(server, u), EEnsureResult::Ready) << Failure(server, u).CStr();
	EXPECT_EQ(server.GetCounters().DdcHits, 1u) << "Win64-D3D12's output serves Win64-Headless";
	EXPECT_EQ(server.GetCounters().Builds, 0u);
	EXPECT_EQ(server.GetLocations(u), client.GetLocations(u));
	ASSERT_EQ(Build(server, c), EEnsureResult::Ready) << Failure(server, c).CStr();
	EXPECT_EQ(server.GetLocations(c), client.GetLocations(c));
	EXPECT_EQ(RunsOf(MaterialGuid), 1u) << "NeedInputs once; then a DDC hit";
	EXPECT_EQ(RunsOf(BaseGuid), 1u);
	EXPECT_EQ(RunsOf(RootGuid), 0u);
	EXPECT_EQ(RunsOf(UnrelatedGuid), 0u);
}
