// The legacy material read (Assets/Meta/LegacyMaterialReader.h; AssetManager-Design §14.1; M7 decisions 15, 36; piece G7),
// which the field golden is written from. Invariants: ReadLegacyMaterialFile is the legacy library's read, name and derive -
// the whole default copied, the file's keys over it (a v2 or v3 file by the YAML reader, a v1 file by the key:value
// reader), the name from the stem while none, the derived state; a file no reader takes is the named, derived default and
// false; it writes nothing; the library hands out exactly what it gives, and its create and upgrade writes still write
// what they always wrote. Legacy reading uses committed bytes in a temp directory with a non-ASCII name.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <system_error>
#include <vector>

#include "Assets/Meta/LegacyMaterialReader.h"
#include "Containers/String.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialLibrary.h"
#include "Graphics/Render/Serializers/MaterialSerializers.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

#if FRT_WITH_DEV_TOOLS
#include "Graphics/Render/MaterialApply.h"
#endif

using namespace frt;
using namespace frt::graphics;


namespace
{
// A directory of this process's own, with a non-ASCII name.
class CLegacyMaterialDir
{
public:
	CLegacyMaterialDir ()
		: Dir(std::filesystem::temp_directory_path() / FString::Format("FRT Матеріал 材质 {}", platform::GetCurrentProcessId()).ToPath())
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
constexpr FStringLiteral DuckMat0 = "version: 2\nname: blinn3-fx\n\nshaders:\n  vertex: VertexShader\n  pixel: PixelShader\n\n"
	"albedo:\n  texture: DuckCM.png\n\nroughness: 0.9\n";
// BASE's bytes of Templates/Demo/Content/Light/light_mat0.frtmat.yml (v2, no name of its own: a partial colour).
constexpr FStringLiteral LightMat0 = "version: 2\nname: light_mat0\n\nemissive:\n  color: { r: 0.75, g: 0.3, b: 0.1 }\n  intensity: 50\n";
// A v1 key:value file with no name, read by the legacy text reader (and upgraded by the library on load).
constexpr FStringLiteral LegacyV1 = "version: 1\nroughness: 0.25\ncolor: #FF8000\nalpha_blend: no\nbase_color_texture: Цегла.png\n";

// An imported default with every field set, alpha blended, and runtime members of its own.
SMaterial MakeImportedDefault ()
{
	SMaterial m;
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
	m.Version = 7u;
	m.RuntimeIndex = 3u;
	m.CullMode = ECullMode::Back;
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
	const std::filesystem::path light = dir.Write(FStringView("Світло_mat0.frtmat.yml"), "version: 3\nroughness: 0.5\n");
	const SMaterial imported = MakeImportedDefault();

	SMaterial read;
	FString error;
	ASSERT_TRUE(assets::ReadLegacyMaterialFile(duck, imported, read, error)) << error.CStr();
	EXPECT_TRUE(error.IsEmpty());
	EXPECT_EQ(read.SourcePath, duck);
	EXPECT_EQ(read.Name, "blinn3-fx") << "the file's own name";
	EXPECT_EQ(read.BaseColorTexturePath, "DuckCM.png");
	EXPECT_EQ(read.Roughness, 0.9f);
	// The default's fields the file does not hold, runtime members included.
	EXPECT_EQ(read.DiffuseAlbedo.B, 0.1f);
	EXPECT_EQ(read.Metallic, 1.0f);
	EXPECT_EQ(read.NormalTexturePath, "n.png");
	EXPECT_EQ(read.Ior, 1.45f);
	EXPECT_TRUE(read.bDoubleSided);
	EXPECT_EQ(read.RuntimeIndex, 3u);
	EXPECT_EQ(read.CullMode, ECullMode::Back);
	// The derived state.
	EXPECT_TRUE(read.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
	EXPECT_TRUE(read.bAlphaBlend) << "a blended alpha mode blends the raster preview";
	EXPECT_EQ(read.Version, 8u) << "the default's Version + 1";
	EXPECT_EQ(read.LastWriteTime, imported.LastWriteTime) << "not read: the library takes it after its writes";

	SMaterial named;
	ASSERT_TRUE(assets::ReadLegacyMaterialFile(light, {}, named, error)) << error.CStr();
	EXPECT_EQ(named.Name, FString::FromPath(light.stem())) << "no name in the file or the default: the stem, as the library names it";
	EXPECT_EQ(named.Roughness, 0.5f);
	EXPECT_FALSE(named.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
	EXPECT_EQ(named.Version, 2u);

	// A partial colour keeps the default's other components.
	SMaterial partial;
	ASSERT_TRUE(assets::ReadLegacyMaterialFile(dir.Write("light_mat0.frtmat.yml", LightMat0), imported, partial, error)) << error.CStr();
	EXPECT_EQ(partial.Emissive.R, 0.75f);
	EXPECT_EQ(partial.Emissive.A, 1.0f);
	EXPECT_EQ(partial.EmissiveIntensity, 50.0f);
}

TEST(LegacyMaterialFile, AVersionOneFileIsReadByTheKeyValueReaderAndAFileNoReaderTakesIsTheNamedDefault)
{
	FRT_TEST_MEMORY_POOL();
	const CLegacyMaterialDir dir;
	const std::filesystem::path legacy = dir.Write(FStringView("Цегла.frtmat"), LegacyV1);
	SMaterial read;
	FString error;
	ASSERT_TRUE(assets::ReadLegacyMaterialFile(legacy, {}, read, error)) << error.CStr();
	EXPECT_EQ(read.Roughness, 0.25f);
	EXPECT_EQ(read.DiffuseAlbedo.ToHex(), "#FF8000FF");
	EXPECT_EQ(read.BaseColorTexturePath, "Цегла.png");
	EXPECT_EQ(read.Name, "Цегла");
	EXPECT_TRUE(read.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));

	const SMaterial imported = MakeImportedDefault();
	for (const std::filesystem::path& file : { dir.Dir / "Missing.frtmat.yml", dir.Write("Newer.frtmat.yml", "version: 9\nroughness: 0.1\n") })
	{
		SMaterial fallback;
		EXPECT_FALSE(assets::ReadLegacyMaterialFile(file, imported, fallback, error));
		EXPECT_TRUE(error.Contains("no legacy material reader")) << error.CStr();
		EXPECT_EQ(fallback.Roughness, imported.Roughness) << "the default, unread";
		EXPECT_EQ(fallback.Name, FString::FromPath(file.stem()));
		EXPECT_EQ(fallback.Version, imported.Version + 1u);
		EXPECT_TRUE(fallback.bAlphaBlend);
	}
	std::error_code ec;
	EXPECT_FALSE(std::filesystem::exists(dir.Dir / "Missing.frtmat.yml", ec)) << "nothing created";
}

TEST(LegacyMaterialFile, TheReadWritesNothingAndTheLibraryHandsOutWhatItGivesWithItsOldWritesAroundIt)
{
	FRT_TEST_MEMORY_POOL();
	const CLegacyMaterialDir dir;
	const std::filesystem::path legacy = dir.Write(FStringView("Цегла.frtmat.yml"), LegacyV1);
	const std::filesystem::path duck = dir.Write("Duck_mat0.frtmat.yml", DuckMat0);
	const SMaterial imported = MakeImportedDefault();

	// The read alone writes nothing, not even the v1 file's upgrade.
	SMaterial read;
	FString error;
	ASSERT_TRUE(assets::ReadLegacyMaterialFile(legacy, imported, read, error)) << error.CStr();
	EXPECT_EQ(ReadBytes(legacy), std::vector<uint8>(LegacyV1.AsBytes().begin(), LegacyV1.AsBytes().end()));

	// What the library's upgrade and create always wrote: the caller's default with the file's keys over it, before the name
	// and the derived state (the YAML writer of today, over a copy of the v1 read; the default itself for a missing file).
	SMaterial upgradeExpected = imported;
	ASSERT_TRUE(CMaterialLegacyTextSerializer().Read(legacy, upgradeExpected));
	const std::filesystem::path upgradeReference = dir.Dir / "upgrade-reference.yml";
	ASSERT_TRUE(CMaterialYamlSerializer().Write(upgradeReference, upgradeExpected));
	const std::filesystem::path createReference = dir.Dir / "create-reference.yml";
	ASSERT_TRUE(CMaterialYamlSerializer().Write(createReference, imported));

	SMaterial duckRead;
	ASSERT_TRUE(assets::ReadLegacyMaterialFile(duck, imported, duckRead, error)) << error.CStr();
	CMaterialLibrary library;
	const std::filesystem::path created = dir.Dir / FStringView("Нове_mat0.frtmat.yml").ToPath();
	const memory::TRefShared<SMaterial> fromLibrary[] = {
		library.LoadOrCreateMaterial(legacy, imported),
		library.LoadOrCreateMaterial(duck, imported),
		library.LoadOrCreateMaterial(created, imported),
	};
	const SMaterial* const expected[] = { &read, &duckRead, nullptr };
	for (uint32 i = 0u; i < 2u; ++i)
	{
		const SMaterial& got = *fromLibrary[i];
		const SMaterial& want = *expected[i];
#if FRT_WITH_DEV_TOOLS
		const std::optional<FString> diff = DiffMaterialFields(got, want);
		EXPECT_FALSE(diff.has_value()) << (diff ? diff->CStr() : "");
#endif
		EXPECT_EQ(got.Roughness, want.Roughness);
		EXPECT_EQ(got.BaseColorTexturePath, want.BaseColorTexturePath);
		EXPECT_EQ(got.Name, want.Name);
		EXPECT_EQ(got.Version, want.Version);
		EXPECT_EQ(got.Flags.Flags, want.Flags.Flags);
		EXPECT_EQ(got.bAlphaBlend, want.bAlphaBlend);
		EXPECT_EQ(got.SourcePath, want.SourcePath);
	}
	EXPECT_EQ(ReadBytes(legacy), ReadBytes(upgradeReference)) << "the v1 file upgraded as it always was";
	EXPECT_EQ(ReadBytes(created), ReadBytes(createReference)) << "the missing file created as it always was";
	EXPECT_EQ(ReadBytes(duck), std::vector<uint8>(DuckMat0.AsBytes().begin(), DuckMat0.AsBytes().end())) << "a v2 file is not written";
	EXPECT_EQ(fromLibrary[2]->Name, FString::FromPath(created.stem()));
}

