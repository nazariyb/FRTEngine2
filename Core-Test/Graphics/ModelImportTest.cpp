// Model import through Assimp (ImportGltfScene over AssimpRecordingIo's I/O system, the one Assimp I/O system since M9a
// decision 18; since module ABI 10 Translate's import, the runtime importing no model): the model and its side files are
// opened by their UTF-16 names - a non-ASCII model and buffer, a percent-encoded buffer URI, files another program holds
// open for writing - and the materials v9's runtime imported from it (LegacyModelImportForTest.h's ImportLegacyMaterial,
// what the frozen goldens recorded) keep texture paths with '/', relative to the model, a percent-encoded URI naming the
// file it encodes; the import writes nothing: the model's directory - its listing and every file's bytes - is unchanged.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "Assets/Builders/LegacyModelImportForTest.h"

#include <array>
#include <filesystem>
#include <map>
#include <optional>
#include <system_error>
#include <vector>

#include "Containers/String.h"
#include "Platform/Platform.h"

#include <Windows.h>

using namespace frt;
using namespace frt::assets;
using namespace frt::graphics;
using namespace frt::test::models;


namespace
{
// One triangle drawn twice: material 0 names a texture of its own (a non-ASCII URI, as authored),
// material 1 has no texture. The vertices are in a side file, which Assimp opens
// through the same IO handler as the model.
constexpr FStringLiteral TriangleGltf = R"json({
	"asset": { "version": "2.0" },
	"scene": 0,
	"scenes": [ { "nodes": [ 0 ] } ],
	"nodes": [ { "mesh": 0 } ],
	"meshes": [ { "primitives": [
		{ "attributes": { "POSITION": 0, "NORMAL": 1 }, "material": 0 },
		{ "attributes": { "POSITION": 0, "NORMAL": 1 }, "material": 1 } ] } ],
	"materials": [
		{ "name": "Цегла", "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 } } },
		{ "pbrMetallicRoughness": { "baseColorFactor": [ 1, 1, 1, 1 ] } } ],
	"textures": [ { "source": 0 } ],
	"images": [ { "uri": "textures/Текстура.png" } ],
	"buffers": [ { "uri": "triangle.bin", "byteLength": 72 } ],
	"bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 72 } ],
	"accessors": [
		{ "bufferView": 0, "byteOffset": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
		{ "bufferView": 0, "byteOffset": 36, "componentType": 5126, "count": 3, "type": "VEC3" } ]
}
)json";

// Percent-encoded image URIs, as glTF exporters write them (Blender encodes every character outside
// the URI set). Material 0's base colour is "Brick Wall.png" and material 1's "Текстура.png";
// material 1's normal texture is a file named exactly as its URI is spelled (as is "RawA.png", what
// it would decode to), and material 0's has no file at all.
constexpr FStringLiteral EncodedUriGltf = R"json({
	"asset": { "version": "2.0" },
	"scene": 0,
	"scenes": [ { "nodes": [ 0 ] } ],
	"nodes": [ { "mesh": 0 } ],
	"meshes": [ { "primitives": [
		{ "attributes": { "POSITION": 0, "NORMAL": 1 }, "material": 0 },
		{ "attributes": { "POSITION": 0, "NORMAL": 1 }, "material": 1 } ] } ],
	"materials": [
		{ "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 } }, "normalTexture": { "index": 2 } },
		{ "pbrMetallicRoughness": { "baseColorTexture": { "index": 1 } }, "normalTexture": { "index": 3 } } ],
	"textures": [ { "source": 0 }, { "source": 1 }, { "source": 2 }, { "source": 3 } ],
	"images": [
		{ "uri": "textures/Brick%20Wall.png" },
		{ "uri": "textures/%D0%A2%D0%B5%D0%BA%D1%81%D1%82%D1%83%D1%80%D0%B0.png" },
		{ "uri": "textures/Missing%20File.png" },
		{ "uri": "textures/Raw%41.png" } ],
	"buffers": [ { "uri": "triangle.bin", "byteLength": 72 } ],
	"bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 72 } ],
	"accessors": [
		{ "bufferView": 0, "byteOffset": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
		{ "bufferView": 0, "byteOffset": 36, "componentType": 5126, "count": 3, "type": "VEC3" } ]
}
)json";

// Positions, then normals.
constexpr std::array<float, 18> TriangleVertices = {
	0.0f, 0.0f, 0.0f,   1.0f, 0.0f, 0.0f,   0.0f, 1.0f, 0.0f,
	0.0f, 0.0f, 1.0f,   0.0f, 0.0f, 1.0f,   0.0f, 0.0f, 1.0f,
};


// In a directory of this process's own (PlatformTest.cpp has the reasons) whose name has Cyrillic,
// CJK, a character outside the BMP (a surrogate pair in UTF-16) and an unpaired surrogate (U+D800
// as WTF-8): Windows allows it, and Assimp's own IO handler turns it into U+FFFD and finds nothing.
class ModelImportTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		FString name("FRT Модель 模型 😀 \xED\xA0\x80 ");
		name.AppendNumber(GetCurrentProcessId());
		Dir = std::filesystem::temp_directory_path() / name.ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		ASSERT_TRUE(std::filesystem::create_directories(Dir, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
	}

	virtual void TearDown () override
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
	}

	// The vertices, as the side file the glTF names.
	static bool WriteTriangleBuffer (const std::filesystem::path& Path)
	{
		return platform::WriteFileText(
			Path, FStringView(reinterpret_cast<const char*>(TriangleVertices.data()), sizeof(TriangleVertices)));
	}

	std::filesystem::path Dir;
};


// Every file below Root with its bytes, by its path relative to Root: a directory "unchanged" compares equal.
std::map<FString, std::vector<uint8>> SnapshotFiles (const std::filesystem::path& Root)
{
	std::map<FString, std::vector<uint8>> files;
	std::error_code ec;
	for (std::filesystem::recursive_directory_iterator it(Root, ec), end; !ec && it != end; it.increment(ec))
	{
		if (it->is_regular_file(ec))
		{
			std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(it->path());
			files.emplace(
				FString::FromPath(it->path().lexically_relative(Root), EPathStyle::Generic),
				bytes ? std::move(*bytes) : std::vector<uint8>());
		}
	}
	return files;
}


// A file held open the way a program that is still writing it holds it (an exporter, a sync client):
// for writing, with readers let in.
class CWriterHandle
{
public:
	explicit CWriterHandle (const std::filesystem::path& Path)
		: Handle(CreateFileW(
			Path.c_str(),
			GENERIC_WRITE,
			FILE_SHARE_READ,
			nullptr,
			OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL,
			nullptr))
	{}

	~CWriterHandle ()
	{
		if (IsOpen())
		{
			CloseHandle(Handle);
		}
	}

	CWriterHandle (const CWriterHandle&) = delete;
	CWriterHandle& operator= (const CWriterHandle&) = delete;

	bool IsOpen () const { return Handle != INVALID_HANDLE_VALUE; }

private:
	HANDLE Handle;
};
}


TEST_F(ModelImportTest, NonAsciiModelLoadsWithItsImportedMaterialsAndWritesNoMaterialFile)
{
	FRT_TEST_MEMORY_POOL();
	const std::filesystem::path modelPath = Dir / u8"Трикутник.gltf";
	ASSERT_TRUE(platform::WriteFileText(modelPath, TriangleGltf));
	ASSERT_TRUE(WriteTriangleBuffer(Dir / "triangle.bin"));
	const std::map<FString, std::vector<uint8>> before = SnapshotFiles(Dir);

	CGltfScene scene;
	FString error;
	ASSERT_TRUE(ImportModelScene(modelPath, scene, error)) << error.CStr();

	SModelStreams streams;
	ASSERT_TRUE(ConvertModel(*scene.Get(), SModelConvertOptions {}, streams, error)) << error.CStr();
	EXPECT_FALSE(streams.Sections.empty());
	// Assimp appends a default material for meshes without one.
	ASSERT_GE(scene.Get()->mNumMaterials, 2u);
	const SMaterialFields brick = ImportLegacyMaterial(*scene.Get(), 0u, modelPath);
	const SMaterialFields plain = ImportLegacyMaterial(*scene.Get(), 1u, modelPath);
	EXPECT_EQ(brick.Name, "Цегла");
	EXPECT_EQ(brick.BaseColorTexturePath, "textures/Текстура.png");
	EXPECT_TRUE(brick.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
	EXPECT_TRUE(plain.BaseColorTexturePath.IsEmpty());
	EXPECT_FALSE(std::filesystem::exists(Dir / u8"Трикутник_mat0.frtmat.yml"));
	EXPECT_FALSE(std::filesystem::exists(Dir / u8"Трикутник_mat1.frtmat.yml"));
	EXPECT_EQ(SnapshotFiles(Dir), before) << "the load writes nothing: the listing and the bytes are unchanged";
}

TEST_F(ModelImportTest, PercentEncodedTextureUrisNameTheFilesTheyEncodeAndNoMaterialFileIsWritten)
{
	FRT_TEST_MEMORY_POOL();
	const std::filesystem::path modelPath = Dir / "Wall.gltf";
	ASSERT_TRUE(platform::WriteFileText(modelPath, EncodedUriGltf));
	ASSERT_TRUE(WriteTriangleBuffer(Dir / "triangle.bin"));
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::create_directories(Dir / "textures", ec));
	for (const std::filesystem::path name : { u8"Brick Wall.png", u8"Текстура.png", u8"Raw%41.png", u8"RawA.png" })
	{
		ASSERT_TRUE(platform::WriteFileText(Dir / "textures" / name, {}));
	}
	const std::map<FString, std::vector<uint8>> before = SnapshotFiles(Dir);

	CGltfScene scene;
	FString error;
	ASSERT_TRUE(ImportModelScene(modelPath, scene, error)) << error.CStr();

	ASSERT_GE(scene.Get()->mNumMaterials, 2u);
	const SMaterialFields first = ImportLegacyMaterial(*scene.Get(), 0u, modelPath);
	const SMaterialFields second = ImportLegacyMaterial(*scene.Get(), 1u, modelPath);
	EXPECT_EQ(first.BaseColorTexturePath, "textures/Brick Wall.png");
	EXPECT_EQ(second.BaseColorTexturePath, "textures/Текстура.png");
	// Decoded only to find a file: a name that is one as written stays, and so does one that names
	// no file either way.
	EXPECT_EQ(second.NormalTexturePath, "textures/Raw%41.png");
	EXPECT_EQ(first.NormalTexturePath, "textures/Missing%20File.png");

	EXPECT_FALSE(std::filesystem::exists(Dir / "Wall_mat1.frtmat.yml"));
	EXPECT_EQ(SnapshotFiles(Dir), before) << "the load writes nothing: the listing and the bytes are unchanged";
}

TEST_F(ModelImportTest, PercentEncodedBufferUriOpens)
{
	FRT_TEST_MEMORY_POOL();
	// "вершини 1.bin": Assimp hands the URI to the IO handler as written.
	FString gltf(TriangleGltf);
	ASSERT_EQ(gltf.ReplaceInline("triangle.bin", "%D0%B2%D0%B5%D1%80%D1%88%D0%B8%D0%BD%D0%B8%201.bin"), 1u);
	const std::filesystem::path modelPath = Dir / "Triangle.gltf";
	ASSERT_TRUE(platform::WriteFileText(modelPath, gltf));
	ASSERT_TRUE(WriteTriangleBuffer(Dir / u8"вершини 1.bin"));

	CGltfScene scene;
	FString error;
	ASSERT_TRUE(ImportModelScene(modelPath, scene, error)) << error.CStr();

	SModelStreams streams;
	ASSERT_TRUE(ConvertModel(*scene.Get(), SModelConvertOptions {}, streams, error)) << error.CStr();
	EXPECT_FALSE(streams.Sections.empty());
	EXPECT_FALSE(streams.Vertices.empty());
}

TEST_F(ModelImportTest, ModelOpensWhileAnotherProgramWritesIt)
{
	FRT_TEST_MEMORY_POOL();
	const std::filesystem::path modelPath = Dir / "Triangle.gltf";
	ASSERT_TRUE(platform::WriteFileText(modelPath, TriangleGltf));
	ASSERT_TRUE(WriteTriangleBuffer(Dir / "triangle.bin"));
	const CWriterHandle modelWriter(modelPath);
	const CWriterHandle bufferWriter(Dir / "triangle.bin");
	ASSERT_TRUE(modelWriter.IsOpen() && bufferWriter.IsOpen());

	CGltfScene scene;
	FString error;
	ASSERT_TRUE(ImportModelScene(modelPath, scene, error)) << error.CStr();

	SModelStreams streams;
	ASSERT_TRUE(ConvertModel(*scene.Get(), SModelConvertOptions {}, streams, error)) << error.CStr();
	EXPECT_FALSE(streams.Sections.empty());
	EXPECT_FALSE(streams.Vertices.empty());
}
