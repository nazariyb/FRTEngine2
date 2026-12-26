// The legacy material read and the field golden (Assets/Meta/LegacyMaterialReader.h, Core-Test/Graphics/MaterialGoldens.h;
// AssetManager-Design §14.1; M7 decisions 5, 9, 15, 36; piece G7). Invariants:
// - ReadLegacyMaterialFile is the legacy library's read, name and derive over the migrations' record (SMaterialFields, M9a
//   decision 61): the whole default copied, the file's keys over it (a v2 or v3 file by the YAML reader, a v1 file by the
//   key:value reader), the name from the stem while none, the derived state; a file no reader takes is the named, derived
//   default and false; it writes nothing, not even a v1 file's
//   upgrade (the runtime reads no legacy file at all: MaterialLoadTest);
// - the field golden's reader and writer agree: a file reads back and writes again byte for byte, and a malformed one is
//   refused naming its line; the rule "one default hash per material" sees a material with two;
// - MaterialFieldGoldenTest: every committed material of both templates and every recorded use of the MaterialUses
//   goldens has its block, every recorded use names a committed material by the path it asked for (or a former one),
//   every material GUID has at most one distinct default hash among its recorded uses (M7 decision 5: the
//   runtime that was recorded gave a material the first default it was asked for with), and every block whose material is still a v1-v3 `.frtmat.yml` is byte-equal to what
//   today's runtime path reads now (ReadLegacyMaterialFile over MakeRecordedDefault of the use, or SMaterial{} for a
//   material no use records), and while every block is so derived the golden holds no other block (none of a use the
//   recordings lost); with FRT_UPDATE_GOLDENS=1 it writes the golden from that path instead.
// Legacy reading uses committed bytes in a temp directory with a non-ASCII name, except the golden, which is re-derived
// from the templates in place (read-only) while their materials are legacy and is a frozen record once they are migrated.
// The golden and its reader need the recordings' reader, and the legacy read is one too since D7: dev tools, so in Release
// one case of each suite says so and skips.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <system_error>
#include <vector>

#include "Graphics/MaterialGoldens.h"

#include "Assets/Meta/LegacyMaterialReader.h"
#include "Containers/String.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialFields.h"
#include "Graphics/Render/MaterialUseReader.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::graphics;


#if FRT_WITH_DEV_TOOLS
namespace
{
// A directory of this process's own, with a non-ASCII name.
class CLegacyMaterialDir
{
public:
	CLegacyMaterialDir ()
		: Dir(std::filesystem::temp_directory_path()
			/ FString::Format("FRT Матеріал 材质 {}", platform::GetCurrentProcessId()).ToPath())
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::create_directories(Dir, ec);
	}

	~CLegacyMaterialDir ()
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
	}

	CLegacyMaterialDir (const CLegacyMaterialDir&) = delete;
	CLegacyMaterialDir& operator= (const CLegacyMaterialDir&) = delete;

	[[nodiscard]] std::filesystem::path Write (FStringView Name, FStringView Bytes) const
	{
		const std::filesystem::path file = Dir / Name.ToPath();
		EXPECT_TRUE(platform::WriteFileBytes(file, Bytes.AsBytes()));
		return file;
	}

	std::filesystem::path Dir;
};


// BASE's bytes of Templates/Demo/Content/Models/Duck/Duck_mat0.frtmat.yml (v2: the albedo texture and the roughness).
constexpr FStringLiteral DuckMat0 =
	"version: 2\nname: blinn3-fx\n\nshaders:\n  vertex: VertexShader\n  pixel: PixelShader\n\n"
	"albedo:\n  texture: DuckCM.png\n\nroughness: 0.9\n";
// BASE's bytes of Templates/Demo/Content/Light/light_mat0.frtmat.yml (v2, no name of its own: a partial colour).
constexpr FStringLiteral LightMat0 =
	"version: 2\nname: light_mat0\n\nemissive:\n  color: { r: 0.75, g: 0.3, b: 0.1 }\n  intensity: 50\n";
// A v1 key:value file with no name, read by the legacy text reader (and upgraded by the library on load).
constexpr FStringLiteral LegacyV1 =
	"version: 1\nroughness: 0.25\ncolor: #FF8000\nalpha_blend: no\nbase_color_texture: Цегла.png\n";

// An imported default with every field set, alpha blended, and legacy members of its own.
SMaterialFields MakeImportedDefault ()
{
	SMaterialFields m;
	m.VertexShaderName = "VertexShader";
	m.PixelShaderName = "PixelShader";
	m.DiffuseAlbedo = SColor(0.5f, 0.25f, 0.1f, 0.75f);
	m.Metallic = 1.0f;
	m.Roughness = 0.3f;
	m.MetallicRoughnessTexturePath = "mr.png";
	m.NormalTexturePath = "n.png";
	m.NormalScale = 0.8f;
	m.Emissive = SColor(0.0f, 0.0f, 0.0f, 1.0f);
	m.AlphaMode = EAlphaMode::Blend;
	m.bDoubleSided = true;
	m.Ior = 1.45f;
	m.CullMode = ELegacyCullMode::Back;
	return m;
}

std::vector<uint8> ReadBytes (const std::filesystem::path& File)
{
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(File);
	return bytes ? std::move(*bytes) : std::vector<uint8>();
}
}


TEST(LegacyMaterialFile, AYamlFileOverlaysTheWholeDefaultNamesItFromTheStemAndDerivesItsState)
{
	FRT_TEST_MEMORY_POOL();
	const CLegacyMaterialDir dir;
	const std::filesystem::path duck = dir.Write("Duck_mat0.frtmat.yml", DuckMat0);
	const std::filesystem::path light =
		dir.Write(FStringView("Світло_mat0.frtmat.yml"), "version: 3\nroughness: 0.5\n");
	const SMaterialFields imported = MakeImportedDefault();

	SMaterialFields read;
	FString error;
	ASSERT_TRUE(assets::ReadLegacyMaterialFile(duck, imported, read, error)) << error.CStr();
	EXPECT_TRUE(error.IsEmpty());
	EXPECT_EQ(read.Name, "blinn3-fx") << "the file's own name";
	EXPECT_EQ(read.BaseColorTexturePath, "DuckCM.png");
	EXPECT_EQ(read.Roughness, 0.9f);
	// The default's fields the file does not hold, legacy members included.
	EXPECT_EQ(read.DiffuseAlbedo.B, 0.1f);
	EXPECT_EQ(read.Metallic, 1.0f);
	EXPECT_EQ(read.NormalTexturePath, "n.png");
	EXPECT_EQ(read.Ior, 1.45f);
	EXPECT_TRUE(read.bDoubleSided);
	EXPECT_EQ(read.CullMode, ELegacyCullMode::Back);
	// The derived state.
	EXPECT_TRUE(read.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
	EXPECT_TRUE(read.bAlphaBlend) << "a blended alpha mode blends the raster preview";

	SMaterialFields named;
	ASSERT_TRUE(assets::ReadLegacyMaterialFile(light, {}, named, error)) << error.CStr();
	EXPECT_EQ(named.Name, FString::FromPath(light.stem()))
		<< "no name in the file or the default: the stem, as the library names it";
	EXPECT_EQ(named.Roughness, 0.5f);
	EXPECT_FALSE(named.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));

	// A partial colour keeps the default's other components.
	SMaterialFields partial;
	ASSERT_TRUE(assets::ReadLegacyMaterialFile(dir.Write("light_mat0.frtmat.yml", LightMat0), imported, partial, error))
		<< error.CStr();
	EXPECT_EQ(partial.Emissive.R, 0.75f);
	EXPECT_EQ(partial.Emissive.A, 1.0f);
	EXPECT_EQ(partial.EmissiveIntensity, 50.0f);
}

TEST(LegacyMaterialFile, AVersionOneFileIsReadByTheKeyValueReaderAndAFileNoReaderTakesIsTheNamedDefault)
{
	FRT_TEST_MEMORY_POOL();
	const CLegacyMaterialDir dir;
	const std::filesystem::path legacy = dir.Write(FStringView("Цегла.frtmat"), LegacyV1);
	SMaterialFields read;
	FString error;
	ASSERT_TRUE(assets::ReadLegacyMaterialFile(legacy, {}, read, error)) << error.CStr();
	EXPECT_EQ(read.Roughness, 0.25f);
	EXPECT_EQ(read.DiffuseAlbedo.ToHex(), "#FF8000FF");
	EXPECT_EQ(read.BaseColorTexturePath, "Цегла.png");
	EXPECT_EQ(read.Name, "Цегла");
	EXPECT_TRUE(read.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));

	const SMaterialFields imported = MakeImportedDefault();
	for (const std::filesystem::path& file :
		{ dir.Dir / "Missing.frtmat.yml", dir.Write("Newer.frtmat.yml", "version: 9\nroughness: 0.1\n") })
	{
		SMaterialFields fallback;
		EXPECT_FALSE(assets::ReadLegacyMaterialFile(file, imported, fallback, error));
		EXPECT_TRUE(error.Contains("no legacy material reader")) << error.CStr();
		EXPECT_EQ(fallback.Roughness, imported.Roughness) << "the default, unread";
		EXPECT_EQ(fallback.Name, FString::FromPath(file.stem()));
		EXPECT_TRUE(fallback.bAlphaBlend);
	}
	std::error_code ec;
	EXPECT_FALSE(std::filesystem::exists(dir.Dir / "Missing.frtmat.yml", ec)) << "nothing created";
}

TEST(LegacyMaterialFile, TheReadWritesNothingNotEvenAVersionOneFilesUpgrade)
{
	FRT_TEST_MEMORY_POOL();
	const CLegacyMaterialDir dir;
	const std::filesystem::path legacy = dir.Write(FStringView("Цегла.frtmat.yml"), LegacyV1);
	const std::filesystem::path duck = dir.Write("Duck_mat0.frtmat.yml", DuckMat0);
	const SMaterialFields imported = MakeImportedDefault();
	std::error_code ec;
	const std::filesystem::file_time_type legacyTime = std::filesystem::last_write_time(legacy, ec);

	SMaterialFields read;
	FString error;
	ASSERT_TRUE(assets::ReadLegacyMaterialFile(legacy, imported, read, error)) << error.CStr();
	ASSERT_TRUE(assets::ReadLegacyMaterialFile(duck, imported, read, error)) << error.CStr();
	EXPECT_FALSE(
		assets::ReadLegacyMaterialFile(dir.Dir / FStringView("Нове_mat0.frtmat.yml").ToPath(), imported, read, error));
	EXPECT_EQ(ReadBytes(legacy), std::vector<uint8>(LegacyV1.AsBytes().begin(), LegacyV1.AsBytes().end()))
		<< "a v1 file is not upgraded";
	EXPECT_EQ(std::filesystem::last_write_time(legacy, ec), legacyTime);
	EXPECT_EQ(ReadBytes(duck), std::vector<uint8>(DuckMat0.AsBytes().begin(), DuckMat0.AsBytes().end()));
	EXPECT_FALSE(std::filesystem::exists(dir.Dir / FStringView("Нове_mat0.frtmat.yml").ToPath(), ec))
		<< "a missing file is not created";
}


namespace
{
using namespace frt::test::material_goldens;

SMaterialFieldBlock MakeBlock (FStringView Guid, FStringView Use, uint64 Hash)
{
	SMaterialFieldBlock block;
	block.Guid = *assets::SGuid::Parse(Guid);
	block.Use = Use;
	block.DefaultHash = Hash;
	block.File = "/Project/Цегла 1.frtmat.yml";
	block.Fields.DiffuseAlbedo = SColor(0.8f, 0.45f, 0.25f, 1.0f);
	block.Fields.BaseColorTexturePath = "/Project/Текстури/A \"b\" c\\d.png";
	block.Fields.Roughness = 0.1f;
	block.Fields.AlphaMode = EAlphaMode::Mask;
	block.Fields.bDoubleSided = true;
	block.Fields.Flags << (EMaterialFlags::UseBaseColorTexture + true);
	return block;
}

// One rule of the golden test, checked where it may be broken: a material whose recorded uses carry several defaults.
std::vector<FString> MaterialsWithSeveralDefaults (std::span<const SMaterialUse> Uses)
{
	std::vector<FString> offenders;
	for (const auto& [guid, hashes] : CollectDefaultHashes(Uses))
	{
		if (hashes.size() > 1u)
		{
			offenders.push_back(FString::Format("{} ({} default hashes)", guid.ToString(), hashes.size()));
		}
	}
	return offenders;
}

bool HasPath (const SCommittedMaterial& Material, FStringView MountPath)
{
	return Material.MountPath == MountPath
		|| std::find(Material.FormerPaths.begin(), Material.FormerPaths.end(), MountPath) != Material.FormerPaths.end();
}
}


TEST(MaterialGoldens, TheFieldGoldensWriterAndReaderAgreeByteForByteAndRefuseAMalformedFileByLine)
{
	FRT_TEST_MEMORY_POOL();
	const std::vector<SMaterialFieldBlock> blocks = {
		MakeBlock("0174a075301c40e59e0251559ceca35f", "model:/Project/Моделі/Hero Model.gltf#3", 0x0123456789abcdefull),
		MakeBlock("0174a075301c40e59e0251559ceca35f", UnusedMaterial, 0xa386840526b34507ull),
		MakeBlock("9fc0d4010bbf28b4594072e72b8655ab", "standalone", 0xa386840526b34507ull),
	};
	const FString text = FormatMaterialFields(blocks);
	EXPECT_TRUE(text.Contains("\nDiffuseAlbedo 3f4ccccd 3ee66666 3e800000 3f800000 # 0.8 0.45 0.25 1\n"))
		<< text.CStr();
	EXPECT_TRUE(text.Contains("\nBaseColorTexturePath \"/Project/Текстури/A \\\"b\\\" c\\\\d.png\"\n")) << text.CStr();
	EXPECT_TRUE(text.Contains("\nRoughness 3dcccccd # 0.1\nEmissive")) << text.CStr();
	EXPECT_TRUE(text.Contains("\nAlphaMode mask\n")) << text.CStr();
	EXPECT_TRUE(text.Contains("\nFlags 00000001\n")) << text.CStr();

	std::vector<SMaterialFieldBlock> read;
	FString error;
	ASSERT_TRUE(ReadMaterialFields(text.View(), read, error)) << error.CStr();
	ASSERT_EQ(read.size(), 3u);
	EXPECT_EQ(FormatMaterialFields(read), text);
	EXPECT_EQ(read[0].Use, "model:/Project/Моделі/Hero Model.gltf#3");
	EXPECT_EQ(read[1].Use, UnusedMaterial);
	EXPECT_EQ(read[2].DefaultHash, 0xa386840526b34507ull);
	EXPECT_EQ(read[2].Fields.BaseColorTexturePath, "/Project/Текстури/A \"b\" c\\d.png");
	EXPECT_EQ(read[2].Fields.Roughness, 0.1f);

	// The first block's lines start at line 7 (the header, four comment lines, a blank line), the second's at 31.
	const auto refused = [] (FString Bad, uint32 Line, const char* Why)
	{
		std::vector<SMaterialFieldBlock> out;
		FString message;
		EXPECT_FALSE(ReadMaterialFields(Bad.View(), out, message)) << Why;
		EXPECT_TRUE(message.StartsWith(FString::Format("line {}: ", Line).View())) << Why << ": " << message.CStr();
	};
	refused(text.Replace("# FRT material fields v1", "# FRT material fields v2"), 1u, "another version");
	refused(
		text.Replace("Roughness 3dcccccd # 0.1", "Roughness 3dcccccd # 0.10"), 7u, "a comment that is not the value's");
	refused(text.Replace("Roughness 3dcccccd", "Roughness 3DCCCCCD"), 14u, "uppercase bits");
	refused(text.Replace("AlphaMode mask", "AlphaMode Mask"), 23u, "a misspelt mode");
	refused(text.Replace("\nOcclusionStrength", "\nOcclusionStrengthX"), 22u, "a field misnamed");
	std::vector<SMaterialFieldBlock> reversed = blocks;
	std::swap(reversed[0], reversed[2]);
	refused(FormatMaterialFields(reversed), 31u, "unsorted");
	const SMaterialFieldBlock twice[] = { blocks[2], blocks[2] };
	refused(FormatMaterialFields(twice), 31u, "a key twice");
	std::vector<SMaterialFieldBlock> none;
	EXPECT_FALSE(ReadMaterialFields(text.Replace("\n", "\r\n").View(), none, error))
		<< "CRLF (ReadGoldenText reads a checkout's as LF)";
}

TEST(MaterialGoldens, TheOneDefaultPerMaterialRuleNamesAMaterialWhoseUsesCarryTwoDefaults)
{
	FRT_TEST_MEMORY_POOL();
	std::vector<SMaterialUse> uses(3u);
	uses[0].Guid = *assets::SGuid::Parse("9fc0d4010bbf28b4594072e72b8655ab");
	uses[0].DefaultHash = 1u;
	uses[1] = uses[0];
	uses[1].ModelPath = "/Project/A.gltf";
	EXPECT_TRUE(MaterialsWithSeveralDefaults(uses).empty()) << "two callers, one default";
	uses[2] = uses[0];
	uses[2].DefaultHash = 2u;
	const std::vector<FString> offenders = MaterialsWithSeveralDefaults(uses);
	ASSERT_EQ(offenders.size(), 1u);
	EXPECT_EQ(offenders[0], "9fc0d4010bbf28b4594072e72b8655ab (2 default hashes)");
}

TEST(MaterialFieldGoldenTest, EveryCommittedMaterialAndRecordedUseHasTheBlockTodaysRuntimeReadGives)
{
	FRT_TEST_MEMORY_POOL();
	const bool bUpdate = platform::GetEnvironmentValue("FRT_UPDATE_GOLDENS") == std::optional<FString>(FString("1"));

	struct SExpected
	{
		SMaterialFieldBlock Block;
		bool bDerived = false;   // its material is a legacy file today's runtime reads: the fields were read now
	};
	std::vector<SExpected> expected;
	std::vector<SMaterialUse> allUses;
	std::vector<SCommittedMaterial> allMaterials;
	FString counts;
	for (const FStringLiteral name : Templates)
	{
		const assets::CMountTable mounts = ResolveTemplateMounts(name);
		std::vector<SCommittedMaterial> materials;
		FString error;
		ASSERT_TRUE(FindCommittedMaterials(mounts, materials, error)) << error.CStr();
		ASSERT_FALSE(materials.empty()) << name.CStr() << ": no committed material";

		const std::optional<FString> usesText = ReadGoldenText(GetMaterialUsesPath(name));
		ASSERT_TRUE(usesText.has_value()) << FString::FromPath(GetMaterialUsesPath(name)).CStr();
		std::vector<SMaterialUse> uses;
		ASSERT_TRUE(ReadMaterialUses(usesText->View(), uses, error)) << name.CStr() << ": " << error.CStr();
		ASSERT_FALSE(uses.empty()) << name.CStr() << ": the recording holds no use";

		const auto findMaterial = [&] (const assets::SGuid& Guid) -> const SCommittedMaterial*
		{
			const auto it = std::find_if(
				materials.begin(), materials.end(), [&] (const SCommittedMaterial& M) { return M.Guid == Guid; });
			return it != materials.end() ? &*it : nullptr;
		};
		const auto add =
			[&] (const SCommittedMaterial& Material, FString Use, uint64 Hash, const SMaterialFields& Default)
		{
			SExpected entry;
			entry.Block.Guid = Material.Guid;
			entry.Block.Use = std::move(Use);
			entry.Block.DefaultHash = Hash;
			entry.Block.File = Material.MountPath;
			const bool bKnown = std::any_of(
				expected.begin(), expected.end(), [&] (const SExpected& E) { return E.Block.HasKeyOf(entry.Block); });
			if (bKnown)
			{
				return;
			}
			if (IsLegacyRuntimeMaterial(Material.File))
			{
				SMaterialFields read;
				FString readError;
				ASSERT_TRUE(assets::ReadLegacyMaterialFile(Material.File, Default, read, readError))
					<< readError.CStr();
				// The block's fields as the legacy runtime held them: its texture strings resolved against the material's file.
				SMaterialFields fields = read;
				ASSERT_TRUE(ToMountTextures(fields, Material.File, mounts, readError))
					<< Material.MountPath.CStr() << ": " << readError.CStr();
				entry.Block.Fields = std::move(fields);
				entry.bDerived = true;
			}
			expected.push_back(std::move(entry));
		};

		for (const SMaterialUse& use : uses)
		{
			const SCommittedMaterial* material = findMaterial(use.Guid);
			ASSERT_NE(material, nullptr) << name.CStr() << ": the use of " << use.MaterialPath.CStr() << " names "
				<< (use.Guid.IsValid() ? use.Guid.ToString() : FString("no GUID (-)")).CStr()
				<< ", no committed material";
			EXPECT_TRUE(HasPath(*material, use.MaterialPath.View()))
				<< name.CStr() << ": " << use.MaterialPath.CStr() << " is neither the path nor a former path of "
				<< material->MountPath.CStr();
			add(*material, DescribeCaller(use), use.DefaultHash, MakeRecordedDefault(use));
		}
		uint32 unused = 0u;
		for (const SCommittedMaterial& material : materials)
		{
			if (std::none_of(
				uses.begin(), uses.end(), [&] (const SMaterialUse& Use) { return Use.Guid == material.Guid; }))
			{
				add(material, FString(UnusedMaterial), GetUnusedMaterialHash(), SMaterialFields {});
				++unused;
			}
		}
		counts += FString::Format(
			"{}{}: {} materials, {} uses, {} unused", counts.IsEmpty() ? "" : "; ", name, materials.size(), uses.size(),
			unused);
		allUses.insert(allUses.end(), uses.begin(), uses.end());
		allMaterials.insert(allMaterials.end(), materials.begin(), materials.end());
	}

	// M7 decision 5: the runtime that was recorded gave a material the first default it was asked for with, so its uses must agree.
	const std::vector<FString> offenders = MaterialsWithSeveralDefaults(allUses);
	EXPECT_TRUE(offenders.empty())
		<< "STOP (M7, piece G7): materials whose recorded uses pass different defaults, which the recorded "
			"runtime would merge (decision 5); the orchestrator decides before R7 starts: "
		<< offenders.front().CStr();

	std::sort(
		expected.begin(), expected.end(),
		[] (const SExpected& A, const SExpected& B) { return A.Block.IsBefore(B.Block); });
	const uint32 derived = static_cast<uint32>(
		std::count_if(expected.begin(), expected.end(), [] (const SExpected& E) { return E.bDerived; }));
	if (bUpdate)
	{
		ASSERT_EQ(derived, expected.size())
			<< "a migrated material's block cannot be read by the legacy runtime any more: the golden is a "
				"frozen record (FRT_UPDATE_GOLDENS=1 writes it only while every material is a v1-v3 .frtmat.yml)";
		std::vector<SMaterialFieldBlock> blocks;
		for (const SExpected& entry : expected)
		{
			blocks.push_back(entry.Block);
		}
		FString error;
		ASSERT_TRUE(
			platform::WriteFileAtomic(GetMaterialFieldsPath(), FormatMaterialFields(blocks).View(), true, &error))
			<< error.CStr();
		std::printf("[ golden   ] wrote %s\n", FString::FromPath(GetMaterialFieldsPath()).CStr());
	}

	const std::optional<FString> goldenText = ReadGoldenText(GetMaterialFieldsPath());
	ASSERT_TRUE(goldenText.has_value()) << "no golden: FRT_UPDATE_GOLDENS=1 writes it";
	std::vector<SMaterialFieldBlock> golden;
	FString error;
	ASSERT_TRUE(ReadMaterialFields(goldenText->View(), golden, error)) << error.CStr();
	EXPECT_EQ(FormatMaterialFields(golden), *goldenText) << "the golden reads back and writes again byte for byte";

	for (const SExpected& entry : expected)
	{
		const auto it = std::find_if(
			golden.begin(), golden.end(),
			[&] (const SMaterialFieldBlock& Block) { return Block.HasKeyOf(entry.Block); });
		if (it == golden.end())
		{
			ADD_FAILURE() << "no block for " << entry.Block.Guid.ToString().CStr() << " (" << entry.Block.File.CStr()
				<< ") use " << entry.Block.Use.CStr()
				<< FString::Format(" default {:016x}", entry.Block.DefaultHash).CStr();
			continue;
		}
		if (entry.bDerived)
		{
			EXPECT_EQ(FormatMaterialFieldBlock(*it), FormatMaterialFieldBlock(entry.Block))
				<< "the legacy runtime reads " << entry.Block.File.CStr()
				<< " otherwise now (FRT_UPDATE_GOLDENS=1 while every material is legacy)";
		}
	}
	// While every block is read now, the golden is exactly the blocks today's uses and unused materials ask for: one no
	// entry keys any more (a use the recordings lost since, or the unused block of a material that gained a use) is stale,
	// and FRT_UPDATE_GOLDENS=1 drops it. Once a material is migrated the golden is a frozen record that update mode no
	// longer writes, and a block of a use since gone stays the record of what the legacy path read for it.
	const bool bRewritable = derived == expected.size();
	for (const SMaterialFieldBlock& block : golden)
	{
		EXPECT_TRUE(std::any_of(
			allMaterials.begin(), allMaterials.end(),
			[&] (const SCommittedMaterial& M) { return M.Guid == block.Guid; }))
			<< "the golden's block for " << block.Guid.ToString().CStr() << " (" << block.File.CStr()
			<< ") names no committed material";
		if (bRewritable)
		{
			EXPECT_TRUE(std::any_of(
				expected.begin(), expected.end(), [&] (const SExpected& E) { return E.Block.HasKeyOf(block); }))
				<< "the golden's block for " << block.Guid.ToString().CStr() << " (" << block.File.CStr() << ") use "
				<< block.Use.CStr() << FString::Format(" default {:016x}", block.DefaultHash).CStr()
				<< " is no recorded use's and no unused material's any "
					"more (FRT_UPDATE_GOLDENS=1 drops it)";
		}
	}
	std::printf(
		"[ golden   ] %s; %u blocks, %u read now by the legacy runtime, %u from the frozen record\n", counts.CStr(),
		static_cast<uint32>(expected.size()), derived, static_cast<uint32>(expected.size()) - derived);
}
#else
TEST(LegacyMaterialFile, IsADevTool)
{
	GTEST_SKIP()
		<< "the legacy material read is a dev tool since D7 (only the migrations and the field golden read a legacy "
			"file)";
}

TEST(MaterialFieldGoldenTest, IsADevTool)
{
	GTEST_SKIP() << "the field golden reads the material-use recordings, whose reader is a dev tool (decision 9)";
}
#endif
