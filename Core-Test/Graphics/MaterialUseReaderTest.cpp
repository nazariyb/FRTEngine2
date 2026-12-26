// The material-use recordings' reader and format (Graphics/Render/MaterialUseReader.h; AssetManager-Design §14 intro,
// §14.1, §14.3; M7 decision 9; M9a decision 40). The engines of M7 and M8 wrote them; every later one reads them for its
// migrations. Invariants:
// - the default is the canonical flow map of the 18 authored fields only, and its hash is XXH3-64 of that text; a payload's
//   default (an SMaterial) formats through ToMaterialFields to the text and hash version 9 recorded (SMaterial{}'s is
//   a386840526b34507);
// - the one reader takes back what the format's writer writes: every recorded use of both committed goldens is written back
//   byte for byte, and MakeRecordedDefault gives the 18 fields its recorded text says, bit for bit; paths that need quotes,
//   and an absolute path outside every mount, read back as written; a malformed recording is refused naming the line at
//   fault.
// The reader is a dev tool: Release skips every case.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <bit>
#include <filesystem>
#include <optional>
#include <vector>

#include "Containers/String.h"
#include "EnginePaths.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialFields.h"
#include "Graphics/Render/MaterialUseReader.h"
#include "Platform/Platform.h"

#if FRT_WITH_DEV_TOOLS
#include "Assets/AssetId.h"
#include "Hash/StableHash.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"
#endif

using namespace frt;
using namespace frt::graphics;


#if FRT_WITH_DEV_TOOLS
namespace
{
// SMaterial{}'s recorded default (every standalone call of the templates passes it), and its XXH3-64.
constexpr FStringLiteral EmptyDefaultText =
	"{ albedo: { color: [ 1, 1, 1, 1 ], texture: \"\" }, metallic: 0, roughness: 1, "
	"emissive: { color: [ 0, 0, 0, 1 ], intensity: 0, texture: \"\" }, metallicRoughnessTexture: \"\", "
	"normal: { texture: \"\", scale: 1 }, occlusion: { texture: \"\", strength: 1 }, alpha: { mode: opaque, cutoff: 0.5 }, "
	"doubleSided: false, specular: { factor: 1, ior: 1.5, transmission: 0 } }";
constexpr uint64 EmptyDefaultHash = 0xa386840526b34507ull;

// An imported default with every authored field changed, as a glTF import made one (texture strings relative to the
// material, one with a space), and members a recording leaves out: the record a v9 caller passed (SMaterialFields).
SMaterialFields MakeImportedDefault ()
{
	SMaterialFields m;
	m.Name = "Цегла";
	m.VertexShaderName = "VertexShader";
	m.PixelShaderName = "PixelShader";
	m.DiffuseAlbedo = SColor(0.5f, 0.25f, 0.1f, 0.75f);
	m.BaseColorTexturePath = "Текстури/Hero Base.png";
	m.Metallic = 1.0f;
	m.Roughness = 0.3f;
	m.MetallicRoughnessTexturePath = "mr.png";
	m.NormalTexturePath = "n.png";
	m.NormalScale = 0.8f;
	m.OcclusionTexturePath = "ao.png";
	m.OcclusionStrength = 0.6f;
	m.Emissive = SColor(1.0f, 0.5f, 0.0f, 1.0f);
	m.EmissiveIntensity = 2.5f;
	m.EmissiveTexturePath = "e.png";
	m.AlphaMode = EAlphaMode::Mask;
	m.AlphaCutoff = 0.33f;
	m.bDoubleSided = true;
	m.SpecularFactor = 0.9f;
	m.Ior = 1.45f;
	m.Transmission = 0.1f;
	return m;
}

constexpr FStringLiteral ImportedDefaultText =
	"{ albedo: { color: [ 0.5, 0.25, 0.1, 0.75 ], texture: Текстури/Hero Base.png }, "
	"metallic: 1, roughness: 0.3, emissive: { color: [ 1, 0.5, 0, 1 ], intensity: 2.5, texture: e.png }, "
	"metallicRoughnessTexture: mr.png, normal: { texture: n.png, scale: 0.8 }, occlusion: { texture: ao.png, strength: 0.6 }, "
	"alpha: { mode: mask, cutoff: 0.33 }, doubleSided: true, specular: { factor: 0.9, ior: 1.45, transmission: 0.1 } }";

// The imported default's factors as a payload: an SMaterial, which holds no texture string (its textures are ids, here
// none), and its text.
SMaterial MakeImportedMaterial ()
{
	const SMaterialFields fields = MakeImportedDefault();
	SMaterial m;
	m.Name = fields.Name;
	m.DiffuseAlbedo = fields.DiffuseAlbedo;
	m.Metallic = fields.Metallic;
	m.Roughness = fields.Roughness;
	m.NormalScale = fields.NormalScale;
	m.OcclusionStrength = fields.OcclusionStrength;
	m.Emissive = fields.Emissive;
	m.EmissiveIntensity = fields.EmissiveIntensity;
	m.AlphaMode = fields.AlphaMode;
	m.AlphaCutoff = fields.AlphaCutoff;
	m.bDoubleSided = fields.bDoubleSided;
	m.SpecularFactor = fields.SpecularFactor;
	m.Ior = fields.Ior;
	m.Transmission = fields.Transmission;
	return m;
}

constexpr FStringLiteral ImportedMaterialText =
	"{ albedo: { color: [ 0.5, 0.25, 0.1, 0.75 ], texture: \"\" }, "
	"metallic: 1, roughness: 0.3, emissive: { color: [ 1, 0.5, 0, 1 ], intensity: 2.5, texture: \"\" }, "
	"metallicRoughnessTexture: \"\", normal: { texture: \"\", scale: 0.8 }, occlusion: { texture: \"\", strength: 0.6 }, "
	"alpha: { mode: mask, cutoff: 0.33 }, doubleSided: true, specular: { factor: 0.9, ior: 1.45, transmission: 0.1 } }";

const assets::SGuid BrickGuid = *assets::SGuid::Parse("9fc0d4010bbf28b4594072e72b8655ab");
const assets::SGuid HeroGuid = *assets::SGuid::Parse("1c2d3e4f5a6b4c7d8e9f0a1b2c3d4e5f");

std::vector<SMaterialUse> ReadUses (FStringView Text)
{
	std::vector<SMaterialUse> uses;
	FString error;
	EXPECT_TRUE(ReadMaterialUses(Text, uses, error)) << error.CStr();
	return uses;
}

std::filesystem::path GoldenPath (FStringView Template)
{
	return paths::GetEngineDir() / "Core-Test" / "Assets" / "Golden" / ("MaterialUses-" + Template + ".txt").ToPath();
}

// The value of one leaf of a recorded default, read from its text independently of the reader.
float FloatAt (reflect::HDataNode Root, FStringView Path)
{
	uint64 bits = 0u;
	EXPECT_TRUE(reflect::ReadScalarAs(Root.Find(Path), reflect::EKind::Float, bits)) << Path.ToStdString();
	return std::bit_cast<float>(static_cast<uint32>(bits));
}

SColor ColorAt (reflect::HDataNode Root, FStringView Path)
{
	const reflect::HDataNode node = Root.Find(Path);
	EXPECT_EQ(node.GetCount(), 4u) << Path.ToStdString();
	SColor color;
	float* const channels[4] = { &color.R, &color.G, &color.B, &color.A };
	for (uint32 i = 0u; i < 4u; ++i)
	{
		uint64 bits = 0u;
		EXPECT_TRUE(reflect::ReadScalarAs(node.GetValue(i), reflect::EKind::Float, bits)) << Path.ToStdString();
		*channels[i] = std::bit_cast<float>(static_cast<uint32>(bits));
	}
	return color;
}

FString TextAt (reflect::HDataNode Root, FStringView Path)
{
	const std::optional<FStringView> text = Root.Find(Path).AsText();
	EXPECT_TRUE(text.has_value()) << Path.ToStdString();
	return text ? FString(*text) : FString();
}

void ExpectSameBits (float A, float B, FStringView What)
{
	EXPECT_EQ(std::bit_cast<uint32>(A), std::bit_cast<uint32>(B)) << What.ToStdString();
}

void ExpectSameBits (const SColor& A, const SColor& B, FStringView What)
{
	ExpectSameBits(A.R, B.R, What);
	ExpectSameBits(A.G, B.G, What);
	ExpectSameBits(A.B, B.B, What);
	ExpectSameBits(A.A, B.A, What);
}
}


TEST(MaterialUseReader, TheDefaultIsTheCanonicalFlowMapOfTheAuthoredFieldsAndItsHashXxh3OfThatText)
{
	FRT_TEST_MEMORY_POOL();
	EXPECT_EQ(FormatMaterialDefault(SMaterialFields {}), EmptyDefaultText);
	EXPECT_EQ(hash::Xxh3_64(EmptyDefaultText), EmptyDefaultHash);
	EXPECT_EQ(FormatMaterialDefault(MakeImportedDefault()), ImportedDefaultText);

	// What is not authored is not recorded: the name, the shader names, the raster state, the derived state.
	SMaterialFields runtime;
	runtime.Name = "Інше";
	runtime.VertexShaderName = "VS";
	runtime.PixelShaderName = "PS";
	runtime.CullMode = ELegacyCullMode::Front;
	runtime.DepthFunc = ELegacyCompareFunc::Always;
	runtime.bDepthEnable = false;
	runtime.bDepthWrite = false;
	runtime.bAlphaBlend = true;
	runtime.Flags << (EMaterialFlags::UseBaseColorTexture + true);
	EXPECT_EQ(FormatMaterialDefault(runtime), EmptyDefaultText);

	// A texture string that is not UTF-8 has no text a line could hold.
	SMaterialFields broken;
	broken.BaseColorTexturePath = "\xFF\xFE.png";
	EXPECT_TRUE(FormatMaterialDefault(broken).IsEmpty());
}

// M9a decision 40: a payload's fields come through ToMaterialFields - its factors bit for bit, its texture fields the
// catalog's names of its ids (none here: empty strings) - so SMaterial{} has the text and hash version 9 recorded for it.
TEST(MaterialUseReader, APayloadsDefaultFormatsThroughToMaterialFieldsToTheV9TextAndHash)
{
	FRT_TEST_MEMORY_POOL();
	EXPECT_EQ(FormatMaterialDefault(ToMaterialFields(SMaterial {}, nullptr)), EmptyDefaultText);
	EXPECT_EQ(hash::Xxh3_64(FormatMaterialDefault(ToMaterialFields(SMaterial {}, nullptr)).View()), EmptyDefaultHash)
		<< "SMaterial{}'s hash is v9's a386840526b34507";
	EXPECT_EQ(FormatMaterialDefault(ToMaterialFields(MakeImportedMaterial(), nullptr)), ImportedMaterialText);
}

TEST(MaterialUseReader, EveryUseOfBothGoldensWritesBackByteForByteAndGivesTheEighteenFieldsItsTextSays)
{
	FRT_TEST_MEMORY_POOL();
	uint32 checked = 0u;
	for (const FStringView name : { FStringView("Blank"), FStringView("Demo") })
	{
		const std::filesystem::path golden = GoldenPath(name);
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(golden);
		ASSERT_TRUE(bytes.has_value()) << FString::FromPath(golden).CStr();
		const FStringView text(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size()));
		const std::vector<SMaterialUse> uses = ReadUses(text);
		ASSERT_FALSE(uses.empty()) << name.ToStdString() << ": no use";
		EXPECT_EQ(FormatMaterialUses(uses), text) << name.ToStdString() << ": written back";

		for (const SMaterialUse& use : uses)
		{
			const SMaterialFields recorded = MakeRecordedDefault(use);
			const FString what = FString::Format("{} {}", name, use.MaterialPath);
			EXPECT_EQ(FormatMaterialDefault(recorded), use.Default) << what.CStr();
			EXPECT_EQ(hash::Xxh3_64(FormatMaterialDefault(recorded)), use.DefaultHash) << what.CStr();

			reflect::CDataTree tree;
			ASSERT_TRUE(reflect::ParseYaml(use.Default.View(), tree)) << what.CStr();
			const reflect::HDataNode root = tree.GetRoot();
			ExpectSameBits(recorded.DiffuseAlbedo, ColorAt(root, "albedo.color"), what.View());
			EXPECT_EQ(recorded.BaseColorTexturePath, TextAt(root, "albedo.texture")) << what.CStr();
			ExpectSameBits(recorded.Metallic, FloatAt(root, "metallic"), what.View());
			ExpectSameBits(recorded.Roughness, FloatAt(root, "roughness"), what.View());
			ExpectSameBits(recorded.Emissive, ColorAt(root, "emissive.color"), what.View());
			ExpectSameBits(recorded.EmissiveIntensity, FloatAt(root, "emissive.intensity"), what.View());
			EXPECT_EQ(recorded.EmissiveTexturePath, TextAt(root, "emissive.texture")) << what.CStr();
			EXPECT_EQ(recorded.MetallicRoughnessTexturePath, TextAt(root, "metallicRoughnessTexture")) << what.CStr();
			EXPECT_EQ(recorded.NormalTexturePath, TextAt(root, "normal.texture")) << what.CStr();
			ExpectSameBits(recorded.NormalScale, FloatAt(root, "normal.scale"), what.View());
			EXPECT_EQ(recorded.OcclusionTexturePath, TextAt(root, "occlusion.texture")) << what.CStr();
			ExpectSameBits(recorded.OcclusionStrength, FloatAt(root, "occlusion.strength"), what.View());
			EXPECT_EQ(enum_::ToString(recorded.AlphaMode), TextAt(root, "alpha.mode")) << what.CStr();
			ExpectSameBits(recorded.AlphaCutoff, FloatAt(root, "alpha.cutoff"), what.View());
			EXPECT_EQ(recorded.bDoubleSided, root.Find("doubleSided").AsBool().value_or(!recorded.bDoubleSided))
				<< what.CStr();
			ExpectSameBits(recorded.SpecularFactor, FloatAt(root, "specular.factor"), what.View());
			ExpectSameBits(recorded.Ior, FloatAt(root, "specular.ior"), what.View());
			ExpectSameBits(recorded.Transmission, FloatAt(root, "specular.transmission"), what.View());
			++checked;
		}
	}
	EXPECT_GE(checked, 37u) << "Demo's 34 uses and Blank's 3, at least";
}

TEST(MaterialUseReader, PathsThatNeedQuotesReadBackAsWritten)
{
	FRT_TEST_MEMORY_POOL();
	// In the file's order: the lines sorted by their bytes.
	std::vector<SMaterialUse> uses(2u);
	uses[0].Guid = HeroGuid;
	uses[0].MaterialPath = "/Project/Моделі/Hero#1_mat0.frtmat.yml";
	uses[0].ModelPath = "/Project/Моделі/Hero#1 Model.gltf";
	uses[0].AssimpIndex = 12u;
	uses[0].Default = EmptyDefaultText;
	uses[0].DefaultHash = EmptyDefaultHash;
	uses[1].Guid = BrickGuid;
	uses[1].MaterialPath = "/Project/a \"b\" c\\d\x01.frtmat.yml";
	uses[1].Default = EmptyDefaultText;
	uses[1].DefaultHash = EmptyDefaultHash;
	const FString text = FormatMaterialUses(uses);
	EXPECT_TRUE(text.Contains("\"/Project/a \\\"b\\\" c\\\\d\\x01.frtmat.yml\"")) << text.CStr();
	EXPECT_TRUE(
		text.Contains(" /Project/Моделі/Hero#1_mat0.frtmat.yml model:\"/Project/Моделі/Hero#1 Model.gltf\"#12 "))
		<< text.CStr();

	const std::vector<SMaterialUse> read = ReadUses(text.View());
	ASSERT_EQ(read.size(), 2u);
	for (uint32 i = 0u; i < 2u; ++i)
	{
		EXPECT_EQ(read[i].Guid, uses[i].Guid);
		EXPECT_EQ(read[i].MaterialPath, uses[i].MaterialPath);
		EXPECT_EQ(read[i].ModelPath, uses[i].ModelPath);
		EXPECT_EQ(read[i].AssimpIndex, uses[i].AssimpIndex);
	}
	EXPECT_EQ(FormatMaterialUses(read), text);

	// A material outside every mount: its absolute generic path, and no GUID.
	const FString outside = FString::Format(
		"# FRT material uses v1\n- \"C:/Поза межами/Loose.frtmat.yml\" standalone {:016x} {}\n", EmptyDefaultHash,
		EmptyDefaultText);
	const std::vector<SMaterialUse> outsideUses = ReadUses(outside.View());
	ASSERT_EQ(outsideUses.size(), 1u);
	EXPECT_FALSE(outsideUses[0].Guid.IsValid());
	EXPECT_TRUE(outsideUses[0].IsStandalone());
	EXPECT_EQ(outsideUses[0].MaterialPath, "C:/Поза межами/Loose.frtmat.yml");
	EXPECT_EQ(FormatMaterialUses(outsideUses), outside);

	// A plain model path keeps its own '#': the index follows the last one.
	const FString plain = FString::Format(
		"# FRT material uses v1\n9fc0d4010bbf28b4594072e72b8655ab /Project/M.frtmat.yml model:/Project/A#2.gltf#5 {:016x} {}\n",
		EmptyDefaultHash, EmptyDefaultText);
	const std::vector<SMaterialUse> plainUses = ReadUses(plain.View());
	ASSERT_EQ(plainUses.size(), 1u);
	EXPECT_EQ(plainUses[0].ModelPath, "/Project/A#2.gltf");
	EXPECT_EQ(plainUses[0].AssimpIndex, 5u);
}

TEST(MaterialUseReader, AMalformedRecordingIsRefusedNamingTheLineAtFault)
{
	FRT_TEST_MEMORY_POOL();
	const FString good = FString::Format(
		"9fc0d4010bbf28b4594072e72b8655ab /Project/A.frtmat.yml standalone {:016x} {}", EmptyDefaultHash,
		EmptyDefaultText);
	const FString later = FString::Format(
		"9fc0d4010bbf28b4594072e72b8655ab /Project/B.frtmat.yml standalone {:016x} {}", EmptyDefaultHash,
		EmptyDefaultText);
	const FString header("# FRT material uses v1\n");
	const auto line = [] (FStringView Guid, FStringView Rest)
	{
		return FString::Format("{} /Project/A.frtmat.yml {}", Guid, Rest);
	};
	const FString otherDefault = FString(EmptyDefaultText).Replace("roughness: 1", "roughness: 1.0");
	struct SCase
	{
		FString Text;
		uint32 Line;
		const char* Why;
		const char* Says = nullptr;   // a part of the error, where the line could be refused for another reason too
	};
	const SCase cases[] = {
		{ FString(), 1u, "empty" },
		{ FString("# FRT material uses v2\n"), 1u, "another version" },
		{ header + good + "\r\n", 2u, "CRLF" },
		{ header + good, 0u, "no LF at the end" },
		{
			header
				+ line(
					"9FC0D4010BBF28B4594072E72B8655AB",
					FString::Format("standalone {:016x} {}", EmptyDefaultHash, EmptyDefaultText)) + "\n",
			2u, "an uppercase GUID"
		},
		{
			header + line("9fc0", FString::Format("standalone {:016x} {}", EmptyDefaultHash, EmptyDefaultText)) + "\n",
			2u, "a short GUID"
		},
		{
			header + line("-", FString::Format("caller {:016x} {}", EmptyDefaultHash, EmptyDefaultText)) + "\n", 2u,
			"no caller"
		},
		{
			header + line("-", FString::Format("model:/Project/M.gltf {:016x} {}", EmptyDefaultHash, EmptyDefaultText))
				+ "\n",
			2u, "no index"
		},
		{
			header
				+ line("-", FString::Format("model:/Project/M.gltf#01 {:016x} {}", EmptyDefaultHash, EmptyDefaultText))
				+ "\n",
			2u, "a padded index"
		},
		{
			header + line("-", FString::Format("standalone {:016x}  {}", EmptyDefaultHash, EmptyDefaultText)) + "\n",
			2u, "two spaces"
		},
		{
			header + line("-", FString::Format("standalone a386840526b3450 {}", EmptyDefaultText)) + "\n", 2u,
			"a short hash"
		},
		{
			header + line("-", FString::Format("standalone {:016x} {}", EmptyDefaultHash + 1u, EmptyDefaultText))
				+ "\n",
			2u, "a wrong hash"
		},
		{
			header
				+ line("-", FString::Format("standalone {:016x} {}", hash::Xxh3_64(otherDefault.View()), otherDefault))
				+ "\n",
			2u, "a default not in its canonical text"
		},
		{
			header + line("-", FString::Format("standalone {:016x} {{ a: 1 }}", hash::Xxh3_64("{ a: 1 }"))) + "\n", 2u,
			"a default of other fields"
		},
		{ header + line("-", "standalone") + "\n", 2u, "fewer fields" },
		{
			header + "9fc0d4010bbf28b4594072e72b8655ab \"/Project/A.frtmat.yml\" standalone 0 x\n", 2u,
			"quotes a path needs none of"
		},
		{
			header + "9fc0d4010bbf28b4594072e72b8655ab \"/Project/A \\q.frtmat.yml\" standalone 0 x\n", 2u,
			"an unknown escape"
		},
		// The writer quotes a path holding a control character, so a plain one is not its text (it would write back quoted).
		{
			FString::Format(
				"{}- /Project/A\t.frtmat.yml standalone {:016x} {}\n", header, EmptyDefaultHash, EmptyDefaultText),
			2u, "a plain material path holding a TAB", "control character \\x09"
		},
		{
			header
				+ line(
					"-", FString::Format("model:/Project/M\x7f.gltf#0 {:016x} {}", EmptyDefaultHash, EmptyDefaultText))
				+ "\n",
			2u, "a plain model path holding DEL", "control character \\x7f"
		},
		{
			header
				+ line(
					"-", FString::Format("model:/Project/M\x1b.gltf#3 {:016x} {}", EmptyDefaultHash, EmptyDefaultText))
				+ "\n",
			2u, "a plain model path holding ESC", "control character \\x1b"
		},
		{ header + later + "\n" + good + "\n", 3u, "unsorted" },
		{ header + good + "\n" + good + "\n", 3u, "repeated" },
	};
	for (const SCase& c : cases)
	{
		std::vector<SMaterialUse> uses(1u);
		FString error;
		EXPECT_FALSE(ReadMaterialUses(c.Text.View(), uses, error)) << c.Why;
		EXPECT_TRUE(uses.empty()) << c.Why;
		if (c.Line != 0u)
		{
			EXPECT_TRUE(error.StartsWith(FString::Format("line {}: ", c.Line).View())) << c.Why << ": " << error.CStr();
		}
		else
		{
			EXPECT_FALSE(error.IsEmpty()) << c.Why;
		}
		if (c.Says != nullptr)
		{
			EXPECT_TRUE(error.Contains(FStringView(c.Says))) << c.Why << ": " << error.CStr();
		}
	}

	std::vector<SMaterialUse> uses;
	FString error;
	EXPECT_TRUE(ReadMaterialUses((header + good + "\n" + later + "\n").View(), uses, error)) << error.CStr();
	EXPECT_EQ(uses.size(), 2u);
	EXPECT_TRUE(ReadMaterialUses(header.View(), uses, error)) << "a recording of no use reads (verify refuses it)";
	EXPECT_TRUE(uses.empty());
}

#else
TEST(MaterialUseReader, IsADevTool)
{
	GTEST_SKIP() << "the material-use recordings' reader is a dev tool (decision 9)";
}
#endif
