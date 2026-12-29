// Materials and pictures whose names moved in their model's file (AssetManager-Design §4.3, §7.2: `SubAssets.Renamed`): a glTF
// model whose every material is one flat colour, in the factor and in an embedded picture of its own, over the real registry and
// build service (CModelProjectTest; a DDC of the test's own). Invariants:
// - the renames of one meta are one map from the file's labels: their order means nothing, names that moved on (A is B now, and
//   B is C) or changed places leave each sub-asset the id it had, and the build says no warning (OrderSubAssetRenames);
// - whatever its material is called now, the model draws it by its kept id, that id builds to its own colour, its slot names its
//   own picture and that picture's texture has its own texels: no builder makes an id from a label;
// - a document based on a renamed material builds by the older label (its id) and by the label of now (the alias index);
// - a rename builds again what asked for the label, and nothing that did not.
// Seen failing: see the cases. Dev builds only (the build service is a dev tool); every wait bounded.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <initializer_list>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "Assets/Builders/ModelBuildTestSupport.h"
#include "Assets/DccFixtures.h"

#include "Assets/AssetId.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/MeshTypes.h"
#include "Assets/Types/TextureTypes.h"
#include "BuildConfig.h"
#include "Graphics/Render/MaterialData.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::models;


namespace
{
using Renames_D = std::vector<std::pair<FString, FString>>;

Renames_D MakeRenames (std::initializer_list<std::pair<const char*, const char*>> Entries)
{
	Renames_D renames;
	for (const auto& [label, older] : Entries)
	{
		renames.emplace_back(FString(label), FString(older));
	}
	return renames;
}

// Each label's id after the entries ran one after another over Labels, by the rule of OrderSubAssetRenames' two callers: the
// label takes the older one's id unless another has it, and "row:<key>" finds a row that has its key's own id. A label
// without a ':' is a row's key.
std::vector<uint64> Apply (const std::vector<FString>& Labels, const Renames_D& Ordered)
{
	std::vector<uint64> ids;
	for (const FString& label : Labels)
	{
		ids.push_back(MakeSubId(label.View().Contains(':') ? label : FString::Format("row:{}", label)));
	}
	for (const auto& [label, older] : Ordered)
	{
		for (size_t i = 0u; i < Labels.size(); ++i)
		{
			const bool bRow = Labels[i].View() != label.View() && label == FString::Format("row:{}", Labels[i])
				&& ids[i] == MakeSubId(label);
			const uint64 kept = MakeSubId(older);
			if ((Labels[i] == label || bRow) && std::find(ids.begin(), ids.end(), kept) == ids.end())
			{
				ids[i] = kept;
				break;
			}
		}
	}
	return ids;
}

// The order that OrderSubAssetRenames gives, by a walk that looks each label up among all those before it.
Renames_D OrderByLooking (const Renames_D& Renames)
{
	std::map<FString, FString> olderOf(Renames.begin(), Renames.end());
	std::set<FString> olders;
	for (const auto& [label, older] : Renames)
	{
		olders.insert(older);
	}
	if (olderOf.size() == Renames.size() && olders.size() == Renames.size()
		&& std::none_of(olders.begin(), olders.end(), [&] (const FString& Older) { return olderOf.contains(Older); }))
	{
		return Renames;
	}
	Renames_D ordered;
	std::set<FString> done;
	for (const auto& [first, itsOlder] : olderOf)
	{
		std::vector<FString> chain;
		std::optional<FString> aside;
		for (FString label = first; olderOf.contains(label) && !done.contains(label); label = olderOf.at(label))
		{
			if (std::find(chain.begin(), chain.end(), label) != chain.end())
			{
				if (olderOf.at(label) != label)
				{
					aside = label;
					ordered.emplace_back(label, "\x1F" + label);
				}
				break;
			}
			chain.push_back(label);
		}
		for (auto label = chain.rbegin(); label != chain.rend(); ++label)
		{
			FStringView key = *label;
			if (aside == *label)
			{
				(void)key.RemoveFromStart("row:");
			}
			ordered.emplace_back(FString(key), olderOf.at(*label));
			done.insert(*label);
		}
	}
	return ordered;
}
}


// Entries that have nothing to do with one another are left as they were written: they are a key input of tables that exist.
TEST(SubAssetRenameOrderTest, IndependentRenamesStayAsTheyAreWritten)
{
	const Renames_D renames = MakeRenames({ { "row:Щит", "row:Старий" }, { "row:Bow", "row:Arrow" }, { "A", "A0" } });
	EXPECT_EQ(OrderSubAssetRenames(renames), renames);
	EXPECT_TRUE(OrderSubAssetRenames({}).empty());
}

// Every order of the entries of a chain, a swap, a circle of three and all of them at once gives each label the id it names.
// (Fails when the entries are applied as they come: a chain in half its orders, a swap and a circle in all.)
TEST(SubAssetRenameOrderTest, EveryOrderOfAChainASwapAndACircleGivesEachLabelTheIdItNames)
{
	const std::vector<FString> labels {
		FString("m:B"), FString("m:C"), FString("m:D"), FString("m:X"), FString("m:Y"), FString("m:P"), FString("m:Q"),
		FString("m:R")
	};
	Renames_D renames = MakeRenames({
		{ "m:B", "m:A" }, { "m:C", "m:B" }, { "m:D", "m:C" }, { "m:X", "m:Y" }, { "m:Y", "m:X" }, { "m:P", "m:Q" },
		{ "m:Q", "m:R" }, { "m:R", "m:P" }
	});
	std::vector<uint64> expected;
	for (const char* older : { "m:A", "m:B", "m:C", "m:Y", "m:X", "m:Q", "m:R", "m:P" })
	{
		expected.push_back(MakeSubId(older));
	}
	std::sort(renames.begin(), renames.end());
	uint32 orders = 0u;
	do
	{
		ASSERT_EQ(Apply(labels, OrderSubAssetRenames(renames)), expected) << "order " << orders;
		++orders;
	}
	while (std::next_permutation(renames.begin(), renames.end()));
	EXPECT_EQ(orders, 40320u);
}

// A row is found by "row:<key>" only while it has its key's own id, so a row that stepped aside takes its id by its plain key.
TEST(SubAssetRenameOrderTest, RowsThatChangedPlacesTakeEachOthersIds)
{
	const std::vector<FString> labels { FString("Gold"), FString("Silver"), FString("Tin") };
	const Renames_D swap = MakeRenames({ { "row:Gold", "row:Silver" }, { "row:Silver", "row:Gold" } });
	EXPECT_EQ(
		Apply(labels, OrderSubAssetRenames(swap)),
		(std::vector<uint64> { MakeSubId("row:Silver"), MakeSubId("row:Gold"), MakeSubId("row:Tin") }));
}

// Two that claim one older label, and a label that names itself: the first in byte order has it, and nobody steps aside.
TEST(SubAssetRenameOrderTest, OfTwoThatNameOneOlderLabelTheFirstInByteOrderHasIt)
{
	const std::vector<FString> labels { FString("m:A"), FString("m:B"), FString("m:C") };
	const std::vector<uint64> expected { MakeSubId("m:Z"), MakeSubId("m:B"), MakeSubId("m:C") };
	EXPECT_EQ(
		Apply(labels, OrderSubAssetRenames(MakeRenames({ { "m:B", "m:Z" }, { "m:A", "m:Z" }, { "m:C", "m:C" } }))),
		expected);
	EXPECT_EQ(
		Apply(labels, OrderSubAssetRenames(MakeRenames({ { "m:C", "m:C" }, { "m:A", "m:Z" }, { "m:B", "m:Z" } }))),
		expected);
	const Renames_D itself = MakeRenames({ { "m:C", "m:C" } });
	EXPECT_EQ(OrderSubAssetRenames(itself), itself);
}

// The order is a key input of tables that exist, so it is the same to the last entry however the walk finds a circle: over
// chains, circles, labels that name themselves, two that claim one, and entries for one label, all by chance.
// (Fails when a circle is found one label too early or too late, or the label that steps aside is another one of it.)
TEST(SubAssetRenameOrderTest, TheOrderOfRandomChainsAndCirclesIsThatOfTheSimpleWalk)
{
	std::mt19937 random(20261228u);
	uint32 circles = 0u;
	uint32 independent = 0u;
	for (uint32 round = 0u; round < 4000u; ++round)
	{
		const uint32 labels = 1u + random() % 24u;
		const uint32 entries = random() % (labels + 4u);
		const auto pick = [&]
		{
			const uint32 label = random() % labels;
			return FString::Format("{}{}", label % 3u == 0u ? "row:" : label % 3u == 1u ? "m:" : "", label);
		};
		Renames_D renames;
		for (uint32 i = 0u; i < entries; ++i)
		{
			FString label = pick();
			renames.emplace_back(std::move(label), pick());
		}
		const Renames_D expected = OrderByLooking(renames);
		ASSERT_EQ(OrderSubAssetRenames(renames), expected) << "round " << round;
		circles += std::any_of(
			expected.begin(), expected.end(),
			[] (const std::pair<FString, FString>& Entry) { return Entry.second.StartsWith("\x1F"); })
			? 1u
			: 0u;
		independent += expected == renames ? 1u : 0u;
	}
	EXPECT_GT(circles, 400u);
	EXPECT_GT(independent, 100u);
}

// A meta that somebody made, or that a tool did, may be one chain whose first label in byte order is the farthest from its
// end: it is walked in one go. The time is far from what it takes, and far below that of a walk that looks each label up
// among all those before it, in a Debug build too, whose containers are ten times slower.
TEST(SubAssetRenameOrderTest, ALongChainInOneMetaIsOrderedAtOnce)
{
	constexpr uint32 kEntries = 60000u;
	constexpr double kMaxSeconds = FRT_BUILD_DEBUG ? 15.0 : 2.0;
	Renames_D renames;
	for (uint32 i = 0u; i < kEntries; ++i)
	{
		renames.emplace_back(FString::Format("material:{:06}", i), FString::Format("material:{:06}", i + 1u));
	}
	const auto began = std::chrono::steady_clock::now();
	const Renames_D ordered = OrderSubAssetRenames(renames);
	const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
	std::printf("[ %u entries, %.3f s ]\n", kEntries, seconds);
	EXPECT_LT(seconds, kMaxSeconds);
	std::reverse(renames.begin(), renames.end());
	EXPECT_TRUE(ordered == renames) << "the label that nobody else names comes last";
}


#if FRT_WITH_DEV_TOOLS
namespace
{
constexpr FStringLiteral kModelRelative = "Модель/Герб.gltf";
constexpr FStringLiteral kModelPath = "/Project/Модель/Герб.gltf";
constexpr FStringLiteral kModelGuid = "7c1e5a90b3d24f68a1c0e9d8b7a65432";
constexpr uint32 kPictureSide = 4u;

using Colour_D = std::array<uint8, 3>;
constexpr Colour_D kRed = { 200u, 10u, 20u };
constexpr Colour_D kGreen = { 15u, 180u, 25u };
constexpr Colour_D kBlue = { 30u, 35u, 220u };


/**
 * A material of the model as its file has it now: its name, its picture's name and their colour, which is what tells it from
 * the others whatever it is called; and the names whose ids the two keep.
 */
struct Painted_D
{
	FStringView Material;
	FStringView Picture;
	Colour_D Paint;
	FStringView KeptMaterial;
	FStringView KeptPicture;
};


FString ToBase64 (std::span<const uint8> Bytes)
{
	static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	FString text;
	for (size_t i = 0u; i < Bytes.size(); i += 3u)
	{
		const uint32 b1 = i + 1u < Bytes.size() ? Bytes[i + 1u] : 0u;
		const uint32 b2 = i + 2u < Bytes.size() ? Bytes[i + 2u] : 0u;
		const uint32 triple = (static_cast<uint32>(Bytes[i]) << 16u) | (b1 << 8u) | b2;
		text += kAlphabet[(triple >> 18u) & 63u];
		text += kAlphabet[(triple >> 12u) & 63u];
		text += i + 1u < Bytes.size() ? kAlphabet[(triple >> 6u) & 63u] : '=';
		text += i + 2u < Bytes.size() ? kAlphabet[triple & 63u] : '=';
	}
	return text;
}


// NOLINTNEXTLINE(naming): TEST_F names the suite by the fixture
class RenamedMaterialTest : public CModelProjectTest
{
protected:
	// The model with Parts' materials, each drawn by a quad of its own, and Renamed's entries (label, older label) in its meta.
	void WriteParts (
		std::span<const Painted_D> Parts,
		std::initializer_list<std::pair<const char*, const char*>> Renamed = {})
	{
		SGltfDesc desc;
		for (const Painted_D& part : Parts)
		{
			std::vector<uint8> texels;
			for (uint32 i = 0u; i < kPictureSide * kPictureSide; ++i)
			{
				texels.insert(texels.end(), { part.Paint[0], part.Paint[1], part.Paint[2], 255u });
			}
			SGltfMaterialDesc& material = desc.Materials.emplace_back();
			material.Name = FString(part.Material);
			for (uint32 channel = 0u; channel < 3u; ++channel)
			{
				material.BaseColor[channel] = static_cast<float>(part.Paint[channel]) / 256.0f;
			}
			// The writer has no field for an image's name: it goes behind the URI.
			material.BaseColorUri = FString::Format(
				"data:image/png;base64,{}\",\"name\":\"{}", ToBase64(test::MakePng(kPictureSide, kPictureSide, texels)),
				part.Picture);
			const auto index = static_cast<int32>(desc.Materials.size() - 1u);
			desc.Meshes.push_back({ MakeQuad(static_cast<float>(index) * 2.0f, 1.0f, index) });
		}
		WriteGltf(kModelRelative, desc);
		FString rest;
		for (const auto& [label, older] : Renamed)
		{
			rest.AppendFormat("    \"{}\": \"{}\"\n", label, older);
		}
		WriteMeta(
			kModelRelative, kModelGuid,
			rest.IsEmpty() ? FStringView() : FString::Format("SubAssets:\n  Renamed:\n{}", rest).View());
	}

	// A material document based on the model's sub-asset Label, of its own but a roughness of 0.25.
	void WriteBased (FStringView Relative, FStringView Guid, FStringView Label)
	{
		WriteContent(
			Relative,
			FString::Format(
				"$type: frt.Material\n$version: 4\nbase: {{ $asset: {}, sub: \"{}\" }}\nroughness: 0.25\n", kModelGuid,
				Label).View());
		WriteMeta(Relative, Guid);
	}

	static SAssetId64 SubId64 (FStringView KeptLabel)
	{
		return MakeAssetId64(SAssetId { *SGuid::Parse(kModelGuid), MakeSubId(KeptLabel) });
	}

	// The label that the sub-asset Id has now. (Not found by a path: "file#label" leads to the id that the label hashes to.)
	FString LabelOf (SAssetId64 Id) const
	{
		const std::optional<SRecordId> record = Registry->Live().Find(Id);
		SAssetData data;
		return record && Registry->Live().GetRecord(*record, data) ? FString(data.Name) : FString("(no record)");
	}

	void ExpectNoRenameWarning () const
	{
		Registry->Live().ForEachProblem([] (FStringView Subject, EProblemSource, const SDiagnostic& Diagnostic)
		{
			EXPECT_FALSE(Diagnostic.Message.View().Contains("SubAssets.Renamed"))
				<< FString(Subject).CStr() << ": " << Diagnostic.Message.CStr();
		});
	}

	// The material of Id built: its data, and in OutImports what it imports.
	graphics::SMaterialData BuildMaterial (
		CBuildService& Service,
		SAssetId64 Id,
		std::vector<SCookedImport>& OutImports)
	{
		graphics::SMaterialData data;
		FString failure;
		EXPECT_EQ(Build(Service, Id, &failure), EEnsureResult::Ready) << failure.CStr();
		const std::vector<std::vector<uint8>> values = ValuesOf(Service, Id);
		SCookedDataView view;
		if (values.empty() || !ReadCookedDataChunk(values[0], view) || view.Payload.size() < 8u)
		{
			ADD_FAILURE() << "no cooked material";
			return data;
		}
		std::vector<SAssetId64> ids;
		for (uint32 i = 0u; i < view.ImportCount; ++i)
		{
			OutImports.push_back(view.GetImport(i));
			ids.push_back(SAssetId64 { i + 1u });
		}
		const reflect::TypeId type = reflect::CTypeRegistry::Get().Find("frt.Material").Type;
		const std::span<const uint8> stream = view.Payload.subspan(8u);
		EXPECT_EQ(reflect::ReadCooked(type, stream, &data, ids), stream.size());
		return data;
	}

	// The first texel of the texture Id's mip 0.
	Colour_D BuildTexel (CBuildService& Service, SAssetId64 Id)
	{
		FString failure;
		EXPECT_EQ(Build(Service, Id, &failure), EEnsureResult::Ready) << failure.CStr();
		const std::vector<std::vector<uint8>> values = ValuesOf(Service, Id);
		SCookedTexture header;
		STexturePlan plan;
		std::vector<uint8> mip0;
		if (values.empty() || !ReadCookedTextureHeader(values[0], header, failure)
			|| !PlanTextureChunks(header.Width, header.Height, header.GetMipCount(), plan))
		{
			ADD_FAILURE() << "no cooked texture: " << failure.CStr();
			return {};
		}
		const std::vector<std::span<const uint8>> bulk(values.begin() + 1, values.end());
		if (!ReadTextureMipTight(plan, 0u, bulk, mip0) || mip0.size() < 4u)
		{
			ADD_FAILURE() << "no mip 0";
			return {};
		}
		return Colour_D { mip0[0], mip0[1], mip0[2] };
	}

	/**
	 * What the model draws, from the model's import table down to the texels: part i's material by the id it keeps, that id's
	 * material in part i's colour, its slot naming the picture by the id that one keeps, and the picture's own texels.
	 */
	void ExpectOwnPictures (CBuildService& Service, std::span<const Painted_D> Parts)
	{
		FString failure;
		const SAssetId64 modelId = IdOf(kModelPath);
		ASSERT_EQ(Build(Service, modelId, &failure), EEnsureResult::Ready) << failure.CStr();
		const std::vector<std::vector<uint8>> values = ValuesOf(Service, modelId);
		SCookedModel model;
		ASSERT_TRUE(!values.empty() && ReadCookedModel(values[0], model, failure)) << failure.CStr();
		ASSERT_GE(model.MaterialImports.size(), Parts.size());
		for (size_t i = 0u; i < Parts.size(); ++i)
		{
			const Painted_D& part = Parts[i];
			SCOPED_TRACE(FString::Format("{} (was {})", part.Material, part.KeptMaterial).CStr());
			const FString kept = FString::Format("material:{}", part.KeptMaterial);
			const FString keptPicture = FString::Format("image:{}", part.KeptPicture);
			EXPECT_EQ(model.Imports[model.MaterialImports[i]], (SCookedImport { SGuid {}, MakeSubId(kept) }))
				<< "the model draws it by the id it keeps";
			EXPECT_EQ(LabelOf(SubId64(kept)), FString::Format("material:{}", part.Material))
				<< "as the registry has it";

			std::vector<SCookedImport> imports;
			const graphics::SMaterialData data = BuildMaterial(Service, SubId64(kept), imports);
			EXPECT_EQ(data.Albedo.Color.R, static_cast<float>(part.Paint[0]) / 256.0f);
			EXPECT_EQ(data.Albedo.Color.G, static_cast<float>(part.Paint[1]) / 256.0f);
			EXPECT_EQ(data.Albedo.Color.B, static_cast<float>(part.Paint[2]) / 256.0f);
			EXPECT_EQ(imports, (std::vector<SCookedImport> { SCookedImport { SGuid {}, MakeSubId(keptPicture) } }))
				<< "its slot names its own picture by the id that keeps";
			EXPECT_EQ(BuildTexel(Service, SubId64(keptPicture)), part.Paint);
		}
	}
};
}


// One rename of a material and its picture. (Fails when the Material builder looks for a material whose label hashes to its id:
// no material has one any more; and when the Model builder writes the hash of the label: an id no record has.)
TEST_F(RenamedMaterialTest, OnceRenamedAMaterialKeepsItsIdAndItsPicture)
{
	const Painted_D before[] = {
		{ "Body", "Skin", kRed, "Body", "Skin" },
		{ "Glass", "Pane", kGreen, "Glass", "Pane" }
	};
	WriteParts(before);
	StartRegistry();
	ExpectOwnPictures(MakeService(), before);
	EndServices();

	const Painted_D after[] = {
		{ "Hull", "Paint", kRed, "Body", "Skin" },
		{ "Glass", "Pane", kGreen, "Glass", "Pane" }
	};
	WriteParts(after, { { "material:Hull", "material:Body" }, { "image:Paint", "image:Skin" } });
	Rescan({ "/Project/Модель" });
	ExpectNoRenameWarning();
	ExpectOwnPictures(MakeService(), after);
}

// A second rename of the same material: the meta names the label it was first known by, and the one between is nobody's.
TEST_F(RenamedMaterialTest, TwiceRenamedAMaterialKeepsItsFirstId)
{
	const Painted_D first[] = {
		{ "Hull", "Paint", kRed, "Body", "Skin" },
		{ "Glass", "Pane", kGreen, "Glass", "Pane" }
	};
	WriteParts(first, { { "material:Hull", "material:Body" }, { "image:Paint", "image:Skin" } });
	StartRegistry();
	ExpectOwnPictures(MakeService(), first);
	EndServices();

	const Painted_D second[] = {
		{ "Shell", "Coat", kRed, "Body", "Skin" },
		{ "Glass", "Pane", kGreen, "Glass", "Pane" }
	};
	WriteParts(second, { { "material:Shell", "material:Body" }, { "image:Coat", "image:Skin" } });
	Rescan({ "/Project/Модель" });
	ExpectNoRenameWarning();
	ExpectOwnPictures(MakeService(), second);
}

// Names that moved on: A is B now, and what was B is C. Both orders of the entries. (Fails when the renames apply one after the
// other as they are written, for the order that names C first: B still has the id that C is to keep; and when the Material
// builder hashes labels: the id of `material:B` is C's, and the label B is A's.)
TEST_F(RenamedMaterialTest, AChainOfNamesLeavesEachMaterialItsOwnPictureInEitherOrder)
{
	const Painted_D moved[] = {
		{ "B", "Bp", kRed, "A", "Ap" },
		{ "C", "Cp", kGreen, "B", "Bp" },
		{ "D", "Dp", kBlue, "D", "Dp" }
	};
	WriteParts(
		moved,
		{
			{ "material:C", "material:B" },
			{ "material:B", "material:A" },
			{ "image:Cp", "image:Bp" },
			{ "image:Bp", "image:Ap" }
		});
	StartRegistry();
	ExpectNoRenameWarning();
	ExpectOwnPictures(MakeService(), moved);
	EndServices();

	WriteParts(
		moved,
		{
			{ "image:Bp", "image:Ap" },
			{ "image:Cp", "image:Bp" },
			{ "material:B", "material:A" },
			{ "material:C", "material:B" }
		});
	Rescan({ "/Project/Модель" });
	ExpectNoRenameWarning();
	CBuildService& service = MakeService();
	ExpectOwnPictures(service, moved);
	EXPECT_EQ(service.GetCounters().Builds, 0u) << "the order of the entries is no input of anything";
}

// Two materials, and their pictures, that changed names with each other. (Fails when the renames apply one after the other,
// whatever their order: each wants an id that the other still has.)
TEST_F(RenamedMaterialTest, ASwapOfTwoNamesLeavesEachMaterialItsOwnPicture)
{
	const Painted_D before[] = { { "Left", "Lp", kRed, "Left", "Lp" }, { "Right", "Rp", kGreen, "Right", "Rp" } };
	WriteParts(before);
	StartRegistry();
	ExpectOwnPictures(MakeService(), before);
	EndServices();

	const Painted_D after[] = { { "Right", "Rp", kRed, "Left", "Lp" }, { "Left", "Lp", kGreen, "Right", "Rp" } };
	WriteParts(
		after,
		{
			{ "material:Right", "material:Left" }, { "material:Left", "material:Right" }, { "image:Rp", "image:Lp" },
			{ "image:Lp", "image:Rp" }
		});
	Rescan({ "/Project/Модель" });
	ExpectNoRenameWarning();
	ExpectOwnPictures(MakeService(), after);
}

// Documents based on a renamed material: the label a document was written with gives the id the material keeps, and the label of
// now leads there through the alias index. A rename of the picture reaches them through the base alone. (Fails, as the base's
// own build does, when the Material builder hashes labels.)
TEST_F(RenamedMaterialTest, ADocumentBasedOnARenamedMaterialBuildsByEitherLabel)
{
	const Painted_D parts[] = {
		{ "Hull", "Paint", kRed, "Body", "Skin" },
		{ "Glass", "Pane", kGreen, "Glass", "Pane" }
	};
	WriteParts(parts, { { "material:Hull", "material:Body" }, { "image:Paint", "image:Skin" } });
	constexpr FStringLiteral older = "Матеріали/За старою назвою.frt";
	constexpr FStringLiteral current = "Матеріали/За новою назвою.frt";
	WriteBased(older, "0d9c8b7a6f5e4d3c2b1a09f8e7d6c5b4", "material:Body");
	WriteBased(current, "1e2d3c4b5a69788796a5b4c3d2e1f0a9", "material:Hull");
	StartRegistry();
	CBuildService& service = MakeService();
	for (const FStringView document : { older.View(), current.View() })
	{
		SCOPED_TRACE(FString(document).CStr());
		std::vector<SCookedImport> imports;
		const graphics::SMaterialData data =
			BuildMaterial(service, IdOf(FString::Format("/Project/{}", document).View()), imports);
		EXPECT_EQ(data.Albedo.Color.R, static_cast<float>(kRed[0]) / 256.0f) << "from the base";
		EXPECT_EQ(data.Roughness, 0.25f) << "its own";
		EXPECT_EQ(
			imports,
			(std::vector<SCookedImport> { SCookedImport { *SGuid::Parse(kModelGuid), MakeSubId("image:Skin") } }));
	}
}

// A base that no record answers to fails its document, and the failure holds over a start; the rename that makes the label the
// material's ends it. (Fails when the recorded failure does not hold the alias index's answer: it would stand until a Retry.)
TEST_F(RenamedMaterialTest, ADocumentWhoseBaseNothingAnswersToBuildsOnceARenameAnswers)
{
	const Painted_D before[] = { { "Body", "Skin", kRed, "Body", "Skin" } };
	WriteParts(before);
	constexpr FStringLiteral document = "Матеріали/Завчасний.frt";
	WriteBased(document, "1e2d3c4b5a69788796a5b4c3d2e1f0a9", "material:Hull");
	StartRegistry();
	const SAssetId64 id = IdOf(FString::Format("/Project/{}", document).View());
	FString failure;
	EXPECT_EQ(Build(MakeService(), id, &failure), EEnsureResult::Failed);
	EXPECT_TRUE(failure.View().Contains("names no sub-asset material:Hull")) << failure.CStr();
	EndServices();
	{
		CBuildService& service = MakeService();
		EXPECT_EQ(Build(service, id, &failure), EEnsureResult::Failed);
		EXPECT_EQ(service.GetCounters().Builds, 0u) << "nothing changed: the failure is the recorded one";
		EndServices();
	}

	const Painted_D after[] = { { "Hull", "Skin", kRed, "Body", "Skin" } };
	WriteParts(after, { { "material:Hull", "material:Body" } });
	Rescan({ "/Project/Модель" });
	EXPECT_EQ(Build(MakeService(), id, &failure), EEnsureResult::Ready) << failure.CStr();
}

// What a rename builds again: the steps that asked for a label whose id moved. The picture of the other material stands.
TEST_F(RenamedMaterialTest, ARenameBuildsNothingThatDidNotAskForTheLabel)
{
	const Painted_D parts[] = {
		{ "Hull", "Paint", kRed, "Hull", "Paint" },
		{ "Glass", "Pane", kGreen, "Glass", "Pane" }
	};
	WriteParts(parts);
	StartRegistry();
	ExpectOwnPictures(MakeService(), parts);
	EndServices();

	// The file as it was; its meta alone says now that Hull was Body once.
	const Painted_D kept[] = {
		{ "Hull", "Paint", kRed, "Body", "Paint" },
		{ "Glass", "Pane", kGreen, "Glass", "Pane" }
	};
	WriteParts(kept, { { "material:Hull", "material:Body" } });
	Rescan({ "/Project/Модель" });
	CBuildService& service = MakeService();
	ExpectOwnPictures(service, kept);
	EXPECT_EQ(service.GetCounters().Translated, 0u);
	EXPECT_EQ(service.GetCounters().Builds, 1u) << "the model, whose import moved";
	EXPECT_EQ(service.GetCounters().DdcHits, 1u) << "Hull under the id it has now: the same bytes";
}
#endif
