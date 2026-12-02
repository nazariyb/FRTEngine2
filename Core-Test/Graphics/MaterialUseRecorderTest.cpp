// The material-use recorder (Graphics/Render/MaterialUseRecorder.h; AssetManager-Design §14 intro, §14.1, §14.3; M7
// decisions 9, 48; piece G7). Invariants:
// - caller scopes nest and the innermost wins; a call under none is standalone (every configuration: from R7 the
//   façade's missing-material rule reads them in Release too);
// - a model call and a standalone call are recorded as such, a model by its mount path and Assimp index, the material by
//   the mount path it was asked for (an absolute generic path outside every mount, quoted where it holds a space), and the
//   file is the header and the distinct uses sorted by their bytes, equal to a literal;
// - a use repeated is recorded once; the same path with another default is another use;
// - the default is the canonical flow map of the 18 authored fields only, and its hash is XXH3-64 of that text;
// - the one reader takes back what the writer wrote: every recorded use of both committed goldens is written back byte
//   for byte, and MakeRecordedDefault gives the 18 fields its recorded text says, bit for bit; paths that need quotes read
//   back as written; a malformed recording is refused naming the line at fault;
// - the legacy library records every call of an attached library with a RecordFile, cache hits included, and writes the
//   file only when it detaches (or is destroyed), and nothing once detached; the GUID is the one the requested path
//   resolves to through the attached asset manager, a former spelling's and a file name holding '#' too, `-` for none.
// The recorder and its reader are dev tools: in Release only the caller scope's case runs.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <bit>
#include <filesystem>
#include <memory>
#include <optional>
#include <system_error>
#include <vector>

#include "Graphics/MaterialTestAccess.h"

#include "Containers/String.h"
#include "EnginePaths.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialLibrary.h"
#include "Graphics/Render/MaterialLibraryAttach.h"
#include "Graphics/Render/MaterialUseRecorder.h"
#include "Platform/Platform.h"

#if FRT_WITH_DEV_TOOLS
#include "Assets/Registry/AssetRegistryTestAccess.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Runtime/FakeCatalog.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"
#endif

using namespace frt;
using namespace frt::graphics;


TEST(MaterialCallerScope, ScopesNestTheInnermostWinsAndEachClosedScopeGivesBackTheOuterOne)
{
	FRT_TEST_MEMORY_POOL();
	EXPECT_EQ(SMaterialCallerScope::GetCurrent(), nullptr) << "no scope: a standalone call";
	{
		const SMaterialCallerScope outer(FStringView("C:/Моделі/Outer.gltf").ToPath(), 3u);
		ASSERT_EQ(SMaterialCallerScope::GetCurrent(), &outer);
		{
			const SMaterialCallerScope inner(FStringView("C:/Моделі/Inner.gltf").ToPath(), 7u);
			ASSERT_EQ(SMaterialCallerScope::GetCurrent(), &inner);
			EXPECT_EQ(inner.GetModelPath(), FStringView("C:/Моделі/Inner.gltf").ToPath());
			EXPECT_EQ(inner.GetAssimpIndex(), 7u);
		}
		EXPECT_EQ(SMaterialCallerScope::GetCurrent(), &outer);
		EXPECT_EQ(outer.GetAssimpIndex(), 3u);
	}
	EXPECT_EQ(SMaterialCallerScope::GetCurrent(), nullptr);
}


#if FRT_WITH_DEV_TOOLS
namespace
{
// SMaterial{}'s recorded default (every standalone call of the templates passes it), and its XXH3-64.
constexpr FStringLiteral EmptyDefaultText = "{ albedo: { color: [ 1, 1, 1, 1 ], texture: \"\" }, metallic: 0, roughness: 1, "
	"emissive: { color: [ 0, 0, 0, 1 ], intensity: 0, texture: \"\" }, metallicRoughnessTexture: \"\", "
	"normal: { texture: \"\", scale: 1 }, occlusion: { texture: \"\", strength: 1 }, alpha: { mode: opaque, cutoff: 0.5 }, "
	"doubleSided: false, specular: { factor: 1, ior: 1.5, transmission: 0 } }";
constexpr uint64 EmptyDefaultHash = 0xa386840526b34507ull;

// An imported default with every authored field changed, as a glTF import makes one (texture strings relative to the
// material, one with a space), and runtime-only members the recording leaves out.
SMaterial MakeImportedDefault ()
{
	SMaterial m;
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

constexpr FStringLiteral ImportedDefaultText = "{ albedo: { color: [ 0.5, 0.25, 0.1, 0.75 ], texture: Текстури/Hero Base.png }, "
	"metallic: 1, roughness: 0.3, emissive: { color: [ 1, 0.5, 0, 1 ], intensity: 2.5, texture: e.png }, "
	"metallicRoughnessTexture: mr.png, normal: { texture: n.png, scale: 0.8 }, occlusion: { texture: ao.png, strength: 0.6 }, "
	"alpha: { mode: mask, cutoff: 0.33 }, doubleSided: true, specular: { factor: 0.9, ior: 1.45, transmission: 0.1 } }";

// Installs a mount table for the test's life and puts back the one it found.
class CScopedMountTable
{
public:
	explicit CScopedMountTable (assets::CMountTable Table)
		: Previous(paths::GetMountTable())
	{
		paths::SetMountTable(std::make_shared<const assets::CMountTable>(std::move(Table)));
	}

	~CScopedMountTable ()
	{
		paths::SetMountTable(Previous);
	}

	CScopedMountTable (const CScopedMountTable&) = delete;
	CScopedMountTable& operator= (const CScopedMountTable&) = delete;

private:
	std::shared_ptr<const assets::CMountTable> Previous;
};

const assets::SGuid BrickGuid = *assets::SGuid::Parse("9fc0d4010bbf28b4594072e72b8655ab");
const assets::SGuid HeroGuid = *assets::SGuid::Parse("1c2d3e4f5a6b4c7d8e9f0a1b2c3d4e5f");

// A v2 material file (today's format), roughness 0.25.
constexpr FStringLiteral BrickFile = "version: 2\nname: Цегла\n\nroughness: 0.25\n";

FString ReadText (const std::filesystem::path& File)
{
	const std::optional<FString> text = platform::ReadFileText(File);
	return text ? *text : FString();
}

bool Exists (const std::filesystem::path& File)
{
	std::error_code ec;
	return std::filesystem::exists(File, ec);
}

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


TEST(MaterialUseRecorder, AModelCallAndAStandaloneCallAreRecordedAsSuchAndTheFileIsTheirSortedLines)
{
	FRT_TEST_MEMORY_POOL();
	const test::rules::CRulesTree tree("Записи 记录");
	const CScopedMountTable mounts(tree.Resolve());
	const std::filesystem::path content = tree.Tree.ProjectContent();
	const std::filesystem::path outside = tree.Tree.Root / FStringView("Поза/Loose.frtmat.yml").ToPath();

	CMaterialUseRecorder recorder;
	{
		const SMaterialCallerScope caller(content / FStringView("Моделі/Hero Model.gltf").ToPath(), 2u);
		recorder.Record(HeroGuid, content / FStringView("Моделі/Hero Model_mat2.frtmat.yml").ToPath(), SMaterialCallerScope::GetCurrent(),
			MakeImportedDefault());
	}
	recorder.Record(BrickGuid, content / FStringView("Цегла.frtmat.yml").ToPath(), SMaterialCallerScope::GetCurrent(), {});
	recorder.Record({}, outside, nullptr, {});

	const uint64 importedHash = hash::Xxh3_64(ImportedDefaultText);
	const FString expected = FString::Format(
		"# FRT material uses v1\n"
		"- \"{}\" standalone {:016x} {}\n"
		"1c2d3e4f5a6b4c7d8e9f0a1b2c3d4e5f \"/Project/Моделі/Hero Model_mat2.frtmat.yml\" model:\"/Project/Моделі/Hero Model.gltf\"#2 {:016x} {}\n"
		"9fc0d4010bbf28b4594072e72b8655ab /Project/Цегла.frtmat.yml standalone {:016x} {}\n",
		FString::FromPath(outside.lexically_normal(), EPathStyle::Generic), EmptyDefaultHash, EmptyDefaultText,
		importedHash, ImportedDefaultText, EmptyDefaultHash, EmptyDefaultText);
	EXPECT_EQ(recorder.ToText(), expected);
	ASSERT_EQ(recorder.GetUseCount(), 3u);

	const std::vector<SMaterialUse> uses = recorder.GetUses();
	EXPECT_FALSE(uses[0].Guid.IsValid()) << "the path resolved to nothing: -";
	EXPECT_TRUE(uses[0].IsStandalone());
	EXPECT_EQ(uses[1].Guid, HeroGuid);
	EXPECT_FALSE(uses[1].IsStandalone());
	EXPECT_EQ(uses[1].ModelPath, "/Project/Моделі/Hero Model.gltf");
	EXPECT_EQ(uses[1].AssimpIndex, 2u);
	EXPECT_EQ(uses[2].Guid, BrickGuid);
	EXPECT_TRUE(uses[2].IsStandalone());
	EXPECT_EQ(uses[2].MaterialPath, "/Project/Цегла.frtmat.yml");
}

TEST(MaterialUseRecorder, AUseRecordedAgainIsKeptOnceAndAnotherDefaultForThePathIsAnotherUse)
{
	FRT_TEST_MEMORY_POOL();
	const test::rules::CRulesTree tree("Повтори 重复");
	const CScopedMountTable mounts(tree.Resolve());
	const std::filesystem::path brick = tree.Tree.ProjectContent() / FStringView("Цегла.frtmat.yml").ToPath();

	CMaterialUseRecorder recorder;
	for (uint32 i = 0u; i < 3u; ++i)
	{
		recorder.Record(BrickGuid, brick, nullptr, {});
	}
	EXPECT_EQ(recorder.GetUseCount(), 1u);
	recorder.Record(BrickGuid, brick, nullptr, MakeImportedDefault());
	EXPECT_EQ(recorder.GetUseCount(), 2u) << "another default";
	{
		const SMaterialCallerScope caller(tree.Tree.ProjectContent() / "Model.gltf", 0u);
		recorder.Record(BrickGuid, brick, SMaterialCallerScope::GetCurrent(), {});
		recorder.Record(BrickGuid, brick, SMaterialCallerScope::GetCurrent(), {});
	}
	EXPECT_EQ(recorder.GetUseCount(), 3u) << "another caller, once";
}

TEST(MaterialUseRecorder, TheDefaultIsTheCanonicalFlowMapOfTheAuthoredFieldsAndItsHashXxh3OfThatText)
{
	FRT_TEST_MEMORY_POOL();
	EXPECT_EQ(FormatMaterialDefault(SMaterial {}), EmptyDefaultText);
	EXPECT_EQ(hash::Xxh3_64(EmptyDefaultText), EmptyDefaultHash);
	EXPECT_EQ(FormatMaterialDefault(MakeImportedDefault()), ImportedDefaultText);

	// What is not authored is not recorded: the name, the shader names, the raster state, the derived and runtime state.
	SMaterial runtime;
	runtime.Name = "Інше";
	runtime.VertexShaderName = "VS";
	runtime.PixelShaderName = "PS";
	runtime.SourcePath = FStringView("C:/Цегла.frtmat.yml").ToPath();
	runtime.CullMode = ECullMode::Front;
	runtime.DepthFunc = ECompareFunc::Always;
	runtime.bDepthEnable = false;
	runtime.bDepthWrite = false;
	runtime.bAlphaBlend = true;
	runtime.RuntimeIndex = 9u;
	runtime.Version = 42u;
	runtime.Flags << (EMaterialFlags::UseBaseColorTexture + true);
	EXPECT_EQ(FormatMaterialDefault(runtime), EmptyDefaultText);

	CMaterialUseRecorder recorder;
	recorder.Record(BrickGuid, FStringView("C:/Цегла.frtmat.yml").ToPath(), nullptr, MakeImportedDefault());
	ASSERT_EQ(recorder.GetUseCount(), 1u);
	EXPECT_EQ(recorder.GetUses()[0].Default, ImportedDefaultText);
	EXPECT_EQ(recorder.GetUses()[0].DefaultHash, hash::Xxh3_64(ImportedDefaultText));

	// A texture string that is not UTF-8 has no text a line could hold: that use is left out (and logged), not written broken.
	SMaterial broken;
	broken.BaseColorTexturePath = "\xFF\xFE.png";
	EXPECT_TRUE(FormatMaterialDefault(broken).IsEmpty());
	recorder.Record(BrickGuid, FStringView("C:/Зламаний.frtmat.yml").ToPath(), nullptr, broken);
	EXPECT_EQ(recorder.GetUseCount(), 1u);
}

TEST(MaterialUseRecorder, NestedScopesRecordTheInnermostModel)
{
	FRT_TEST_MEMORY_POOL();
	const test::rules::CRulesTree tree("Вкладені 嵌套");
	const CScopedMountTable mounts(tree.Resolve());
	const std::filesystem::path content = tree.Tree.ProjectContent();

	CMaterialUseRecorder recorder;
	{
		const SMaterialCallerScope outer(content / "Outer.gltf", 1u);
		{
			const SMaterialCallerScope inner(content / "Inner.gltf", 4u);
			recorder.Record(BrickGuid, content / "A.frtmat.yml", SMaterialCallerScope::GetCurrent(), {});
		}
		recorder.Record(BrickGuid, content / "B.frtmat.yml", SMaterialCallerScope::GetCurrent(), {});
	}
	const std::vector<SMaterialUse> uses = recorder.GetUses();
	ASSERT_EQ(uses.size(), 2u);
	EXPECT_EQ(uses[0].MaterialPath, "/Project/A.frtmat.yml");
	EXPECT_EQ(uses[0].ModelPath, "/Project/Inner.gltf");
	EXPECT_EQ(uses[0].AssimpIndex, 4u);
	EXPECT_EQ(uses[1].ModelPath, "/Project/Outer.gltf");
	EXPECT_EQ(uses[1].AssimpIndex, 1u);
}

TEST(MaterialUseRecorder, EveryUseOfBothGoldensWritesBackByteForByteAndGivesTheEighteenFieldsItsTextSays)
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
			EXPECT_EQ(recorded.bDoubleSided, root.Find("doubleSided").AsBool().value_or(!recorded.bDoubleSided)) << what.CStr();
			ExpectSameBits(recorded.SpecularFactor, FloatAt(root, "specular.factor"), what.View());
			ExpectSameBits(recorded.Ior, FloatAt(root, "specular.ior"), what.View());
			ExpectSameBits(recorded.Transmission, FloatAt(root, "specular.transmission"), what.View());
			++checked;
		}
	}
	EXPECT_GE(checked, 37u) << "Demo's 34 uses and Blank's 3, at least";
}

TEST(MaterialUseRecorder, PathsThatNeedQuotesReadBackAsWritten)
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
	EXPECT_TRUE(text.Contains(" /Project/Моделі/Hero#1_mat0.frtmat.yml model:\"/Project/Моделі/Hero#1 Model.gltf\"#12 ")) << text.CStr();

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

	// A plain model path keeps its own '#': the index follows the last one.
	const FString plain = FString::Format("# FRT material uses v1\n9fc0d4010bbf28b4594072e72b8655ab /Project/M.frtmat.yml model:/Project/A#2.gltf#5 {:016x} {}\n",
		EmptyDefaultHash, EmptyDefaultText);
	const std::vector<SMaterialUse> plainUses = ReadUses(plain.View());
	ASSERT_EQ(plainUses.size(), 1u);
	EXPECT_EQ(plainUses[0].ModelPath, "/Project/A#2.gltf");
	EXPECT_EQ(plainUses[0].AssimpIndex, 5u);
}

TEST(MaterialUseRecorder, AMalformedRecordingIsRefusedNamingTheLineAtFault)
{
	FRT_TEST_MEMORY_POOL();
	const FString good = FString::Format("9fc0d4010bbf28b4594072e72b8655ab /Project/A.frtmat.yml standalone {:016x} {}", EmptyDefaultHash,
		EmptyDefaultText);
	const FString later = FString::Format("9fc0d4010bbf28b4594072e72b8655ab /Project/B.frtmat.yml standalone {:016x} {}", EmptyDefaultHash,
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
		{ header + line("9FC0D4010BBF28B4594072E72B8655AB", FString::Format("standalone {:016x} {}", EmptyDefaultHash, EmptyDefaultText)) + "\n", 2u,
			"an uppercase GUID" },
		{ header + line("9fc0", FString::Format("standalone {:016x} {}", EmptyDefaultHash, EmptyDefaultText)) + "\n", 2u, "a short GUID" },
		{ header + line("-", FString::Format("caller {:016x} {}", EmptyDefaultHash, EmptyDefaultText)) + "\n", 2u, "no caller" },
		{ header + line("-", FString::Format("model:/Project/M.gltf {:016x} {}", EmptyDefaultHash, EmptyDefaultText)) + "\n", 2u, "no index" },
		{ header + line("-", FString::Format("model:/Project/M.gltf#01 {:016x} {}", EmptyDefaultHash, EmptyDefaultText)) + "\n", 2u, "a padded index" },
		{ header + line("-", FString::Format("standalone {:016x}  {}", EmptyDefaultHash, EmptyDefaultText)) + "\n", 2u, "two spaces" },
		{ header + line("-", FString::Format("standalone a386840526b3450 {}", EmptyDefaultText)) + "\n", 2u, "a short hash" },
		{ header + line("-", FString::Format("standalone {:016x} {}", EmptyDefaultHash + 1u, EmptyDefaultText)) + "\n", 2u, "a wrong hash" },
		{ header + line("-", FString::Format("standalone {:016x} {}", hash::Xxh3_64(otherDefault.View()), otherDefault)) + "\n", 2u,
			"a default not in its canonical text" },
		{ header + line("-", FString::Format("standalone {:016x} {{ a: 1 }}", hash::Xxh3_64("{ a: 1 }"))) + "\n", 2u, "a default of other fields" },
		{ header + line("-", "standalone") + "\n", 2u, "fewer fields" },
		{ header + "9fc0d4010bbf28b4594072e72b8655ab \"/Project/A.frtmat.yml\" standalone 0 x\n", 2u, "quotes a path needs none of" },
		{ header + "9fc0d4010bbf28b4594072e72b8655ab \"/Project/A \\q.frtmat.yml\" standalone 0 x\n", 2u, "an unknown escape" },
		// The writer quotes a path holding a control character, so a plain one is not its text (it would write back quoted).
		{ FString::Format("{}- /Project/A\t.frtmat.yml standalone {:016x} {}\n", header, EmptyDefaultHash, EmptyDefaultText), 2u,
			"a plain material path holding a TAB", "control character \\x09" },
		{ header + line("-", FString::Format("model:/Project/M\x7f.gltf#0 {:016x} {}", EmptyDefaultHash, EmptyDefaultText)) + "\n", 2u,
			"a plain model path holding DEL", "control character \\x7f" },
		{ header + line("-", FString::Format("model:/Project/M\x1b.gltf#3 {:016x} {}", EmptyDefaultHash, EmptyDefaultText)) + "\n", 2u,
			"a plain model path holding ESC", "control character \\x1b" },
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

TEST(MaterialUseRecorder, AnAttachedLibraryRecordsEveryCallAndWritesTheFileOnlyWhenItDetaches)
{
	FRT_TEST_MEMORY_POOL();
	const test::rules::CRulesTree tree("Бібліотека 材质库");
	const CScopedMountTable mounts(tree.Resolve());
	tree.WriteProjectContent("Цегла.frtmat.yml", BrickFile);
	tree.WriteProjectContent("Моделі/Hero_mat0.frtmat.yml", BrickFile);
	const std::filesystem::path content = tree.Tree.ProjectContent();
	const std::filesystem::path brick = content / FStringView("Цегла.frtmat.yml").ToPath();
	const std::filesystem::path hero = content / FStringView("Моделі/Hero_mat0.frtmat.yml").ToPath();
	const std::filesystem::path file = tree.Tree.Root / FStringView("Використання.txt").ToPath();

	CMaterialLibrary library;
	// Attached without a file: nothing is recorded until an attach names one.
	test::CMaterialTestAccess::Engine(library).Attach(SMaterialLibraryAttach {});
	(void)library.LoadOrCreateMaterial(hero, MakeImportedDefault());
	test::CMaterialTestAccess::Engine(library).Attach(SMaterialLibraryAttach { .RecordFile = file });

	const memory::TRefShared<SMaterial> first = library.LoadOrCreateMaterial(brick, {});
	const memory::TRefShared<SMaterial> again = library.LoadOrCreateMaterial(brick, {});
	EXPECT_EQ(&*first, &*again) << "a cache hit, and recorded all the same";
	EXPECT_EQ(first->Roughness, SMaterial {}.Roughness) << "attached for the recording alone, with no stage: the caller's default";
	{
		const SMaterialCallerScope caller(content / FStringView("Моделі/Hero.gltf").ToPath(), 0u);
		(void)library.LoadOrCreateMaterial(hero, MakeImportedDefault());
	}
	// Attached again with the same file: the recording goes on.
	test::CMaterialTestAccess::Engine(library).Attach(SMaterialLibraryAttach { .RecordFile = file });
	(void)library.LoadOrCreateMaterial(hero, {});
	EXPECT_FALSE(Exists(file)) << "written only when the library detaches";

	test::CMaterialTestAccess::Engine(library).Attach({});
	ASSERT_TRUE(Exists(file));
	const FString recorded = ReadText(file);
	const std::vector<SMaterialUse> uses = ReadUses(recorded.View());
	ASSERT_EQ(uses.size(), 3u) << recorded.CStr();
	EXPECT_EQ(uses[0].MaterialPath, "/Project/Моделі/Hero_mat0.frtmat.yml");
	EXPECT_EQ(uses[0].ModelPath, "/Project/Моделі/Hero.gltf");
	EXPECT_EQ(uses[0].Default, ImportedDefaultText);
	EXPECT_EQ(uses[1].MaterialPath, "/Project/Моделі/Hero_mat0.frtmat.yml");
	EXPECT_TRUE(uses[1].IsStandalone());
	EXPECT_EQ(uses[2].MaterialPath, "/Project/Цегла.frtmat.yml");
	for (const SMaterialUse& use : uses)
	{
		EXPECT_FALSE(use.Guid.IsValid()) << "no asset manager attached: -";
	}
	EXPECT_FALSE(recorded.Contains('\r'));

	// Detached: nothing more is recorded or written.
	(void)library.LoadOrCreateMaterial(content / "New.frtmat.yml", {});
	test::CMaterialTestAccess::Engine(library).Attach({});
	EXPECT_EQ(ReadText(file), recorded);
}

TEST(MaterialUseRecorder, ALibraryDestroyedWhileRecordingWritesItsFile)
{
	FRT_TEST_MEMORY_POOL();
	const test::rules::CRulesTree tree("Знищення 销毁");
	const CScopedMountTable mounts(tree.Resolve());
	tree.WriteProjectContent("Цегла.frtmat.yml", BrickFile);
	const std::filesystem::path file = tree.Tree.Root / "Uses.txt";
	{
		CMaterialLibrary library;
		test::CMaterialTestAccess::Engine(library).Attach(SMaterialLibraryAttach { .RecordFile = file });
		(void)library.LoadOrCreateMaterial(tree.Tree.ProjectContent() / FStringView("Цегла.frtmat.yml").ToPath(), {});
		EXPECT_FALSE(Exists(file));
	}
	const std::vector<SMaterialUse> uses = ReadUses(ReadText(file).View());
	ASSERT_EQ(uses.size(), 1u);
	EXPECT_EQ(uses[0].MaterialPath, "/Project/Цегла.frtmat.yml");
	EXPECT_EQ(uses[0].DefaultHash, EmptyDefaultHash);
}

TEST(MaterialUseRecorder, ARecordedUseNamesTheGuidItsPathResolvesToAFormerSpellingsTooAndADashForNone)
{
	FRT_TEST_MEMORY_POOL();
	using namespace frt::assets;
	using namespace frt::assets::registry_test;
	test::rules::CRulesTree tree("Ідентичність 标识");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	{
		SRegistryDelta delta;
		delta.FileUpserts.push_back(MakeFile("/Project/Матеріали/Цегла.frtmat.yml"));
		SRecordUpsert record = MakeRecord("/Project/Матеріали/Цегла.frtmat.yml", reflect::core_types::Get().Material, "Material.Legacy");
		record.Guid = BrickGuid;
		record.FormerPaths = { FString("/Project/Old/Brick.frtmat.yml") };
		delta.RecordUpserts.push_back(std::move(record));
		// A '#' in a file name is the file's: the catalog tries the whole path before reading a "#label" off it.
		delta.FileUpserts.push_back(MakeFile("/Project/Матеріали/Hero#1.frtmat.yml"));
		SRecordUpsert hero = MakeRecord("/Project/Матеріали/Hero#1.frtmat.yml", reflect::core_types::Get().Material, "Material.Legacy");
		hero.Guid = HeroGuid;
		delta.RecordUpserts.push_back(std::move(hero));
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	CRegistryCatalog catalog(registry);
	test::CStreamableTestWorld world;
	SAssetManagerDesc front;
	front.Catalog = &catalog;
	front.Streamable = &world.Get();
	CAssetManager manager(front);

	const CScopedMountTable mounts(tree.Resolve());
	const std::filesystem::path content = tree.Tree.ProjectContent();
	const std::filesystem::path file = tree.Tree.Root / "Uses.txt";
	{
		CMaterialLibrary library;
		test::CMaterialTestAccess::Engine(library).Attach(SMaterialLibraryAttach { .Assets = &manager, .RecordFile = file });
		(void)library.LoadOrCreateMaterial(content / FStringView("Матеріали/Цегла.frtmat.yml").ToPath(), {});
		(void)library.LoadOrCreateMaterial(content / "Old" / "Brick.frtmat.yml", {});
		(void)library.LoadOrCreateMaterial(content / "Nowhere.frtmat.yml", {});
		(void)library.LoadOrCreateMaterial(content / FStringView("Матеріали/Hero#1.frtmat.yml").ToPath(), {});
		test::CMaterialTestAccess::Engine(library).Attach({});
	}
	// Sorted by the lines' bytes: "-" first, then the GUIDs' hex.
	const std::vector<SMaterialUse> uses = ReadUses(ReadText(file).View());
	ASSERT_EQ(uses.size(), 4u);
	EXPECT_EQ(uses[0].MaterialPath, "/Project/Nowhere.frtmat.yml");
	EXPECT_FALSE(uses[0].Guid.IsValid()) << "resolves to nothing: -";
	EXPECT_EQ(uses[1].MaterialPath, "/Project/Матеріали/Hero#1.frtmat.yml");
	EXPECT_EQ(uses[1].Guid, HeroGuid) << "a '#' in the file name is no sub-asset label";
	EXPECT_EQ(uses[2].MaterialPath, "/Project/Old/Brick.frtmat.yml");
	EXPECT_EQ(uses[2].Guid, BrickGuid) << "a former path resolves to the record";
	EXPECT_EQ(uses[3].MaterialPath, "/Project/Матеріали/Цегла.frtmat.yml");
	EXPECT_EQ(uses[3].Guid, BrickGuid);
	registry.Quiesce();
	registry.ShutDown();
}
#else
TEST(MaterialUseRecorder, IsADevTool)
{
	GTEST_SKIP() << "the material-use recorder and its reader are dev tools (decision 9): Release records nothing";
}
#endif
