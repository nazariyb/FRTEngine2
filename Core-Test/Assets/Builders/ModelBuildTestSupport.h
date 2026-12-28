#pragma once

// What K9b's model build tests share (M9a piece K9b: GltfTranslateTest, MeshBuilderTest, ModelBuilderTest,
// ModelBuildBenchmarkTest): synthetic glTFs written by the tests, a scratch project with non-ASCII paths over the real
// CRegistry and CBuildService with a DDC of its own (never the machine's), the reads of a step's published values and of
// a record's Translate step's intermediate (its BuildState entry's DDC locations), and a build context for one direct step
// (the importer's Translate, a builder's Build) over bytes in memory.

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Rules/RulesTestUtils.h"

#include "Assets/AssetId.h"
#include "Assets/AssetRegistry.h"
#include "Assets/BuildState.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Types/MeshContentsLine.h"
#include "Assets/Types/MeshTypes.h"
#include "BuildConfig.h"
#include "EnginePaths.h"
#include "Hash/Compression.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"


namespace frt::test::models
{
// ---------------- Synthetic glTFs ----------------


// One primitive of a synthetic glTF (triangles): per-vertex attributes (empty: absent) and its indices.
struct SGltfPrimitive
{
	std::vector<float> Positions;   // x y z
	std::vector<float> Normals;     // x y z
	std::vector<float> Uvs;         // u v
	std::vector<float> Tangents;    // x y z w
	std::vector<uint32> Indices;
	int32 Material = -1;   // the glTF material index; -1: none
};


struct SGltfMaterialDesc
{
	FString Name;   // empty: unnamed (no "name" member)
	float BaseColor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	float Metallic = 1.0f;
	float Roughness = 1.0f;
	FString BaseColorUri;   // an image URI as written; empty: no base colour texture
};


// Mesh i is node i's; the default scene holds the nodes in this order. One buffer, BufferUri.
struct SGltfDesc
{
	std::vector<std::vector<SGltfPrimitive>> Meshes;
	std::vector<SGltfMaterialDesc> Materials;
	FString BufferUri = FString("buffer.bin");
};


inline void AppendJsonNumber (FString& Out, double Value)
{
	char text[64];
	const std::to_chars_result result = std::to_chars(text, text + sizeof(text), Value);
	Out.Append(FStringView(text, static_cast<uint32>(result.ptr - text)));
}

inline void AppendJsonFloats (FString& Out, std::span<const float> Values)
{
	Out += '[';
	for (size_t i = 0u; i < Values.size(); ++i)
	{
		if (i > 0u)
		{
			Out += ',';
		}
		AppendJsonNumber(Out, Values[i]);
	}
	Out += ']';
}

/**
 * Desc as glTF 2.0 JSON, its buffer's bytes into OutBuffer: each attribute and each index list a buffer view and an
 * accessor of its own (float VEC2/VEC3/VEC4; uint32 indices), POSITION with its min and max; a material with a base colour
 * texture gets a texture and an image of its own.
 */
inline FString WriteGltfJson (const SGltfDesc& Desc, std::vector<uint8>& OutBuffer)
{
	OutBuffer.clear();
	FString views;
	FString accessors;
	uint32 viewCount = 0u;
	const auto addView = [&] (const void* Data, size_t Bytes)
	{
		while (OutBuffer.size() % 4u != 0u)
		{
			OutBuffer.push_back(0u);
		}
		const size_t offset = OutBuffer.size();
		OutBuffer.resize(offset + Bytes);
		if (Bytes > 0u)
		{
			std::memcpy(OutBuffer.data() + offset, Data, Bytes);
		}
		views.AppendFormat(
			"{}{{\"buffer\":0,\"byteOffset\":{},\"byteLength\":{}}}", viewCount > 0u ? "," : "", offset, Bytes);
		return viewCount++;
	};
	uint32 accessorCount = 0u;
	const auto addFloats = [&] (const std::vector<float>& Values, uint32 Components, FStringView Type, bool bMinMax)
	{
		const uint32 view = addView(Values.data(), Values.size() * sizeof(float));
		const size_t count = Values.size() / Components;
		accessors.AppendFormat(
			"{}{{\"bufferView\":{},\"componentType\":5126,\"count\":{},\"type\":\"{}\"", accessorCount > 0u ? "," : "",
			view, count, Type);
		if (bMinMax && count > 0u)
		{
			std::vector<float> min(Values.begin(), Values.begin() + Components);
			std::vector<float> max = min;
			for (size_t v = 0u; v < count; ++v)
			{
				for (uint32 c = 0u; c < Components; ++c)
				{
					min[c] = (std::min)(min[c], Values[v * Components + c]);
					max[c] = (std::max)(max[c], Values[v * Components + c]);
				}
			}
			accessors += ",\"min\":";
			AppendJsonFloats(accessors, min);
			accessors += ",\"max\":";
			AppendJsonFloats(accessors, max);
		}
		accessors += '}';
		return accessorCount++;
	};
	const auto addIndices = [&] (const std::vector<uint32>& Indices)
	{
		const uint32 view = addView(Indices.data(), Indices.size() * sizeof(uint32));
		accessors.AppendFormat(
			"{}{{\"bufferView\":{},\"componentType\":5125,\"count\":{},\"type\":\"SCALAR\"}}",
			accessorCount > 0u ? "," : "", view, Indices.size());
		return accessorCount++;
	};

	FString meshes;
	for (size_t m = 0u; m < Desc.Meshes.size(); ++m)
	{
		meshes.AppendFormat("{}{{\"primitives\":[", m > 0u ? "," : "");
		for (size_t p = 0u; p < Desc.Meshes[m].size(); ++p)
		{
			const SGltfPrimitive& primitive = Desc.Meshes[m][p];
			FString attributes = FString::Format("\"POSITION\":{}", addFloats(primitive.Positions, 3u, "VEC3", true));
			if (!primitive.Normals.empty())
			{
				attributes.AppendFormat(",\"NORMAL\":{}", addFloats(primitive.Normals, 3u, "VEC3", false));
			}
			if (!primitive.Uvs.empty())
			{
				attributes.AppendFormat(",\"TEXCOORD_0\":{}", addFloats(primitive.Uvs, 2u, "VEC2", false));
			}
			if (!primitive.Tangents.empty())
			{
				attributes.AppendFormat(",\"TANGENT\":{}", addFloats(primitive.Tangents, 4u, "VEC4", false));
			}
			meshes.AppendFormat(
				"{}{{\"attributes\":{{{}}},\"indices\":{}", p > 0u ? "," : "", attributes,
				addIndices(primitive.Indices));
			if (primitive.Material >= 0)
			{
				meshes.AppendFormat(",\"material\":{}", primitive.Material);
			}
			meshes += '}';
		}
		meshes += "]}";
	}

	FString materials;
	FString textures;
	FString images;
	uint32 imageCount = 0u;
	for (size_t i = 0u; i < Desc.Materials.size(); ++i)
	{
		const SGltfMaterialDesc& material = Desc.Materials[i];
		materials.AppendFormat("{}{{", i > 0u ? "," : "");
		if (!material.Name.IsEmpty())
		{
			materials.AppendFormat("\"name\":\"{}\",", material.Name);
		}
		materials += "\"pbrMetallicRoughness\":{\"baseColorFactor\":";
		AppendJsonFloats(materials, material.BaseColor);
		materials += ",\"metallicFactor\":";
		AppendJsonNumber(materials, material.Metallic);
		materials += ",\"roughnessFactor\":";
		AppendJsonNumber(materials, material.Roughness);
		if (!material.BaseColorUri.IsEmpty())
		{
			materials.AppendFormat(",\"baseColorTexture\":{{\"index\":{}}}", imageCount);
			textures.AppendFormat("{}{{\"source\":{}}}", imageCount > 0u ? "," : "", imageCount);
			images.AppendFormat("{}{{\"uri\":\"{}\"}}", imageCount > 0u ? "," : "", material.BaseColorUri);
			++imageCount;
		}
		materials += "}}";
	}

	FString nodes;
	FString sceneNodes;
	for (size_t m = 0u; m < Desc.Meshes.size(); ++m)
	{
		nodes.AppendFormat("{}{{\"mesh\":{}}}", m > 0u ? "," : "", m);
		sceneNodes.AppendFormat("{}{}", m > 0u ? "," : "", m);
	}
	FString json = FString::Format(
		"{{\"asset\":{{\"version\":\"2.0\"}},\"scene\":0,\"scenes\":[{{\"nodes\":[{}]}}],\"nodes\":[{}],\"meshes\":[{}]",
		sceneNodes, nodes, meshes);
	if (!Desc.Materials.empty())
	{
		json.AppendFormat(",\"materials\":[{}]", materials);
	}
	if (imageCount > 0u)
	{
		json.AppendFormat(",\"textures\":[{}],\"images\":[{}]", textures, images);
	}
	json.AppendFormat(
		",\"buffers\":[{{\"uri\":\"{}\",\"byteLength\":{}}}],\"bufferViews\":[{}],\"accessors\":[{}]}}\n",
		Desc.BufferUri, OutBuffer.size(), views, accessors);
	return json;
}

// A quad of Size in the XY plane from (X, 0) (normal +Z, uvs over [0, 1]), two triangles, drawn with Material.
inline SGltfPrimitive MakeQuad (float X, float Size, int32 Material)
{
	SGltfPrimitive quad;
	quad.Positions = { X, 0.0f, 0.0f, X + Size, 0.0f, 0.0f, X + Size, Size, 0.0f, X, Size, 0.0f };
	quad.Normals = { 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f };
	quad.Uvs = { 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f };
	quad.Indices = { 0u, 1u, 2u, 0u, 2u, 3u };
	quad.Material = Material;
	return quad;
}

// A Side x Side grid of vertices over a gently curved sheet (normals, uvs; no two triangles coplanar everywhere), drawn
// with Material: the benchmark's and the larger cases' mesh.
inline SGltfPrimitive MakeGrid (uint32 Side, int32 Material)
{
	SGltfPrimitive grid;
	grid.Material = Material;
	const float step = 1.0f / static_cast<float>(Side - 1u);
	for (uint32 y = 0u; y < Side; ++y)
	{
		for (uint32 x = 0u; x < Side; ++x)
		{
			const float u = static_cast<float>(x) * step;
			const float v = static_cast<float>(y) * step;
			const float z = 0.25f * (u - 0.5f) * (u - 0.5f) - 0.125f * (v - 0.5f) * (v - 0.5f);
			grid.Positions.insert(grid.Positions.end(), { u * 4.0f, v * 4.0f, z });
			const float nx = -0.5f * (u - 0.5f);
			const float ny = 0.25f * (v - 0.5f);
			const float length = std::sqrt(nx * nx + ny * ny + 1.0f);
			grid.Normals.insert(grid.Normals.end(), { nx / length, ny / length, 1.0f / length });
			grid.Uvs.insert(grid.Uvs.end(), { u, 1.0f - v });
		}
	}
	for (uint32 y = 0u; y + 1u < Side; ++y)
	{
		for (uint32 x = 0u; x + 1u < Side; ++x)
		{
			const uint32 i = y * Side + x;
			grid.Indices.insert(grid.Indices.end(), { i, i + 1u, i + Side + 1u, i, i + Side + 1u, i + Side });
		}
	}
	return grid;
}


// ---------------- A step's values in the DDC ----------------

// The raw bytes of a stored value at Location under the DDC root Root (zstd inflated, its raw hash checked); nullopt when
// they cannot be read.
inline std::optional<std::vector<uint8>> ReadDdcValue (
	const std::filesystem::path& Root,
	const assets::SDdcValueLocation& Location)
{
	const std::optional<std::vector<uint8>> file = platform::ReadFileBytes(Root / Location.File.View().ToPath());
	if (!file || Location.Offset + Location.StoredSize > file->size())
	{
		return std::nullopt;
	}
	std::vector<uint8> stored(
		file->begin() + static_cast<ptrdiff_t>(Location.Offset),
		file->begin() + static_cast<ptrdiff_t>(Location.Offset + Location.StoredSize));
	if (Location.Codec == assets::EChunkCodec::Zstd)
	{
		std::optional<std::vector<uint8>> raw = compression::DecompressZstd(stored, Location.RawSize);
		if (!raw)
		{
			return std::nullopt;
		}
		stored = std::move(*raw);
	}
	if (stored.size() != Location.RawSize || hash::HashContent(stored) != Location.RawHash)
	{
		return std::nullopt;
	}
	return stored;
}


/**
 * A cooked mesh's mesh-contents line (Assets/Types/MeshContentsLine.h): vb, ib and rt over its chunks (Values: Header,
 * Vertices, Indices, then RtVertices when it has them), sec and stats over its Header read back through ReadCookedMesh; with
 * OutCounts its "vertices <n> indices <m> sections <s>". A line saying why when it does not read.
 */
inline FString MeshContentsOf (const std::vector<std::vector<uint8>>& Values, FString* OutCounts = nullptr)
{
	assets::SCookedMeshView view;
	FString error;
	if (Values.size() < 3u || !assets::ReadCookedMesh(Values[0], view, error))
	{
		return FString::Format("no cooked mesh ({} values): {}", Values.size(), error);
	}
	std::vector<graphics::SMeshSection> sections(view.SectionCount);
	view.CopySections(sections);
	assets::SMeshContents contents;
	contents.Vertices = Values[1];
	contents.Indices = Values[2];
	if (Values.size() > 3u)
	{
		contents.RtVertices = Values[3];
	}
	contents.Sections = sections;
	contents.BoundsMin = { view.BoundsMin[0], view.BoundsMin[1], view.BoundsMin[2] };
	contents.BoundsMax = { view.BoundsMax[0], view.BoundsMax[1], view.BoundsMax[2] };
	if (OutCounts != nullptr)
	{
		*OutCounts =
			FString::Format("vertices {} indices {} sections {}", view.VertexCount, view.IndexCount, view.SectionCount);
	}
	return assets::FormatMeshContentsLine(contents);
}

/**
 * How Actual differs from Expected, for a mismatch that may not come back: how many bytes and bits, and the first and the last
 * such byte, each with its place in an element of Stride bytes. One flipped bit speaks for a memory fault, whole values for code.
 */
inline FString DescribeByteDifference (std::span<const uint8> Actual, std::span<const uint8> Expected, size_t Stride)
{
	if (Actual.size() != Expected.size() || Stride == 0u)
	{
		return FString::Format("{} bytes instead of {}", Actual.size(), Expected.size());
	}
	size_t bytes = 0u;
	size_t bits = 0u;
	size_t first = 0u;
	size_t last = 0u;
	for (size_t i = 0u; i < Actual.size(); ++i)
	{
		if (Actual[i] != Expected[i])
		{
			first = bytes == 0u ? i : first;
			last = i;
			++bytes;
			bits += static_cast<size_t>(std::popcount(static_cast<uint8>(Actual[i] ^ Expected[i])));
		}
	}
	if (bytes == 0u)
	{
		return FString("no difference");
	}
	const auto place = [&] (size_t At)
	{
		return FString::Format(
			"element {} byte {} ({} instead of {})", At / Stride, At % Stride, static_cast<uint32>(Actual[At]),
			static_cast<uint32>(Expected[At]));
	};
	return FString::Format(
		"{} bytes and {} bits differ; the first: {}; the last: {}", bytes, bits, place(first), place(last));
}


// ---------------- One step, directly ----------------


/**
 * A build context for one direct step over bytes in memory: the source; other files by mount path (Files; an absent one
 * recorded too); ResolvePath answering a made-up id for each mount path of Records; GetIntermediate serving Intermediate
 * (NotReady when it is empty and bIntermediateReady is false); the target view. Every read is recorded in Inputs ("File",
 * "Path"), every report in Diagnostics. One step on one thread.
 */
class CDirectContext final : public assets::IBuildContext
{
public:
	CDirectContext (std::span<const uint8> InSource, FStringView MountPath, const assets::SAssetId& Id)
		: Source(InSource)
		, Path(MountPath)
	{
		Asset.Id = Id;
		Asset.Id64 = assets::MakeAssetId64(Id);
		Asset.MountPath = Path.View();
		Target.Rhi = "D3D12";
	}

	CDirectContext (const CDirectContext&) = delete;
	CDirectContext& operator= (const CDirectContext&) = delete;

	virtual std::span<const uint8> ReadSource () override { return Source; }

	virtual assets::EInputResult ReadInputFile (FStringView MountPath, std::vector<uint8>& Out) override
	{
		const auto file = Files.find(FString(MountPath));
		Inputs.emplace_back(FString("File"), FString(MountPath));
		if (file == Files.end())
		{
			return assets::EInputResult::Missing;
		}
		Out = file->second;
		return assets::EInputResult::Ok;
	}

	virtual assets::EInputResult GetUpstream (const assets::SAssetId&, FStringView, assets::SBlobView&) override
	{
		return assets::EInputResult::Missing;
	}

	virtual assets::EInputResult GetConfig (FStringView, FStringView, FString&) override
	{
		return assets::EInputResult::Missing;
	}

	virtual reflect::TypeId GetType (FStringView) override { return reflect::InvalidTypeId; }

	virtual assets::SAssetId ResolvePath (FStringView MountPath, FStringView Label) override
	{
		Inputs.emplace_back(FString("Path"), FString(MountPath));
		if (!Label.IsEmpty() || std::find(Records.begin(), Records.end(), FString(MountPath)) == Records.end())
		{
			return assets::SAssetId {};
		}
		assets::SAssetId id;
		const uint64 bits = hash::Xxh3_64(MountPath);
		std::memcpy(id.Guid.Bytes, &bits, sizeof(bits));
		std::memcpy(id.Guid.Bytes + sizeof(bits), &bits, sizeof(bits));
		return id;
	}

	virtual uint32 AddReference (const assets::SAssetId&, assets::EDepFlags, FStringView) override { return 0u; }
	virtual bool PeekForValidation (FStringView, std::vector<uint8>&) override { return false; }
	virtual void* AllocScratch (size_t, size_t) override { return nullptr; }
	virtual const assets::STargetView& GetTarget () const override { return Target; }
	virtual void Report (const SDiagnostic& Diagnostic) override { Diagnostics.push_back(Diagnostic); }
	virtual bool IsCancelled () const override { return false; }
	virtual const assets::SBuildAssetInfo& GetAsset () const override { return Asset; }

	virtual assets::EInputResult GetIntermediate (FStringView, assets::SBlobView& Out) override
	{
		if (Intermediate.empty())
		{
			return assets::EInputResult::NotReady;
		}
		Out.Bytes = Intermediate;
		Out.Hash = hash::HashContent(Intermediate);
		return assets::EInputResult::Ok;
	}

	virtual bool GetSubAssetRemap (FStringView, assets::SAssetId& Out, assets::EAssetTypeIndex& OutAssetType) override
	{
		Out = assets::SAssetId {};
		OutAssetType = assets::EAssetTypeIndex::Invalid;
		return false;
	}

	// M9c (decision 50): no tool runs here; the glTF record has a Translate step, whose intermediate its steps read.
	virtual assets::EInputResult RunTool (
		const assets::SToolRequest& /*Request*/,
		assets::SToolResult& /*Out*/) override
	{
		return assets::EInputResult::Missing;
	}

	virtual bool HasTranslate () const override { return true; }

	FString DescribeDiagnostics () const
	{
		FString text;
		for (const SDiagnostic& diagnostic : Diagnostics)
		{
			text.AppendFormat("\n  {}", diagnostic.Message);
		}
		return text;
	}

	std::span<const uint8> Source;
	FString Path;
	assets::SBuildAssetInfo Asset;
	assets::STargetView Target;
	std::map<FString, std::vector<uint8>> Files;
	std::vector<FString> Records;
	std::vector<uint8> Intermediate;
	std::vector<std::pair<FString, FString>> Inputs;
	std::vector<SDiagnostic> Diagnostics;
};


// ---------------- A scratch project over the real build service ----------------


/**
 * A scratch project (non-ASCII paths) with its own DDC, the real registry and build service over 8 workers. Dev builds only:
 * SetUp skips in Release (the build service is a dev tool). Every wait bounded (60 s settles, 60 s EnsureNow).
 */
class CModelProjectTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
#if !FRT_WITH_DEV_TOOLS
		GTEST_SKIP()
			<< "the build service and the model builders are dev tools: Release hosts read cooked chunks and register no builder";
#else
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<rules::CRulesTree>(FString::Format("Модель 模型 {}", test->line()).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules("FormatVersion: 1\n");
		FString error;
		ASSERT_TRUE(Ddc.Open(Tree->Tree.Root / FStringView("Кеш DDC 缓存").ToPath(), &error)) << error.CStr();
		Pool = std::make_unique<jobs::CWorkerPool>(
			jobs::SWorkerPoolDesc { .ThreadCount = 8u, .Name = "FRT Model builds" });
#endif
	}

	virtual void TearDown () override
	{
		Services.clear();
		Chunks.clear();
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
		Pool.reset();
		Ddc.Close();
		Tree.reset();
	}

	[[nodiscard]] std::filesystem::path ProjectDir () const { return Tree->Tree.ProjectDir(); }

	[[nodiscard]] std::filesystem::path ContentPath (FStringView Relative) const
	{
		return Tree->Tree.ProjectContent() / Relative.ToPath();
	}

	[[nodiscard]] static FString MountPathOf (FStringView Relative) { return FString::Format("/Project/{}", Relative); }

	void WriteBytes (FStringView Relative, std::span<const uint8> Bytes) const
	{
		std::error_code ec;
		std::filesystem::create_directories(ContentPath(Relative).parent_path(), ec);
		ASSERT_TRUE(platform::WriteFileBytes(ContentPath(Relative), Bytes)) << FString(Relative).CStr();
	}

	void WriteContent (FStringView Relative, FStringView Text) const { WriteBytes(Relative, Text.AsBytes()); }

	void WriteMeta (FStringView Relative, FStringView Guid, FStringView Rest = {}) const
	{
		WriteContent(
			FString::Format("{}.meta", Relative).View(),
			FString::Format("FormatVersion: 1\nGuid: {}\n{}", Guid, Rest).View());
	}

	// A file of the Demo template (Templates/Demo/Content/<DemoRelative>) copied to Relative.
	void CopyDemo (FStringView DemoRelative, FStringView Relative) const
	{
		const std::filesystem::path from =
			paths::GetEngineDir() / "Templates" / "Demo" / "Content" / DemoRelative.ToPath();
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(from);
		ASSERT_TRUE(bytes.has_value()) << FString::FromPath(from).CStr();
		WriteBytes(Relative, *bytes);
	}

	// Desc written as Relative (its JSON) and its buffer beside it (Desc.BufferUri, as written: no escape decoded).
	void WriteGltf (FStringView Relative, const SGltfDesc& Desc, FStringView BufferFile = {}) const
	{
		std::vector<uint8> buffer;
		const FString json = WriteGltfJson(Desc, buffer);
		WriteContent(Relative, json.View());
		const FStringView folder = Relative.Contains('/') ? Relative.Left(Relative.FindLast('/') + 1u) : FStringView();
		WriteBytes(
			FString::Format("{}{}", folder, BufferFile.IsEmpty() ? Desc.BufferUri.View() : BufferFile).View(), buffer);
	}

	uint32 AnalyzeBatchFiles = assets::SAssetRegistryDesc {}.AnalyzeBatchFiles;   // 1: each file in a commit of its own

	void StartRegistry ()
	{
		assets::SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const assets::CMountTable>(Tree->Resolve());
		desc.Pool = Pool.get();
		desc.AnalyzeBatchFiles = AnalyzeBatchFiles;
		Registry = std::make_unique<assets::CAssetRegistry>(std::move(desc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		ASSERT_TRUE(Settle());
	}

	bool Settle ()
	{
		return WaitUntil([this]
		{
			Pool->PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60));
	}

	// The registry sees the files at MountPaths (an edit, a file added) before the next service plans.
	void Rescan (std::initializer_list<FStringView> MountPaths)
	{
		std::vector<FString> paths;
		for (const FStringView path : MountPaths)
		{
			paths.emplace_back(path);
		}
		ASSERT_TRUE(Registry->ScanPathsSynchronous(paths, 60.0));
		ASSERT_TRUE(Settle());
	}

	assets::CBuildService& MakeService (
		assets::ETarget Target = assets::ETarget::Win64_D3D12,
		float VerifyPercent = 0.0f,
		bool bWriter = true,
		assets::CDerivedDataCache* Cache = nullptr)
	{
		assets::CDerivedDataCache& ddc = Cache != nullptr ? *Cache : Ddc;
		Chunks.push_back(std::make_unique<assets::CDdcChunkSource>(ddc.GetRoot()));
		assets::SBuildServiceDesc desc;
		desc.Ddc = &ddc;
		desc.Registry = Registry.get();
		desc.Pool = Pool.get();
		desc.ChunkSource = Chunks.back().get();
		desc.Heap = &Heap;
		desc.StateRoot = ProjectDir();
		desc.bWriter = bWriter;
		desc.Target = Target;
		desc.VerifyPercent = VerifyPercent;
		FString error;
		std::unique_ptr<assets::CBuildService> service = assets::CreateBuildService(desc, &error);
		EXPECT_NE(service, nullptr) << error.CStr();
		Services.push_back(std::move(service));
		return *Services.back();
	}

	// Ends every service (its logs closed).
	void EndServices ()
	{
		Services.clear();
		Ddc.ResetCounters();
	}

	// The id of a record or sub-asset ("<mount path>#<label>").
	[[nodiscard]] assets::SAssetId64 IdOf (FStringView MountPath) const
	{
		const assets::CRegistryView& view = Registry->Live();
		assets::SAssetData data;
		const std::optional<assets::SRecordId> record = view.FindByPath(MountPath);
		EXPECT_TRUE(record.has_value()) << FString(MountPath).CStr() << " has no record";
		return record && view.GetRecord(*record, data) ? data.Id64 : assets::SAssetId64 {};
	}

	[[nodiscard]] assets::SAssetId FullIdOf (FStringView MountPath) const
	{
		const assets::CRegistryView& view = Registry->Live();
		assets::SAssetData data;
		const std::optional<assets::SRecordId> record = view.FindByPath(MountPath);
		return record && view.GetRecord(*record, data) ? data.Id : assets::SAssetId {};
	}

	static FString Failure (assets::CBuildService& Service, assets::SAssetId64 Id)
	{
		FString why;
		(void)Service.GetFailure(Id, why);
		return why;
	}

	// Builds Id now (60 s at most); its failure text into OutFailure when it fails.
	static assets::EEnsureResult Build (
		assets::CBuildService& Service,
		assets::SAssetId64 Id,
		FString* OutFailure = nullptr,
		assets::EBuildCheck Check = assets::EBuildCheck::None)
	{
		const assets::EEnsureResult result = Service.EnsureNow(Id, assets::EBuildPriority::Escalated, Check, 60.0);
		if (OutFailure != nullptr)
		{
			*OutFailure = result == assets::EEnsureResult::Ready ? FString() : Failure(Service, Id);
		}
		return result;
	}

	// Id's published values, in chunk order (each read back from the DDC as a loader reads it); empty when there are none.
	[[nodiscard]] std::vector<std::vector<uint8>> ValuesOf (
		assets::CBuildService& Service,
		assets::SAssetId64 Id,
		assets::CDerivedDataCache* Cache = nullptr) const
	{
		const assets::CDerivedDataCache& ddc = Cache != nullptr ? *Cache : Ddc;
		std::vector<std::vector<uint8>> values;
		for (const assets::SDdcValueLocation& location :
			Service.GetLocations(Id).value_or(std::vector<assets::SDdcValueLocation> {}))
		{
			std::optional<std::vector<uint8>> value = ReadDdcValue(ddc.GetRoot(), location);
			EXPECT_TRUE(value.has_value()) << location.File.CStr();
			values.push_back(value ? std::move(*value) : std::vector<uint8>());
		}
		return values;
	}

	// Every step's latest BuildState entry, as a read-only run reads the owner's log.
	[[nodiscard]] std::vector<assets::SBuildStateEntry> ReadEntries () const
	{
		std::vector<assets::SBuildStateEntry> entries;
		(void)assets::CBuildStateLog::ReadEntries(
			assets::GetBuildStatePath(ProjectDir()), [&entries] (const assets::SBuildStateEntry& Entry)
		{
			entries.push_back(Entry);
		}, nullptr, assets::EBuildStateRead::WithKeyBlob);
		return entries;
	}

	// The latest BuildState entry of the Translate step of the model at ModelPath.
	[[nodiscard]] std::optional<assets::SBuildStateEntry> TranslateEntryOf (FStringView ModelPath) const
	{
		const FString guid = FullIdOf(ModelPath).Guid.ToString();
		for (assets::SBuildStateEntry& entry : ReadEntries())
		{
			if (entry.Step.Asset == guid && entry.Step.Builder == FStringView("Translate:Model.Gltf"))
			{
				return std::move(entry);
			}
		}
		return std::nullopt;
	}

	// The intermediate of the model at ModelPath, as its Translate step's entry locates it in the DDC.
	[[nodiscard]] std::vector<uint8> IntermediateOf (
		FStringView ModelPath,
		assets::CDerivedDataCache* Cache = nullptr) const
	{
		const std::optional<assets::SBuildStateEntry> entry = TranslateEntryOf(ModelPath);
		EXPECT_TRUE(entry.has_value()) << FString(ModelPath).CStr() << ": no Translate entry";
		if (!entry || entry->Locations.size() != 1u)
		{
			return {};
		}
		const assets::CDerivedDataCache& ddc = Cache != nullptr ? *Cache : Ddc;
		return ReadDdcValue(ddc.GetRoot(), entry->Locations[0]).value_or(std::vector<uint8>());
	}

	std::unique_ptr<rules::CRulesTree> Tree;
	assets::CDerivedDataCache Ddc;
	assets::CAssetHeap Heap;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<assets::CAssetRegistry> Registry;
	std::vector<std::unique_ptr<assets::CDdcChunkSource>> Chunks;
	std::vector<std::unique_ptr<assets::CBuildService>> Services;
};


// ---------------- Demo in place, read-only ----------------


// One line of MeshKernel-Demo.txt about a Demo model: its model line (counts and mesh contents) or a material line.
struct SKernelGoldenLine
{
	FString Model;   // the glTF's mount path
	bool bMaterial = false;
	FString Counts;              // a model line's "vertices <n> indices <m> sections <s> materials <k>"
	FString Contents;            // a model line's "vb <h> ib <h> rt <h> sec <h> stats <h>"
	uint32 MaterialIndex = 0u;   // a material line's Assimp index ...
	uint64 DefaultHash = 0u;     // ... and its default's hash
};


// MeshKernel-Demo.txt's model and material lines in its order (transient lines and comments skipped); empty when it does not
// read.
inline std::vector<SKernelGoldenLine> ReadKernelGoldenModels ()
{
	std::vector<SKernelGoldenLine> lines;
	const std::optional<std::vector<uint8>> bytes =
		platform::ReadFileBytes(paths::GetEngineDir() / "Core-Test" / "Assets" / "Golden" / "MeshKernel-Demo.txt");
	if (!bytes)
	{
		return lines;
	}
	const FString text =
		FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
			.Replace("\r\n", "\n");
	for (FStringView rest = text.View(); !rest.IsEmpty();)
	{
		const FStringView line = rest.ConsumeToken('\n');
		if (line.IsEmpty() || line.StartsWith('#') || !line.StartsWith('/'))
		{
			continue;
		}
		const uint32 space = line.Find(' ');
		if (space == FStringView::NotFound)
		{
			continue;
		}
		SKernelGoldenLine golden;
		golden.Model = FString(line.Left(space));
		FStringView tail = line.RightChop(space + 1u);
		if (tail.RemoveFromStart("material "))
		{
			golden.bMaterial = true;
			const FStringView index = tail.ConsumeToken(' ');
			const uint32 defaultAt = tail.FindLast("default ");
			golden.MaterialIndex = index.ToUInt32().value_or(~0u);
			golden.DefaultHash =
				defaultAt != FStringView::NotFound ? tail.RightChop(defaultAt + 8u).ToUInt64(16u).value_or(0u) : 0u;
		}
		else if (tail.StartsWith("vertices "))
		{
			const uint32 vb = tail.Find(" vb ");
			if (vb == FStringView::NotFound)
			{
				continue;
			}
			golden.Counts = FString(tail.Left(vb));
			golden.Contents = FString(tail.RightChop(vb + 1u));
		}
		else
		{
			continue;   // a failed line (decision 62): no model to check
		}
		lines.push_back(std::move(golden));
	}
	return lines;
}


/**
 * The Demo template read in place and read-only (decision 57), as TextureBuilderGoldenTest reads it: a reader registry (no
 * snapshot, no lock) over the checkout's Templates/Demo as /Project, with an /Engine of the test's own (an empty content
 * directory, a Config with an empty rule file) in a scratch directory that also holds the test's DDCs; build services keep
 * their BuildState in memory. Nothing is written into the checkout.
 */
class CDemoInPlace
{
public:
	explicit CDemoInPlace (FStringView Name, uint32 Threads)
		: Scratch(
			std::filesystem::temp_directory_path()
			/ FString::Format("FRT {} {}", Name, platform::GetCurrentProcessId()).ToPath())
	{
		std::error_code ec;
		std::filesystem::remove_all(Scratch, ec);
		std::filesystem::create_directories(Scratch / "Engine" / "Content", ec);
		std::filesystem::create_directories(Scratch / "Engine" / "Config", ec);
		bReady = platform::WriteFileText(Scratch / "Engine" / "Config" / "Assets.yml", "FormatVersion: 1\n");
		assets::SMountRoots roots;
		roots.EngineDir = Scratch / "Engine";
		roots.EngineContentDir = Scratch / "Engine" / "Content";
		roots.EngineConfigDir = Scratch / "Engine" / "Config";
		roots.ProjectDir = paths::GetEngineDir() / "Templates" / "Demo";
		Mounts = std::make_shared<const assets::CMountTable>(assets::CMountTable::Resolve(roots, nullptr));
		Pool = std::make_unique<jobs::CWorkerPool>(
			jobs::SWorkerPoolDesc { .ThreadCount = Threads, .Name = "FRT Demo in place" });
		assets::SAssetRegistryDesc desc;
		desc.Mounts = Mounts;
		desc.Pool = Pool.get();
		desc.bLoadSnapshots = false;
		Registry = std::make_unique<assets::CAssetRegistry>(std::move(desc));
		Registry->Start();
		bReady = bReady && Registry->WaitForInitialScan(120.0) && WaitUntil([&]
		{
			Pool->PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(120));
	}

	~CDemoInPlace ()
	{
		Services.clear();
		Chunks.clear();
		for (std::unique_ptr<assets::CDerivedDataCache>& ddc : Caches)
		{
			ddc->Close();
		}
		if (Registry)
		{
			Registry->ShutDown();
		}
		Registry.reset();
		Pool.reset();
		std::error_code ec;
		std::filesystem::remove_all(Scratch, ec);
	}

	CDemoInPlace (const CDemoInPlace&) = delete;
	CDemoInPlace& operator= (const CDemoInPlace&) = delete;

	// A build service over a new, empty DDC of the scratch directory's (named Name); BuildState in memory.
	assets::CBuildService* MakeService (FStringView Name)
	{
		auto ddc = std::make_unique<assets::CDerivedDataCache>();
		FString error;
		if (!ddc->Open(Scratch / FString::Format("DDC {}", Name).ToPath(), &error))
		{
			ADD_FAILURE() << error.CStr();
			return nullptr;
		}
		Caches.push_back(std::move(ddc));
		Chunks.push_back(std::make_unique<assets::CDdcChunkSource>(Caches.back()->GetRoot()));
		assets::SBuildServiceDesc desc;
		desc.Ddc = Caches.back().get();
		desc.Registry = Registry.get();
		desc.Pool = Pool.get();
		desc.ChunkSource = Chunks.back().get();
		desc.Heap = &Heap;
		desc.Target = assets::ETarget::Win64_D3D12;
		std::unique_ptr<assets::CBuildService> service = assets::CreateBuildService(desc, &error);
		EXPECT_NE(service, nullptr) << error.CStr();
		Services.push_back(std::move(service));
		return Services.back().get();
	}

	// The DDC the service MakeService made last.
	[[nodiscard]] const assets::CDerivedDataCache& LastCache () const { return *Caches.back(); }

	[[nodiscard]] std::optional<assets::SAssetId64> Find (FStringView MountPath) const
	{
		const assets::CRegistryView& view = Registry->Live();
		assets::SAssetData data;
		const std::optional<assets::SRecordId> record = view.FindByPath(MountPath);
		return record && view.GetRecord(*record, data) ? std::optional<assets::SAssetId64>(data.Id64) : std::nullopt;
	}

	// Id's published values in chunk order, read back from Cache.
	static std::vector<std::vector<uint8>> ValuesOf (
		assets::CBuildService& Service,
		assets::SAssetId64 Id,
		const assets::CDerivedDataCache& Cache)
	{
		std::vector<std::vector<uint8>> values;
		for (const assets::SDdcValueLocation& location :
			Service.GetLocations(Id).value_or(std::vector<assets::SDdcValueLocation> {}))
		{
			std::optional<std::vector<uint8>> value = ReadDdcValue(Cache.GetRoot(), location);
			values.push_back(value ? std::move(*value) : std::vector<uint8>());
		}
		return values;
	}

	std::filesystem::path Scratch;
	bool bReady = false;
	std::shared_ptr<const assets::CMountTable> Mounts;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<assets::CAssetRegistry> Registry;
	assets::CAssetHeap Heap;
	std::vector<std::unique_ptr<assets::CDerivedDataCache>> Caches;
	std::vector<std::unique_ptr<assets::CDdcChunkSource>> Chunks;
	std::vector<std::unique_ptr<assets::CBuildService>> Services;
};
}
