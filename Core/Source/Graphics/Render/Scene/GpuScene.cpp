#include "Graphics/Render/Scene/GpuScene.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <span>
#include <stdexcept>

#include "EnginePaths.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Meta/MigrateTextures.h"
#include "Assets/Runtime/EvictionOrder.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Types/TextureType.h"
#include "Graphics/Model.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/RHI/RHIConstants.h"
#include "Graphics/Render/TextureAsset.h"
#include "Log/Log.h"
#include "Profiler/Profiler.h"
#include "Shared/SkyBakeData.h"


namespace frt::graphics
{
namespace
{
constexpr float kPi = 3.14159265358979323846f;

uint64 HashBytes (uint64 Hash, const void* Data, size_t Size)
{
	const uint8* bytes = static_cast<const uint8*>(Data);
	for (size_t i = 0; i < Size; ++i)
	{
		Hash ^= bytes[i];
		Hash *= 1099511628211ull;
	}
	return Hash;
}

template <typename T>
uint64 HashValue (uint64 Hash, const T& Value)
{
	return HashBytes(Hash, &Value, sizeof(T));
}

constexpr uint64 kHashSeed = 1469598103934665603ull;

float Luminance (float R, float G, float B)
{
	return 0.2126f * R + 0.7152f * G + 0.0722f * B;
}

// CPU mirror of Sky.hlsli EvalProceduralSky, for the alias-table weight of the sky.
DirectX::XMFLOAT3 EvalProceduralSkyCpu (const SSkyConstants& Sky, float DirY)
{
	auto smoothstep = [] (float e0, float e1, float x)
	{
		const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
		return t * t * (3.0f - 2.0f * t);
	};
	const float softness = (std::max)(Sky.HorizonSoftness, 1e-4f);
	const float skyT = smoothstep(-softness, softness, DirY);
	const float zenithT = std::clamp(DirY, 0.0f, 1.0f);
	const float sr =
		(Sky.SkyHorizonColor.R + (Sky.SkyZenithColor.R - Sky.SkyHorizonColor.R) * zenithT) * Sky.SkyIntensity;
	const float sg =
		(Sky.SkyHorizonColor.G + (Sky.SkyZenithColor.G - Sky.SkyHorizonColor.G) * zenithT) * Sky.SkyIntensity;
	const float sb =
		(Sky.SkyHorizonColor.B + (Sky.SkyZenithColor.B - Sky.SkyHorizonColor.B) * zenithT) * Sky.SkyIntensity;
	return {
		Sky.GroundColor.R + (sr - Sky.GroundColor.R) * skyT,
		Sky.GroundColor.G + (sg - Sky.GroundColor.G) * skyT,
		Sky.GroundColor.B + (sb - Sky.GroundColor.B) * skyT
	};
}

// Walker/Vose alias table. Weights must be >= 0; an all-zero set degrades to uniform.
void BuildAliasTable (const std::vector<float>& Weights, std::vector<gpu::SAliasEntry>& Out)
{
	const uint32 n = static_cast<uint32>(Weights.size());
	Out.assign(n, gpu::SAliasEntry {});
	if (n == 0u)
	{
		return;
	}
	double sum = 0.0;
	for (const float w : Weights)
	{
		sum += (std::max)(w, 0.0f);
	}
	std::vector<double> scaled(n);
	for (uint32 i = 0; i < n; ++i)
	{
		const double pmf = sum > 0.0 ? (std::max)(Weights[i], 0.0f) / sum : 1.0 / n;
		Out[i].Pmf = static_cast<float>(pmf);
		scaled[i] = pmf * n;
		Out[i].Alias = i;
		Out[i].Threshold = 1.0f;
	}
	std::vector<uint32> underfull;
	std::vector<uint32> overfull;
	underfull.reserve(n);
	overfull.reserve(n);
	for (uint32 i = 0; i < n; ++i)
	{
		(scaled[i] < 1.0 ? underfull : overfull).push_back(i);
	}
	while (!underfull.empty() && !overfull.empty())
	{
		const uint32 s = underfull.back();
		underfull.pop_back();
		const uint32 l = overfull.back();
		Out[s].Threshold = static_cast<float>(scaled[s]);
		Out[s].Alias = l;
		scaled[l] = (scaled[l] + scaled[s]) - 1.0;
		if (scaled[l] < 1.0)
		{
			overfull.pop_back();
			underfull.push_back(l);
		}
	}
	for (const uint32 i : overfull)
	{
		Out[i].Threshold = 1.0f;
		Out[i].Alias = i;
	}
	for (const uint32 i : underfull)
	{
		Out[i].Threshold = 1.0f;
		Out[i].Alias = i;
	}
}

void StoreRows (const DirectX::XMFLOAT3X4& M, gpu::float4 Out[3])
{
	for (uint32 r = 0; r < 3; ++r)
	{
		Out[r] = { M.m[r][0], M.m[r][1], M.m[r][2], M.m[r][3] };
	}
}

// Rows of inverse-transpose(3x3 part) and the determinant sign.
bool ComputeNormalMatrix (const DirectX::XMFLOAT3X4& M, gpu::float4 Out[3])
{
	const float a = M.m[0][0], b = M.m[0][1], c = M.m[0][2];
	const float d = M.m[1][0], e = M.m[1][1], f = M.m[1][2];
	const float g = M.m[2][0], h = M.m[2][1], i = M.m[2][2];
	const float det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
	const float inv = std::abs(det) > 1e-20f ? 1.0f / det : 0.0f;
	// inverse-transpose = cofactor matrix / det
	Out[0] = { (e * i - f * h) * inv, -(d * i - f * g) * inv, (d * h - e * g) * inv, 0.0f };
	Out[1] = { -(b * i - c * h) * inv, (a * i - c * g) * inv, -(a * h - b * g) * inv, 0.0f };
	Out[2] = { (b * f - c * e) * inv, -(a * f - c * d) * inv, (a * e - b * d) * inv, 0.0f };
	return det < 0.0f;
}

DirectX::XMFLOAT3 TransformPoint (const DirectX::XMFLOAT3X4& M, float X, float Y, float Z)
{
	return {
		M.m[0][0] * X + M.m[0][1] * Y + M.m[0][2] * Z + M.m[0][3],
		M.m[1][0] * X + M.m[1][1] * Y + M.m[1][2] * Z + M.m[1][3],
		M.m[2][0] * X + M.m[2][1] * Y + M.m[2][2] * Z + M.m[2][3]
	};
}

bool IsMaterialNonOpaque (const SMaterial* Material)
{
	return Material && Material->AlphaMode != EAlphaMode::Opaque;
}

// M8 decision 10: the scene's texture slots are the migration's table (assets::MaterialTextureSlots: base colour Srgb,
// normal Normal, metallic-roughness Linear, emissive Srgb), in claim order; occlusion has no slot.
static_assert(
	std::size(assets::MaterialTextureSlots) == 4u,
	"CGpuScene::TextureSlotCount names every slot of the table");
static_assert(
	assets::MaterialTextureSlots[0].Leaf == EMaterialLeaf::AlbedoTexture
		&& assets::MaterialTextureSlots[1].Leaf == EMaterialLeaf::NormalTexture
		&& assets::MaterialTextureSlots[2].Leaf == EMaterialLeaf::MetallicRoughnessTexture
		&& assets::MaterialTextureSlots[3].Leaf == EMaterialLeaf::EmissiveTexture,
	"the rows' texture indices (WriteTextureIndices) follow the slots' order");

// The TLAS's flags (brief 4.6), in its description and so in its build call, which passes the description's: the
// fastest traversal, as the native build had. Never AllowCompaction, which nvrhi's validation layer refuses on a TLAS
// (validation-device.cpp:1963-1972), nor AllowEmptyInstances, which creation would pass to D3D12's prebuild as another
// flag (d3d12-raytracing.cpp:743) where builds strip it (2649): BuildTlas ORs that one into its build call alone (M9b
// decision 17), for the inactive instances of models whose BLAS waits or failed.
const nvrhi::rt::AccelStructBuildFlags kTlasBuildFlags = nvrhi::rt::AccelStructBuildFlags::PreferFastTrace;

// The instances each TLAS holds from Initialize (brief Q5, 4.6); one that a frame outgrows doubles (BuildTlas).
constexpr size_t kTlasInitialInstances = 256u;

// A TLAS of MaxInstances instances, named "Tlas" as the engine buffer was. nvrhi sizes its data buffer from the
// prebuild of that many instances (d3d12-raytracing.cpp:736-745, 882-913), and each build checks the prebuild of its own
// instances against it (2669-2678).
nvrhi::rt::AccelStructDesc MakeTlasDesc (size_t MaxInstances)
{
	nvrhi::rt::AccelStructDesc desc;
	desc.setTopLevelMaxInstances(MaxInstances).setBuildFlags(kTlasBuildFlags).setDebugName("Tlas");
	return desc;
}

// A bake's target (brief 4.7), a 2D texture of one mip unless the caller says otherwise: written by its bake through a
// UAV slot per mip, read through an SRV slot over every mip, and created in Common, where frame 1's first request of
// each starts (nvrhi's default initial state is Unknown). The name is the one the debug layer, PIX and the guard show.
nvrhi::TextureDesc MakeBakeTargetDesc (uint32 Width, uint32 Height, nvrhi::Format Format, const char* Name)
{
	nvrhi::TextureDesc desc;
	desc.setWidth(Width)
		.setHeight(Height)
		.setFormat(Format)
		.setIsUAV(true)
		.setInitialState(nvrhi::ResourceStates::Common)
		.setKeepInitialState(false)
		.setDebugName(Name);
	desc.isShaderResource = true;
	return desc;
}
}


#if FRT_WITH_DEV_TOOLS
bool CGpuScene::bKeyBySlotIndexForTest = false;
#endif

void CGpuScene::Initialize (
	rhi::CDevice& InDevice,
	rhi::IGpuBackend& Backend,
	rhi::CLiveNvrhiObjects& InLiveObjects,
	rhi::CPipelineLibrary& InPipelines)
{
	Device = &InDevice;
	LiveObjects = &InLiveObjects;
	Pipelines = &InPipelines;
	Textures.Initialize(InDevice, Backend);
	// M9a decision 24: the GpuGeometry pool's nvrhi device side, with the device's geometry allocator (decision 28).
	Geometry.Initialize(InDevice, Backend);

	SkyBakePipeline =
		Pipelines->CreateCompute("SkyBake", MakeShaderDesc("Scene/SkyBake.hlsl", "BakeEnvironment", "cs_6_6"));
	SkyPyramidPipeline =
		Pipelines->CreateCompute("SkyPyramid", MakeShaderDesc("Scene/SkyBake.hlsl", "BuildPyramid", "cs_6_6"));
	EnergyLutPipeline = Pipelines->CreateCompute("EnergyLut", MakeShaderDesc("Scene/EnergyLut.hlsl", "main", "cs_6_6"));
	SkyPrefilterPipeline =
		Pipelines->CreateCompute("SkyPrefilter", MakeShaderDesc("Scene/SkyBake.hlsl", "PrefilterSpecular", "cs_6_6"));
	SkyIrradiancePipeline =
		Pipelines->CreateCompute("SkyIrradiance", MakeShaderDesc("Scene/SkyBake.hlsl", "ConvolveIrradiance", "cs_6_6"));

	SkyEnvironment = Device->CreateTexture(
		MakeBakeTargetDesc(SkyEnvironmentSize, SkyEnvironmentSize, nvrhi::Format::RGBA16_FLOAT, "SkyEnvironment"));
	// A UAV slot per mip: BakeSky builds each mip from the one before it.
	SkyPyramid = Device->CreateTexture(
		MakeBakeTargetDesc(SkyEnvironmentSize, SkyEnvironmentSize, nvrhi::Format::R32_FLOAT, "SkyLuminancePyramid")
			.setMipLevels(rhi::ComputeMipCount(SkyEnvironmentSize, SkyEnvironmentSize)));
	EnergyLut = Device->CreateTexture(MakeBakeTargetDesc(32u, 32u, nvrhi::Format::RG16_FLOAT, "GgxEnergyLut"));

	// Image-based lighting for the raster preview: one prefiltered slice per roughness step,
	// in a 3D texture so that trilinear filtering also interpolates between roughness levels.
	SkyPrefiltered = Device->CreateTexture(
		MakeBakeTargetDesc(SkyPrefilterSize, SkyPrefilterSize, nvrhi::Format::RGBA16_FLOAT, "SkyPrefiltered")
			.setDimension(nvrhi::TextureDimension::Texture3D)
			.setDepth(SkyPrefilterSlices));
	SkyIrradiance = Device->CreateTexture(
		MakeBakeTargetDesc(SkyIrradianceSize, SkyIrradianceSize, nvrhi::Format::RGBA16_FLOAT, "SkyIrradiance"));

	// Both TLAS objects from the start (brief Q5, 4.6), so that GetTlas never returns null; each Update builds the next.
	for (nvrhi::rt::AccelStructHandle& tlas : Tlas)
	{
		tlas = CreateAccelStruct(MakeTlasDesc(kTlasInitialInstances));
		frt_assert(tlas->getDesc().buildFlags == kTlasBuildFlags);
	}
}

void CGpuScene::Shutdown ()
{
	ResidencyTick.Reset();
	ReleaseAssetClaims();
	Assets = nullptr;
	if (!Device)
	{
		return;
	}
	// The model entries hold uses and BLASes of the pool, which releases them all (R9a: before the device goes, as the
	// texture pool's Shutdown below).
	Models.clear();
	Geometry.Shutdown();
	for (rhi::SGpuBuffer* buffer : {
		&MaterialBuffer, &GeometryBuffer, &InstanceBuffer, &LightBuffer, &EmissiveBuffer, &AliasBuffer, &PortalBuffer
	})
	{
		Device->Destroy(*buffer);
	}
	for (nvrhi::rt::AccelStructHandle& tlas : Tlas)
	{
		Device->DeferRelease(tlas.Get());
		tlas = nullptr;
	}
	TlasInstances.clear();
	Device->Destroy(SkyEnvironment);
	Device->Destroy(SkyPyramid);
	Device->Destroy(EnergyLut);
	Device->Destroy(SkyPrefiltered);
	Device->Destroy(SkyIrradiance);
	Textures.Shutdown();
	Device = nullptr;
	LiveObjects = nullptr;
}

nvrhi::rt::AccelStructHandle CGpuScene::CreateAccelStruct (const nvrhi::rt::AccelStructDesc& Desc)
{
	nvrhi::rt::AccelStructHandle accelStruct = Device->GetNvrhi()->createAccelStruct(Desc);
	if (!accelStruct)
	{
		// nvrhi has logged why, as "[nvrhi] error: ...": its validation layer returns no structure for a description it
		// refuses (validation-device.cpp:1958-1990).
		throw std::runtime_error("nvrhi: an acceleration structure could not be created");
	}
	// Its data buffer's destructor uses device state (d3d12-buffer.cpp:46-60): no structure may outlive nvrhi's device.
	LiveObjects->Add(
		accelStruct.Get(), "acceleration structure", FStringView(Desc.debugName.c_str(), Desc.debugName.size()));
	return accelStruct;
}

void CGpuScene::SetResidencyTick (TUniqueFunction<void(CRenderContext&)> Tick)
{
	ResidencyTick = std::move(Tick);
}

void CGpuScene::SetAssets (assets::CAssetManager* InAssets)
{
	if (InAssets != Assets)
	{
		// Every claim is a request of the manager that was attached: none outlives its attachment.
		ReleaseAssetClaims();
		if (InAssets != nullptr)
		{
			NameUnbackedTextures(*InAssets);
		}
	}
	Assets = InAssets;
}

void CGpuScene::NameUnbackedTextures (assets::CAssetManager& Manager) const
{
	// S1 row 38 (M8 decision 16): a detach's ReleaseAll leaves the manager's Ready and Cached textures without a GPU resource,
	// and only a new load (Decode, Finalize) gives one back. M8 cannot unload them at the detach - the manager's eviction walk
	// is no engine operation in Release, and a texture held elsewhere stays Ready - and every host attaches once. A manager
	// attached again (here or to another renderer) would show those textures' factors for good while the pool reports idle,
	// so the attach names them instead of leaving that silent.
	const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
	if (table == nullptr)
	{
		return;
	}
	// A texture slot is one whose type loads through the texture asset type (the manager's registry names it).
	const assets::CAssetTypeRegistry* const types = Manager.GetStreamableManager().GetDesc().AssetTypes;
	const assets::CAssetTypeRegistry& registry = types != nullptr ? *types : assets::CAssetTypeRegistry::Get();
	uint32 unbacked = 0u;
	table->ForEachLive([&] (assets::HAsset Slot)
	{
		const assets::EAssetState state = table->GetState(Slot);
		if ((state != assets::EAssetState::Ready && state != assets::EAssetState::Cached)
			|| registry.Get(table->GetAssetType(Slot)).Runtime != &assets::GetTextureAssetType())
		{
			return;
		}
		const assets::STexturePoolSlotState pooled = Textures.GetSlotState(Slot);
		unbacked += !pooled.bQueued && !pooled.bWritten && !pooled.bPublished && pooled.Bytes == 0u ? 1u : 0u;
	});
	if (unbacked != 0u)
	{
		log::Error(
			log::Assets,
			"the GPU scene is given an asset manager holding {} texture(s) no GpuTextures pool backs (made resident by a pool "
			"detached since): they render their materials' factors until they load again",
			unbacked);
	}
}

void CGpuScene::ReleaseAssetClaims ()
{
	for (auto& [material, entry] : MaterialEntries)
	{
		if (entry.bClaimed)
		{
			ReleaseClaims(entry);
		}
	}
}

bool CGpuScene::IsStreamingIdle () const
{
	return FrameNumber > 0u && (Assets == nullptr || Assets->IsIdle());
}

void CGpuScene::BeginFrame ()
{
	FrameInstances.clear();
	FrameLights.clear();
	FramePortals.clear();
}

void CGpuScene::AddInstance (const SSceneInstance& Instance)
{
	// Extraction adds only Ready models (decision 36); whether the model draws is the published mesh's (EnsureModel).
	if (Instance.Model != nullptr && Instance.ModelHandle.IsValid())
	{
		FrameInstances.push_back(Instance);
	}
}

void CGpuScene::AddLight (const gpu::SLightData& Light)
{
	FrameLights.push_back(Light);
}

void CGpuScene::AddPortal (const gpu::SPortalData& Portal)
{
	FramePortals.push_back(Portal);
}

void CGpuScene::SetSky (const SSceneSky& Sky)
{
	FrameSky = Sky;
}

void CGpuScene::UploadTable (
	CRenderContext& Context,
	rhi::SGpuBuffer& Buffer,
	const void* Data,
	uint64 Size,
	uint32 Stride,
	FStringView Name)
{
	const uint64 required = (std::max<uint64>)(Size, Stride);
	if (!Buffer.IsValid() || Buffer.Size < required)
	{
		if (Buffer.IsValid())
		{
			Device->Destroy(Buffer);
		}
		uint64 capacity = 4096u;
		while (capacity < required)
		{
			capacity *= 2u;
		}
		// A structured SRV over the table, in Common as nvrhi creates every buffer of the default heap.
		Buffer = Device->CreateBuffer(
			nvrhi::BufferDesc().setByteSize(capacity).setStructStride(Stride).setDebugName(FString(Name).CStr()),
			rhi::SBufferViews { .Srv = rhi::EBufferViewKind::Structured });
	}
	// Read by every stage: D3D12's NON_PIXEL_SHADER_RESOURCE | PIXEL_SHADER_RESOURCE, bit for bit.
	if (Size > 0u)
	{
		Device->UploadBuffer(Context.CommandList, Buffer, Data, Size, 0u, nvrhi::ResourceStates::ShaderResource);
	}
	else
	{
		rhi::CBarrierBatch barriers;
		barriers.Transition(Buffer, nvrhi::ResourceStates::ShaderResource);
		barriers.Flush(Context.CommandList);
	}
}

void CGpuScene::AddGeometryUses ()
{
	// Decision 26 (2a): in instance order, so first-use order is the pool's write order and bindless SRV slots are taken in
	// today's order. One use per mesh per model entry (decision 25): a ContentVersion change of the mesh keeps it (the pool's
	// replacement writes the new version), a new mesh HAsset moves it. A mesh the pool does not hold yet (not admitted)
	// gets its use in a later Update. When it moves, the model's BLAS (built over the old mesh) goes first, as in
	// ReleaseUndrawnModels: the old mesh's buffers may become kept, and a kept version never has a BLAS (M9b decision 6),
	// whatever EnsureModel then makes of the new mesh (one with no RT stream builds none, and would leave the old record).
	for (const SSceneInstance& instance : FrameInstances)
	{
		SModelEntry& entry = Models[instance.ModelHandle];
		entry.LastUsedFrame = FrameNumber;
		const assets::HAsset mesh = instance.Model->Mesh.Handle;
		if (entry.bMeshUsed && entry.Mesh == mesh)
		{
			continue;
		}
		if (entry.bMeshUsed)
		{
			Geometry.ReleaseBlas(instance.ModelHandle);
			Geometry.RemoveGpuUse(entry.Mesh);
			entry.bMeshUsed = false;
		}
		entry.Mesh = mesh;
		if (mesh.IsValid() && Geometry.GetSlotState(mesh).bAdmitted)
		{
			Geometry.AddGpuUse(mesh);
			entry.bMeshUsed = true;
		}
	}
}

CGpuScene::SModelEntry& CGpuScene::EnsureModel (
	CRenderContext& Context,
	const SSceneInstance& Instance,
	bool& bOutChanged)
{
	SModelEntry& entry = Models[Instance.ModelHandle];
	entry.LastUsedFrame = FrameNumber;
	const SRenderModel& model = *Instance.Model;
	if (const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent())
	{
		entry.ContentVersion = table->GetContentVersion(Instance.ModelHandle);
	}
	// Decision 33: the scene draws a mesh only through what the pool published - its buffers, and that version's sections
	// and streams - never the live payload, so a mesh whose payload swapped draws its old version until the new publishes.
	entry.Published = entry.bMeshUsed ? Geometry.GetBuffers(entry.Mesh) : nullptr;
	entry.Blas = nullptr;
	if (entry.Published == nullptr || entry.Published->Sections.empty())
	{
		// Empty, failed or not published yet (decision 25): no draw and no TLAS instance. A BLAS built over an earlier version
		// (a mesh replaced by an empty one) goes with it: no TLAS instance names it and the drawn model would keep it alive past
		// the 600-update rule (a model with none: nothing).
		entry.Published = nullptr;
		Geometry.ReleaseBlas(Instance.ModelHandle);
		return entry;
	}
	const SGeometryBuffers& published = *entry.Published;
	// The rows follow what they are built from (decision 31's in-place refresh): the published mesh - its HAsset, its version
	// and its section count - and the model's version (a payload swap that names other materials keeps the mesh).
	if (entry.SectionCount != published.Sections.size() || entry.MeshContentVersion != published.ContentVersion
		|| entry.RowsMesh != entry.Mesh || entry.RowsModelVersion != entry.ContentVersion)
	{
		entry.SectionCount = static_cast<uint32>(published.Sections.size());
		entry.TriangleCount = published.Indices.size() / 3u;
		entry.BoundsMin = published.BoundsMin;
		entry.BoundsMax = published.BoundsMax;
		entry.MeshContentVersion = published.ContentVersion;
		entry.RowsMesh = entry.Mesh;
		entry.RowsModelVersion = entry.ContentVersion;
		bGeometryTableDirty = true;
		bOutChanged = true;
	}

	// The BLAS (decision 30): the pool's record for the mesh, that mesh's published version and the per-section opacity over
	// the model's materials (M9b decision 15: shared by every model that asks for the same key), found or queued here and
	// built by ServeBlases after the loop: one geometry per section, opaque unless the section's material is not
	// (MaterialIndex bounds-checked: out of range is the default material, opaque).
	std::vector<uint8> opaque(published.Sections.size());
	uint64 signature = kHashSeed;
	for (size_t s = 0; s < published.Sections.size(); ++s)
	{
		const uint32 mi = published.Sections[s].MaterialIndex;
		const SMaterial* material =
			mi < model.Materials.size() ? GetMaterialPayload(model.Materials[mi].Handle) : nullptr;
		const bool bNonOpaque = IsMaterialNonOpaque(material);
		opaque[s] = bNonOpaque ? 0u : 1u;
		signature = HashValue(signature, bNonOpaque);
	}
	entry.OpacitySignature = signature;
	SBlasInputs inputs;
	inputs.Mesh = entry.Mesh;
	inputs.OpaqueSections = opaque;
	inputs.OpacitySignature = signature;
#if FRT_WITH_DEV_TOOLS
	if (const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent())
	{
		inputs.DebugName = table->GetDebugName(Instance.ModelHandle);
	}
#endif
	// Its record's BLAS when built already; one built this Update is read after the queue is served (ServeBlases). A build
	// changes the scene; Update compares the pool's build count once around all models (GetStats walks every mesh).
	if (const SBlasEntry* const blas = Geometry.EnsureBlas(Instance.ModelHandle, inputs, Context))
	{
		entry.Blas = blas->Gpu.AccelStruct;
		entry.BlasBytes = blas->Gpu.Bytes;
	}
	return entry;
}

void CGpuScene::ServeBlases (CRenderContext& Context)
{
	// M9b decision 16: the queue the EnsureModel loop filled is built (first-ask order: instance order, as M9a built in
	// EnsureModel; at most BlasBuildsPerFrame records, the rest first in the next Update), then each frame instance's entry
	// with published buffers reads its record's BLAS as the pool holds it now. An entry whose record is not built (queued past
	// this Update, or failed) keeps no BLAS and is drawn in raster, an inactive TLAS instance (M9b decision 17); one with
	// nothing published asked for none (EnsureModel released its record).
	// M9b decision 43 item 6 (K2F): an instance whose entry was an inactive instance the last time it was one and has a BLAS
	// now lands in a TLAS the path-traced histories saw without it, so the renderer restarts them (HasDeferredBlasLanded).
	// The model's own transition, not its record's wait: a model whose key changed while its record waited (a republished
	// mesh, an opacity flip) gets a new record, built in its first serve, and a record built while its model was not drawn
	// reaches the TLAS only when the model is drawn again. Every Update runs this once, so the flag is set here, never
	// carried over.
	Geometry.ServeBlasQueue(Context);
	bDeferredBlasLanded = false;
	for (const SSceneInstance& instance : FrameInstances)
	{
		SModelEntry& entry = Models[instance.ModelHandle];
		if (entry.Published == nullptr)
		{
			continue;
		}
		const SBlasEntry* const blas = Geometry.FindBlas(instance.ModelHandle);
		if (blas != nullptr)
		{
			entry.Blas = blas->Gpu.AccelStruct;
			entry.BlasBytes = blas->Gpu.Bytes;
		}
		bDeferredBlasLanded = bDeferredBlasLanded || (blas != nullptr && entry.bInactiveInstance);
		entry.bInactiveInstance = blas == nullptr;
	}
}

void CGpuScene::DropUndrawableInstances ()
{
	// Decision 25: a model with nothing published this Update (empty, failed, not published yet) is no instance: no draw, no
	// TLAS instance. M9b decision 17: one with published buffers stays whatever its BLAS - drawn in raster, and an inactive TLAS
	// instance (BuildTlas) while its record waits in the queue or after its build failed.
	std::erase_if(
		FrameInstances,
		[this] (const SSceneInstance& Instance) { return Models[Instance.ModelHandle].Published == nullptr; });
}

void CGpuScene::BuildGeometryRows (const std::vector<const SSceneInstance*>& ModelOrder)
{
	GeometryTable.clear();
	for (const SSceneInstance* instance : ModelOrder)
	{
		const SRenderModel& model = *instance->Model;
		SModelEntry& entry = Models[instance->ModelHandle];
		const SGeometryBuffers& published = *entry.Published;
		entry.GeometryBase = static_cast<uint32>(GeometryTable.size());
		// M9b decision 17 (sub-piece K2): a mesh with no RT stream (no RT vertex buffer, so no SRV) is drawn in raster and has
		// no BLAS, so no ray hits it, and it registers no emitter either: next-event estimation would read an emitter's triangle
		// through this row's RT vertex SRV (Lights.hlsli, LoadTriangle), an index no descriptor has. Before K2 such a model
		// was no instance at all. Every engine mesh drawn by a renderer has the stream (SMesh::Flags' HasRtStream).
		const bool bRtStream = published.Gpu.RtVertexSrv != rhi::InvalidDescriptorIndex;
		uint32 emissiveLocal = 0u;
		for (size_t s = 0; s < published.Sections.size(); ++s)
		{
			const SMeshSection& section = published.Sections[s];
			// MaterialIndex bounds-checked (decision 33): out of range is row 0, the default material.
			const assets::HAsset materialSlot = section.MaterialIndex < model.Materials.size()
				? model.Materials[section.MaterialIndex].Handle
				: assets::HAsset {};
			const SMaterial* material = GetMaterialPayload(materialSlot);
			bool unused = false;
			gpu::SGeometryData g = {};
			g.VertexBufferSrv = published.Gpu.RtVertexSrv;
			g.IndexBufferSrv = published.Gpu.IndexSrv;
			g.VertexOffset = section.VertexOffset;
			g.IndexOffset = section.IndexOffset;
			g.MaterialIndex = EnsureMaterial(materialSlot, unused);
			g.TriangleCount = section.IndexCount / 3u;
			g.Flags = 0u;
			if (material && material->AlphaMode == EAlphaMode::Mask)
			{
				g.Flags |= gpu::GeometryFlag_AlphaTested;
			}
			if (material && material->AlphaMode == EAlphaMode::Blend)
			{
				g.Flags |= gpu::GeometryFlag_AlphaBlend;
			}
			if (material && material->bDoubleSided)
			{
				g.Flags |= gpu::GeometryFlag_DoubleSided;
			}
			g.EmissiveLocalBase = FRT_INVALID_INDEX;
			if (material && material->IsEmissive() && bRtStream)
			{
				g.Flags |= gpu::GeometryFlag_Emissive;
				g.EmissiveLocalBase = emissiveLocal;
				emissiveLocal += g.TriangleCount;
			}
			GeometryTable.push_back(g);
		}
		entry.EmissiveTriangleCount = emissiveLocal;
	}
}

void CGpuScene::ReleaseUndrawnModels ()
{
	// M9a decision 25's rule: a model entry no instance drew for UndrawnModelFrames (600) Updates releases its BLAS, then its
	// GPU use, and goes; a redraw makes a new entry, which adds a use again and builds its BLAS again. From M9b a mesh's last use
	// keeps its buffers (the pool's LRU releases them under budget pressure, decision 5), so a redraw within the budget writes
	// nothing. The BLAS goes first, so a kept version never has one (decision 6). Budget pressure overrides the wait (M9b
	// decision 7): while the GpuGeometry pool is over budget (assets::IsOverBudget, read here, at the end of Update, after
	// this Update's publications), an entry no instance drew in this Update goes at once, so its mesh's buffers become kept
	// and the next TickCpu can release them; an entry drawn in this Update never goes. A count of Updates and the budget's
	// bytes: deterministic.
	const uint64 undrawnUpdates = assets::IsOverBudget(Geometry) ? 0u : UndrawnModelFrames;
	for (auto it = Models.begin(); it != Models.end();)
	{
		if (FrameNumber > it->second.LastUsedFrame + undrawnUpdates)
		{
			Geometry.ReleaseBlas(it->first);
			if (it->second.bMeshUsed)
			{
				Geometry.RemoveGpuUse(it->second.Mesh);
			}
			it = Models.erase(it);
			bGeometryTableDirty = true;
		}
		else
		{
			++it;
		}
	}
}

void CGpuScene::WriteMaterialFactors (const SMaterial& Material, gpu::SMaterialData& Out)
{
	Out.BaseColorFactor = {
		Material.DiffuseAlbedo.R, Material.DiffuseAlbedo.G, Material.DiffuseAlbedo.B, Material.DiffuseAlbedo.A
	};
	const float e = Material.IsEmissive() ? Material.EmissiveIntensity : 0.0f;
	Out.EmissiveFactor = { Material.Emissive.R * e, Material.Emissive.G * e, Material.Emissive.B * e };
	Out.AlphaCutoff = Material.AlphaCutoff;
	Out.Metallic = Material.Metallic;
	Out.Roughness = Material.Roughness;
	Out.NormalScale = Material.NormalScale;
	Out.SpecularFactor = Material.SpecularFactor;
	Out.Flags = 0u;
	if (Material.AlphaMode == EAlphaMode::Mask)
	{
		Out.Flags |= gpu::MaterialFlag_AlphaMask;
	}
	if (Material.AlphaMode == EAlphaMode::Blend)
	{
		Out.Flags |= gpu::MaterialFlag_AlphaBlend;
	}
	if (Material.bDoubleSided)
	{
		Out.Flags |= gpu::MaterialFlag_DoubleSided;
	}
	Out.Ior = Material.Ior;
	Out.Transmission = Material.Transmission;
	Out.Pad0 = 0.0f;
}

void CGpuScene::WriteMaterialData (const SMaterial& Material, SMaterialEntry& Entry)
{
	gpu::SMaterialData& data = MaterialTable[Entry.Index];
	WriteMaterialFactors(Material, data);
	WriteTextureIndices(Entry, data);
	Entry.Epoch = Textures.GetResidencyEpoch();
}

void CGpuScene::WriteTextureIndices (const SMaterialEntry& Entry, gpu::SMaterialData& Out) const
{
	// A null HAsset (no claim) answers no SRV, as CTextureManager's InvalidHandle did (decision 10).
	Out.BaseColorTexture = Textures.GetSrv(Entry.Claims[0].Slot);
	Out.NormalTexture = Textures.GetSrv(Entry.Claims[1].Slot);
	Out.MetallicRoughnessTexture = Textures.GetSrv(Entry.Claims[2].Slot);
	Out.EmissiveTexture = Textures.GetSrv(Entry.Claims[3].Slot);
}

DirectX::XMFLOAT4 CGpuScene::GetTextureAverage (assets::HAsset Material, uint32 TextureSlot) const
{
	const auto it = Material.IsValid() ? MaterialEntries.find(Material) : MaterialEntries.end();
	if (it == MaterialEntries.end() || TextureSlot >= TextureSlotCount)
	{
		return { 1.0f, 1.0f, 1.0f, 1.0f };
	}
	// White until published, and for a null HAsset (decision 14).
	return Textures.GetAverageColor(it->second.Claims[TextureSlot].Slot);
}

const SMaterial* CGpuScene::GetMaterialPayload (assets::HAsset Material, uint32* OutContentVersion)
{
	const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
	if (!Material.IsValid() || table == nullptr || !table->IsLive(Material))
	{
		return nullptr;
	}
	if (OutContentVersion != nullptr)
	{
		*OutContentVersion = table->GetContentVersion(Material);
	}
	return static_cast<const SMaterial*>(table->GetPayload(Material));
}

assets::SAssetId64 CGpuScene::ResolveClaim (const SMaterial& Material, uint32 TextureSlot)
{
	// M9a decision 32: a texture is decided by the asset - its payload's id for the slot's leaf (null: no claim, white).
	switch (TextureSlot)
	{
		case 0u: return Material.BaseColorTexture.Id;
		case 1u: return Material.NormalTexture.Id;
		case 2u: return Material.MetallicRoughnessTexture.Id;
		default: return Material.EmissiveTexture.Id;
	}
}

void CGpuScene::TakeClaims (const SMaterial& Material, SMaterialEntry& Entry)
{
	// The new claims first, then the previous ones go (decision 12 (a)): an unchanged id is the same slot, which the new
	// request holds before the old one lets go, so it stays resident; a superseded texture drops to the soft cache.
	std::array<STextureClaim, TextureSlotCount> previous = std::move(Entry.Claims);
	for (uint32 slot = 0u; slot < TextureSlotCount; ++slot)
	{
		STextureClaim& claim = Entry.Claims[slot];
		claim = STextureClaim {};
		claim.Space = assets::MaterialTextureSlots[slot].Space;
		claim.Id = ResolveClaim(Material, slot);
		if (claim.Id.IsValid() && Assets != nullptr)
		{
			claim.Handle = Assets->GetStreamableManager().Request(
				std::span<const assets::SAssetId64>(&claim.Id, 1u), assets::ELoadPriority::Normal);
			claim.Slot = claim.Handle.GetSlot(0u);
		}
	}
	Entry.bClaimed = true;
	Entry.bReleased = false;
	for (STextureClaim& claim : previous)
	{
		claim.Handle.Release();
	}
}

void CGpuScene::ReleaseUndrawnClaims ()
{
	// Decision 12 (b): a material entry no instance drew for 600 Updates (the models' rule) releases its texture claims, so
	// their textures are Cached and evictable; its row keeps its SRVs, which nothing samples meanwhile.
	for (auto& [material, entry] : MaterialEntries)
	{
		if (entry.bClaimed && FrameNumber > entry.EnsuredUpdate + UndrawnClaimFrames)
		{
			ReleaseClaims(entry);
		}
	}
}

void CGpuScene::ReleaseClaims (SMaterialEntry& Entry)
{
	for (STextureClaim& claim : Entry.Claims)
	{
		claim.Handle.Release();
		claim.Slot = {};
	}
	Entry.bClaimed = false;
	Entry.bReleased = true;
}

bool CGpuScene::RefreshClaimSlots (SMaterialEntry& Entry)
{
	bool bMoved = false;
	for (STextureClaim& claim : Entry.Claims)
	{
		if (!claim.Handle.IsValid())
		{
			continue;   // no claim, or none taken (no manager attached)
		}
		if (const assets::HAsset slot = claim.Handle.GetSlot(0u); slot != claim.Slot)
		{
			claim.Slot = slot;
			bMoved = true;
		}
	}
	return bMoved;
}

void CGpuScene::ReportClaims (
	const SMaterial& Material,
	[[maybe_unused]] assets::HAsset MaterialSlot,
	const SMaterialEntry& Entry)
{
	const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
	if (table == nullptr)
	{
		return;
	}
	for (uint32 slot = 0u; slot < TextureSlotCount; ++slot)
	{
		const STextureClaim& claim = Entry.Claims[slot];
		if (!claim.Slot.IsValid() || !table->IsLive(claim.Slot))
		{
			continue;
		}
		const assets::STexturePoolSlotState state = Textures.GetSlotState(claim.Slot);
#if FRT_WITH_DEV_TOOLS
		// A Failed texture (decision 18), which answers the generated checker: its GPU writes failed (the pool's entry says
		// so), or its load failed before the pool saw it (its build, read, Decode or Finalize: the slot is Failed and the pool
		// holds no entry). The pool's or the load's LOAD001 line named the texture; this one names who claims it, once per
		// (texture, material, slot).
		const bool bLoadFailed =
			!state.bFailed && !state.bPublished && table->GetState(claim.Slot) == assets::EAssetState::Failed;
		if (state.bFailed || bLoadFailed)
		{
			const uint64 key = (claim.Id.Value * 31u) ^ (SAssetHash {}(MaterialSlot) * 7u) ^ slot;
			if (FailedClaimLogged.insert(key).second)
			{
				log::Error(
					log::Assets,
					"texture {}, whose {} failed, is claimed by material '{}' for {} (a {} slot): it renders the checker",
					table->GetDebugName(claim.Slot), bLoadFailed ? "load" : "GPU writes", Material.Name,
					assets::MaterialTextureSlots[slot].Path, assets::GetTextureColorSpaceName(claim.Space));
			}
			continue;
		}
#endif
		if (!state.bPublished)
		{
			continue;
		}
		const auto* const texture = static_cast<const STexture*>(table->GetPayload(claim.Slot));
		if (texture == nullptr || texture->ColorSpace == claim.Space)
		{
			continue;
		}
		// Decision 28 at run time: a use the recordings did not show, never silent mis-shading. Once per (texture, slot space).
		if (!SpaceMismatchLogged.insert((claim.Id.Value * 3u) ^ static_cast<uint64>(claim.Space)).second)
		{
			continue;
		}
		const assets::SMaterialTextureSlot& info = assets::MaterialTextureSlots[slot];
		log::Warning(
			log::Assets,
			"{} {}: material '{}' claims it for {}, a {} slot, and it is built as {}: run FRT.bat assets migrate texture-colorspaces to give it "
			"the space its uses need",
			FormatDiagnosticCode(assets::Mig002), table->GetDebugName(claim.Slot), Material.Name, info.Path,
			assets::GetTextureColorSpaceName(claim.Space), assets::GetTextureColorSpaceName(texture->ColorSpace));
	}
}

#if FRT_WITH_DEV_TOOLS
CGpuScene::SMaterialEntriesCheck CGpuScene::CheckMaterialEntries () const
{
	// M9a decision 33: every entry the last Update drew, transients' included (M7 decision 46's skip went with the bridge).
	SMaterialEntriesCheck check;
	for (const auto& [slot, entry] : MaterialEntries)
	{
		uint32 version = 0u;
		const SMaterial* const material = GetMaterialPayload(slot, &version);
		if (material == nullptr)
		{
			continue;
		}
		if (entry.EnsuredUpdate != FrameNumber)
		{
			// Not drawn by the last Update: nothing brought its entry up to date, and no geometry reads its row.
			++check.Undrawn;
			continue;
		}
		++check.Checked;
		FString mismatch;
		if (entry.Index >= MaterialTable.size())
		{
			mismatch = FString::Format(
				"its entry's table index {} is past the table's {} rows", entry.Index, MaterialTable.size());
		}
		else if (entry.ContentVersion != version)
		{
			mismatch =
				FString::Format("its entry's content version is {}, the slot's {}", entry.ContentVersion, version);
		}
		else
		{
			const gpu::SMaterialData& row = MaterialTable[entry.Index];
			gpu::SMaterialData expected = row;
			WriteMaterialFactors(*material, expected);
			if (std::memcmp(&expected, &row, sizeof(row)) != 0)
			{
				mismatch = FString::Format(
					"its table row {} differs from its values at content version {}", entry.Index, version);
			}
		}
		if (!mismatch.IsEmpty() && check.Mismatched++ == 0u)
		{
			const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
			check.FirstMismatch = FString::Format(
				"material {:016x} ({}): {}", table != nullptr ? table->GetId64(slot).Value : 0u, material->Name,
				mismatch);
		}
	}
	return check;
}

CGpuScene::STextureClaimsCheck CGpuScene::CheckTextureClaims () const
{
	STextureClaimsCheck check;
	const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
	// A claim is its request as well as its id: the request names the id (canonical once resolved) and so does its slot.
	const auto names = [this] (assets::SAssetId64 Named, assets::SAssetId64 Claimed)
	{
		return Named == Claimed || Named == Assets->GetCatalog().ResolveAlias(Claimed);
	};
	// While the manager is idle nothing is held or waits for the catalog, so every request has its slot; the claims without
	// one are decision 8's held requests, which keep the manager busy.
	const bool bIdle = Assets != nullptr && Assets->IsIdle();
	for (const auto& [materialSlot, entry] : MaterialEntries)
	{
		uint32 version = 0u;
		const SMaterial* const material = GetMaterialPayload(materialSlot, &version);
		if (material == nullptr || entry.EnsuredUpdate != FrameNumber || !entry.bClaimed)
		{
			continue;
		}
		++check.Checked;
		FString stale;
		if (entry.ContentVersion != version)
		{
			stale = FString::Format("its entry's content version is {}, the slot's {}", entry.ContentVersion, version);
		}
		const gpu::SMaterialData& row = MaterialTable[entry.Index];
		const uint32 rowSrvs[TextureSlotCount] = {
			row.BaseColorTexture, row.NormalTexture, row.MetallicRoughnessTexture, row.EmissiveTexture
		};
		for (uint32 slot = 0u; slot < TextureSlotCount && stale.IsEmpty(); ++slot)
		{
			const STextureClaim& claim = entry.Claims[slot];
			const auto leaf = assets::MaterialTextureSlots[slot].Path;
			const assets::SAssetId64 expected = ResolveClaim(*material, slot);
			if (expected != claim.Id)
			{
				stale = FString::Format(
					"its {} claim is {:016x}, the rule gives {:016x}", leaf, claim.Id.Value, expected.Value);
			}
			else if (!claim.Id.IsValid() || Assets == nullptr)
			{
				// No claim, or one with no manager to take it from: no request and no slot, so no SRV (decision 10's null HAsset).
				if (claim.Handle.IsValid() || claim.Slot.IsValid())
				{
					stale = FString::Format("its {} claims nothing, yet holds a request or a slot", leaf);
				}
			}
			else if (!claim.Handle.IsValid() || claim.Handle.GetNum() != 1u || !names(claim.Handle.GetId(0u), claim.Id))
			{
				stale = FString::Format("its {} claim of {:016x} holds no request of it", leaf, claim.Id.Value);
			}
			else if (claim.Slot != claim.Handle.GetSlot(0u))
			{
				stale = FString::Format("its {} claim's slot is not its request's", leaf);
			}
			else if (claim.Slot.IsValid() && table != nullptr && !names(table->GetId64(claim.Slot), claim.Id))
			{
				stale = FString::Format(
					"its {} claim's slot holds {:016x}, not {:016x}", leaf, table->GetId64(claim.Slot).Value,
					claim.Id.Value);
			}
			else if (!claim.Slot.IsValid() && bIdle)
			{
				stale = FString::Format(
					"its {} claim of {:016x} has no slot with nothing held or loading", leaf, claim.Id.Value);
			}
			else if (rowSrvs[slot] != Textures.GetSrv(claim.Slot))
			{
				stale = FString::Format(
					"its row's {} index is {}, the pool's SRV {}", leaf, rowSrvs[slot], Textures.GetSrv(claim.Slot));
			}
		}
		if (!stale.IsEmpty() && check.Stale++ == 0u)
		{
			check.FirstStale = FString::Format("material '{}': {}", material->Name, stale);
		}
	}
	log::Info(
		log::Assets, "texture claims: {} checked, {} stale{}", check.Checked, check.Stale,
		check.FirstStale.IsEmpty() ? FString() : FString::Format(" (first: {})", check.FirstStale));
	return check;
}
#endif

uint32 CGpuScene::EnsureMaterial (assets::HAsset MaterialSlot, bool& bOutChanged)
{
	uint32 version = 0u;
	const SMaterial* const material = GetMaterialPayload(MaterialSlot, &version);
	if (material == nullptr)
	{
		return 0u;   // table slot 0 is the default material
	}
	auto it = MaterialEntries.find(MaterialSlot);
	const bool bNew = it == MaterialEntries.end();
	if (bNew)
	{
		SMaterialEntry entry;
		entry.Index = static_cast<uint32>(MaterialTable.size());
		MaterialTable.push_back({});
		it = MaterialEntries.emplace(MaterialSlot, std::move(entry)).first;
	}
	SMaterialEntry& entry = it->second;
	// EnsureMaterial runs once per instance and table pass: what is checked once per Update runs on the first call.
	const bool bFirstThisUpdate = entry.EnsuredUpdate != FrameNumber;
	entry.EnsuredUpdate = FrameNumber;
	bool bSlotsMoved = false;
	if (bNew || entry.ContentVersion != version || (!entry.bClaimed && !entry.bReleased))
	{
		// New, or an existing entry whose slot's ContentVersion moved: a reload swapped in a new payload (M7 decision 23, M9a
		// decision 33), refreshed in place - the entry keeps its table row. Its textures are claimed by the payload's ids (M8
		// decision 10, M9a decision 32), in today's slot order and spaces, and the superseded claims released (decision 12 (a)).
		bMaterialVersionChanged = bMaterialVersionChanged || (!bNew && entry.ContentVersion != version);
		TakeClaims(*material, entry);
		entry.ContentVersion = version;
		bMaterialTableDirty = true;
		bOutChanged = true;
	}
	else if (!entry.bClaimed)
	{
		// Drawn again after its claims were released (decision 12 (b)): the same ids again, silently - its row changes, and
		// the scene with it, only when an SRV differs from the one it holds (a revived Cached texture is still resident).
		TakeClaims(*material, entry);
		gpu::SMaterialData row = MaterialTable[entry.Index];
		WriteTextureIndices(entry, row);
		if (std::memcmp(&row, &MaterialTable[entry.Index], sizeof(row)) != 0)
		{
			bMaterialTableDirty = true;
			bOutChanged = true;
		}
	}
	else if (bFirstThisUpdate)
	{
		// A claim's slot is its request's (decision 8): a Normal request the GpuTextures budget held has none until the manager
		// admits it, and the texture it then loads publishes under that slot.
		bSlotsMoved = RefreshClaimSlots(entry);
	}
	if (bMaterialTableDirty)
	{
		WriteMaterialData(*material, entry);
		ReportClaims(*material, MaterialSlot, entry);
	}
	else if (bSlotsMoved || entry.Epoch != Textures.GetResidencyEpoch())
	{
		// Residency moved since the row was written (decision 13), or a held claim got its slot: the row follows when drawn,
		// marking the scene changed only when its bytes change, so an equal row resets no accumulation.
		gpu::SMaterialData row = MaterialTable[entry.Index];
		WriteTextureIndices(entry, row);
		if (std::memcmp(&row, &MaterialTable[entry.Index], sizeof(row)) != 0)
		{
			MaterialTable[entry.Index] = row;
			bMaterialTableDirty = true;
			bOutChanged = true;
		}
		entry.Epoch = Textures.GetResidencyEpoch();
		ReportClaims(*material, MaterialSlot, entry);
	}
	return entry.Index;
}

void CGpuScene::UpdateModelEntries (CRenderContext& Context, bool& bOutChanged)
{
	// Compactions due this Update (a record's build frame + MaxFramesInFlight + 1, decision 30; once per record, M9b decision
	// 15), in the order the records were made, before the builds, so each model's BLAS read below is the one the TLAS names.
	Geometry.UpdateCompaction(Context);
	// Models: each drawn model's published buffers and BLAS record (decisions 30, 33; M9b decisions 15, 16), the records asked
	// for in instance order and the queue served right after the loop (at most BlasBuildsPerFrame builds), then each entry's
	// BLAS read from the pool. A model whose mesh has no published buffers (empty, failed, not yet published) is no instance
	// this frame: no draw, no TLAS instance (decision 25). One with published buffers and no BLAS (its record waits in the
	// queue, or its build failed) is drawn in raster and is an inactive TLAS instance, a null BLAS that no ray hits (M9b
	// decision 17): raster reads no acceleration structure, so no raster pixel waits for a BLAS, and the TLAS instance index
	// stays the instance buffer's. A BLAS built this Update changes the scene (its count read once here: GetStats walks every
	// mesh and BLAS), so a deferred build's landing resets the path tracer's accumulation as any scene change does. A model
	// that was an inactive instance and has its BLAS now also restarts the real-time path-traced histories
	// (HasDeferredBlasLanded, set by ServeBlases; M9b decision 43 item 6).
	const uint32 blasBuiltBefore = Geometry.GetStats().BlasBuilt;
	for (const SSceneInstance& instance : FrameInstances)
	{
		EnsureModel(Context, instance, bOutChanged);
	}
	ServeBlases(Context);
	if (Geometry.GetStats().BlasBuilt != blasBuiltBefore)
	{
		bOutChanged = true;
	}
	DropUndrawableInstances();
}

bool CGpuScene::Update (CRenderContext& Context)
{
	++FrameNumber;
	bool bChanged = false;
	bMaterialVersionChanged = false;
	nvrhi::ICommandList* cmd = Context.CommandList;

	if (MaterialTable.empty())
	{
		// Slot 0: neutral grey dielectric for meshes without a material.
		gpu::SMaterialData def = {};
		def.BaseColorFactor = { 0.8f, 0.8f, 0.8f, 1.0f };
		def.Roughness = 0.6f;
		def.NormalScale = 1.0f;
		def.SpecularFactor = 1.0f;
		def.AlphaCutoff = 0.5f;
		def.Ior = 1.5f;
		def.BaseColorTexture = def.NormalTexture = def.MetallicRoughnessTexture = def.EmissiveTexture =
			FRT_INVALID_INDEX;
		MaterialTable.push_back(def);
	}

	if (!bEnergyLutBaked)
	{
		BakeEnergyLut(Context);
	}

	// M9a decision 26 (2a): the geometry-use pass, before the residency tick, so the meshes first drawn this frame are
	// written and published in this Update's tick.
	for (auto& [model, entry] : Models)
	{
		entry.Published = nullptr;
		entry.Blas = nullptr;
	}
	AddGeometryUses();

	{
		FRT_GPU_SCOPE(cmd, "Scene_TextureUploads");
		// The asset system's GPU residency tick (asset-manager M6 decision 40), at the position CTextureManager::Update had,
		// through the streamable manager the renderer attached; none attached, no call. The GpuTextures pool (M8 decision 5)
		// issues its writes and publishes there, then the GpuGeometry pool (M9a decision 26): the newly used meshes' buffers
		// in use order, one batch, waited for and published in this tick.
		if (ResidencyTick)
		{
			ResidencyTick(Context);
		}
		if (Textures.TakePublishedCount() > 0u)
		{
			// New texture residency changes material entries (and the image), as Update returning true did (decision 13).
			bMaterialTableDirty = true;
			bChanged = true;
		}
		if (Geometry.TakePublishedCount() > 0u)
		{
			bGeometryTableDirty = true;
			bChanged = true;
		}
	}

	// The models' work: compactions, the EnsureModel loop, the queue served, the BlasBuilt check and the undrawable
	// instances dropped, in that order (UpdateModelEntries; M9b decisions 15-17).
	UpdateModelEntries(Context, bChanged);

	// Evict models nobody has drawn for a while (e.g. destroyed entities).
	ReleaseUndrawnModels();

	// Materials of every visible section.
	{
		// First pass may grow the table; a second pass writes entries if anything got dirty.
		for (uint32 pass = 0; pass < 2; ++pass)
		{
			for (const SSceneInstance& instance : FrameInstances)
			{
				const SRenderModel& model = *instance.Model;
				for (const assets::TAssetHandle<SMaterial>& material : model.Materials)
				{
					EnsureMaterial(material.Handle, bChanged);
				}
			}
			if (!bMaterialTableDirty)
			{
				break;
			}
		}
		ReleaseUndrawnClaims();
	}

	// Geometry table: one contiguous range per model, ordered deterministically by first use.
	uint64 layoutHash = kHashSeed;
	std::vector<const SSceneInstance*> modelOrder;
	{
		std::unordered_set<assets::HAsset, SAssetHash> seen;
		for (const SSceneInstance& instance : FrameInstances)
		{
			if (seen.insert(instance.ModelHandle).second)
			{
				modelOrder.push_back(&instance);
				// What each model's rows and emissive triangles are built from (EnsureModel's refresh): its mesh, that mesh's
				// published version and the model's own version, so a mesh or model swap rebuilds both.
				const SModelEntry& entry = Models[instance.ModelHandle];
				layoutHash = HashValue(layoutHash, instance.ModelHandle);
				layoutHash = HashValue(layoutHash, entry.RowsMesh);
				layoutHash = HashValue(layoutHash, entry.MeshContentVersion);
				layoutHash = HashValue(layoutHash, entry.RowsModelVersion);
			}
		}
	}
	if (layoutHash != GeometryLayoutHash)
	{
		bGeometryTableDirty = true;
		GeometryLayoutHash = layoutHash;
	}
	if (bGeometryTableDirty || bMaterialTableDirty)
	{
		BuildGeometryRows(modelOrder);
		UploadTable(
			Context, GeometryBuffer, GeometryTable.data(), GeometryTable.size() * sizeof(gpu::SGeometryData),
			sizeof(gpu::SGeometryData), "GeometryTable");
		bGeometryTableDirty = false;
		bChanged = true;
	}
	if (bMaterialTableDirty)
	{
		UploadTable(
			Context, MaterialBuffer, MaterialTable.data(), MaterialTable.size() * sizeof(gpu::SMaterialData),
			sizeof(gpu::SMaterialData), "MaterialTable");
		bMaterialTableDirty = false;
		bChanged = true;
	}

	// Instances + emissive triangle ranges.
	InstanceTable.resize(FrameInstances.size());
	uint64 instanceHash = kHashSeed;
	uint64 emissiveHash = kHashSeed;
	uint32 emissiveCursor = 0u;
	DirectX::XMFLOAT3 sceneMin = { 1e30f, 1e30f, 1e30f };
	DirectX::XMFLOAT3 sceneMax = { -1e30f, -1e30f, -1e30f };
	std::unordered_map<uint64, DirectX::XMFLOAT3X4> currentTransforms;
	currentTransforms.reserve(FrameInstances.size());
	for (size_t i = 0; i < FrameInstances.size(); ++i)
	{
		const SSceneInstance& src = FrameInstances[i];
		const SModelEntry& model = Models[src.ModelHandle];
		gpu::SInstanceData& dst = InstanceTable[i];
		StoreRows(src.ObjectToWorld, dst.ObjectToWorld);
		const auto prev = PreviousTransforms.find(src.Key);
		StoreRows(prev != PreviousTransforms.end() ? prev->second : src.ObjectToWorld, dst.PrevObjectToWorld);
		const bool bNegative = ComputeNormalMatrix(src.ObjectToWorld, dst.NormalToWorld);
		dst.GeometryBase = model.GeometryBase;
		dst.GeometryCount = model.SectionCount;
		dst.Flags =
			(bNegative ? gpu::InstanceFlag_NegativeDeterminant : 0u) | (src.bHelper ? gpu::InstanceFlag_Helper : 0u);
		dst.EmissiveTriangleBase = FRT_INVALID_INDEX;
		if (model.EmissiveTriangleCount > 0u && !src.bHelper)
		{
			dst.EmissiveTriangleBase = emissiveCursor;
			emissiveCursor += model.EmissiveTriangleCount;
			emissiveHash = HashValue(emissiveHash, src.ModelHandle);
			emissiveHash = HashValue(emissiveHash, i);
		}
		currentTransforms[src.Key] = src.ObjectToWorld;
		instanceHash = HashValue(instanceHash, src.ModelHandle);
		instanceHash = HashValue(instanceHash, src.ObjectToWorld);
		instanceHash = HashValue(instanceHash, src.bHelper);

		if (!src.bHelper)
		{
			for (uint32 c = 0; c < 8u; ++c)
			{
				const DirectX::XMFLOAT3 corner = TransformPoint(
					src.ObjectToWorld, (c & 1u) ? model.BoundsMax.x : model.BoundsMin.x,
					(c & 2u) ? model.BoundsMax.y : model.BoundsMin.y, (c & 4u) ? model.BoundsMax.z : model.BoundsMin.z);
				sceneMin = {
					(std::min)(sceneMin.x, corner.x), (std::min)(sceneMin.y, corner.y), (std::min)(sceneMin.z, corner.z)
				};
				sceneMax = {
					(std::max)(sceneMax.x, corner.x), (std::max)(sceneMax.y, corner.y), (std::max)(sceneMax.z, corner.z)
				};
			}
		}
	}
	PreviousTransforms = std::move(currentTransforms);
	if (!FrameInstances.empty() && sceneMax.x >= sceneMin.x)
	{
		SceneCenter = {
			0.5f * (sceneMin.x + sceneMax.x), 0.5f * (sceneMin.y + sceneMax.y), 0.5f * (sceneMin.z + sceneMax.z)
		};
		SceneMin = sceneMin;
		SceneMax = sceneMax;
		const float dx = sceneMax.x - sceneMin.x, dy = sceneMax.y - sceneMin.y, dz = sceneMax.z - sceneMin.z;
		SceneRadius = (std::max)(0.5f * std::sqrt(dx * dx + dy * dy + dz * dz), 1.0f);
	}
	if (instanceHash != InstanceHash)
	{
		InstanceHash = instanceHash;
		bChanged = true;
	}
	UploadTable(
		Context, InstanceBuffer, InstanceTable.data(), InstanceTable.size() * sizeof(gpu::SInstanceData),
		sizeof(gpu::SInstanceData), "InstanceTable");

	// Emissive triangles (rebuilt only when the set of emissive instances changes).
	emissiveHash = HashValue(emissiveHash, GeometryLayoutHash);
	// Streamed emissive textures change the per-triangle power estimates: the pool's residency epoch (decision 13), which in
	// a capture run moves exactly when the resident count did.
	emissiveHash = HashValue(emissiveHash, Textures.GetResidencyEpoch());
	if (emissiveHash != EmissiveLayoutHash)
	{
		EmissiveLayoutHash = emissiveHash;
		EmissiveTriangles.clear();
		EmissiveTriangles.reserve(emissiveCursor);
		for (size_t i = 0; i < FrameInstances.size(); ++i)
		{
			const gpu::SInstanceData& inst = InstanceTable[i];
			if (inst.EmissiveTriangleBase == FRT_INVALID_INDEX)
			{
				continue;
			}
			const SRenderModel& model = *FrameInstances[i].Model;
			// The published version's sections and CPU streams (decision 33), never the live payload.
			const SGeometryBuffers& published = *Models[FrameInstances[i].ModelHandle].Published;
			const DirectX::XMFLOAT3X4& xf = FrameInstances[i].ObjectToWorld;
			for (size_t s = 0; s < published.Sections.size(); ++s)
			{
				const gpu::SGeometryData& g = GeometryTable[inst.GeometryBase + s];
				if (g.EmissiveLocalBase == FRT_INVALID_INDEX)
				{
					continue;
				}
				const gpu::SMaterialData& m = MaterialTable[g.MaterialIndex];
				const SMeshSection& section = published.Sections[s];
				// MaterialIndex bounds-checked (decision 33, `:1518` at BASE): out of range has no entry, so white.
				const assets::HAsset material = section.MaterialIndex < model.Materials.size()
					? model.Materials[section.MaterialIndex].Handle
					: assets::HAsset {};
				const DirectX::XMFLOAT4 avg = GetTextureAverage(material, 3u);
				const float er = m.EmissiveFactor.x * avg.x;
				const float eg = m.EmissiveFactor.y * avg.y;
				const float eb = m.EmissiveFactor.z * avg.z;
				for (uint32 t = 0; t < g.TriangleCount; ++t)
				{
					const uint32 i0 = published.Indices[section.IndexOffset + t * 3u + 0u] + section.VertexOffset;
					const uint32 i1 = published.Indices[section.IndexOffset + t * 3u + 1u] + section.VertexOffset;
					const uint32 i2 = published.Indices[section.IndexOffset + t * 3u + 2u] + section.VertexOffset;
					const Vector3f& a = published.Vertices[i0].Position;
					const Vector3f& b = published.Vertices[i1].Position;
					const Vector3f& c = published.Vertices[i2].Position;
					const DirectX::XMFLOAT3 pa = TransformPoint(xf, a.x, a.y, a.z);
					const DirectX::XMFLOAT3 pb = TransformPoint(xf, b.x, b.y, b.z);
					const DirectX::XMFLOAT3 pc = TransformPoint(xf, c.x, c.y, c.z);
					const float e1x = pb.x - pa.x, e1y = pb.y - pa.y, e1z = pb.z - pa.z;
					const float e2x = pc.x - pa.x, e2y = pc.y - pa.y, e2z = pc.z - pa.z;
					const float cx = e1y * e2z - e1z * e2y, cy = e1z * e2x - e1x * e2z, cz = e1x * e2y - e1y * e2x;
					const float area = 0.5f * std::sqrt(cx * cx + cy * cy + cz * cz);

					gpu::SEmissiveTriangle tri = {};
					tri.InstanceIndex = static_cast<uint32>(i);
					tri.GeometryIndex = inst.GeometryBase + static_cast<uint32>(s);
					tri.PrimitiveIndex = t;
					tri.AverageRadiance = { er, eg, eb };
					tri.Area = area;
					// Two-sided emitters radiate pi * L per unit area per side.
					tri.Power = Luminance(er, eg, eb) * area * kPi;
					EmissiveTriangles.push_back(tri);
				}
			}
		}
		UploadTable(
			Context, EmissiveBuffer, EmissiveTriangles.data(),
			EmissiveTriangles.size() * sizeof(gpu::SEmissiveTriangle), sizeof(gpu::SEmissiveTriangle),
			"EmissiveTriangles");
		bChanged = true;
		LightHash = 0u;   // force the alias table to be rebuilt
	}
	else
	{
		// Instance order may have shifted without changing the emissive set's identity hash
		// (hash includes indices, so this branch only keeps the buffer valid).
		if (!EmissiveBuffer.IsValid())
		{
			UploadTable(Context, EmissiveBuffer, nullptr, 0u, sizeof(gpu::SEmissiveTriangle), "EmissiveTriangles");
		}
	}

	// Sky bake (only when its parameters change).
	{
		uint64 skyHash = kHashSeed;
		skyHash = HashValue(skyHash, FrameSky.Constants);
		skyHash = HashValue(skyHash, FrameSky.bSkyEnabled);
		if (skyHash != SkyHash)
		{
			SkyHash = skyHash;
			BakeSky(Context);
			bChanged = true;
		}
	}

	BuildLightTables(Context);

	// Portals.
	UploadTable(
		Context, PortalBuffer, FramePortals.data(), FramePortals.size() * sizeof(gpu::SPortalData),
		sizeof(gpu::SPortalData), "Portals");

	BuildTlas(Context);

	// Raster preview draws.
	Draws.clear();
	for (size_t i = 0; i < FrameInstances.size(); ++i)
	{
		const SRenderModel& model = *FrameInstances[i].Model;
		const SModelEntry& entry = Models[FrameInstances[i].ModelHandle];
		const SGeometryBuffers& published = *entry.Published;
		for (size_t s = 0; s < published.Sections.size(); ++s)
		{
			const SMeshSection& section = published.Sections[s];
			SSceneDraw draw;
			draw.VertexBuffer = published.Gpu.Buffers[static_cast<uint32>(EGeometryStream::Vertices)];
			draw.IndexBuffer = published.Gpu.Buffers[static_cast<uint32>(EGeometryStream::Indices)];
			draw.InstanceIndex = static_cast<uint32>(i);
			draw.GeometryIndex = entry.GeometryBase + static_cast<uint32>(s);
			draw.IndexCount = section.IndexCount;
			draw.IndexOffset = section.IndexOffset;
			draw.VertexOffset = static_cast<int32>(section.VertexOffset);
			const SMaterial* material = section.MaterialIndex < model.Materials.size()
				? GetMaterialPayload(model.Materials[section.MaterialIndex].Handle)
				: nullptr;
			draw.bAlphaBlend = material && material->AlphaMode == EAlphaMode::Blend;
			draw.bAlphaTested = material && material->AlphaMode == EAlphaMode::Mask;
			draw.bHelper = FrameInstances[i].bHelper;
			const DirectX::XMFLOAT3 lo = section.BoundsMin;
			const DirectX::XMFLOAT3 hi = section.BoundsMax;
			draw.BoundsMin = { 1e30f, 1e30f, 1e30f };
			draw.BoundsMax = { -1e30f, -1e30f, -1e30f };
			for (uint32 c = 0; c < 8u; ++c)
			{
				const DirectX::XMFLOAT3 p = TransformPoint(
					FrameInstances[i].ObjectToWorld, (c & 1u) ? hi.x : lo.x, (c & 2u) ? hi.y : lo.y,
					(c & 4u) ? hi.z : lo.z);
				draw.BoundsMin = {
					(std::min)(draw.BoundsMin.x, p.x), (std::min)(draw.BoundsMin.y, p.y),
					(std::min)(draw.BoundsMin.z, p.z)
				};
				draw.BoundsMax = {
					(std::max)(draw.BoundsMax.x, p.x), (std::max)(draw.BoundsMax.y, p.y),
					(std::max)(draw.BoundsMax.z, p.z)
				};
			}
			Draws.push_back(draw);
		}
	}
	UpdateRasterLighting();

	// Stats.
	Stats = {};
	Stats.Instances = static_cast<uint32>(FrameInstances.size());
	Stats.Models = static_cast<uint32>(Models.size());
	// From the published versions and the pool's BLASes (decision 33): its records, so a record two models share counts once
	// (M9b decision 15).
	Stats.BlasBytes = Geometry.GetStats().BlasBytes;
	Stats.BlasCompacted = Geometry.CountCompactedBlases();
	for (const SSceneInstance& instance : FrameInstances)
	{
		Stats.Triangles += Models[instance.ModelHandle].TriangleCount;
	}
	Stats.Materials = static_cast<uint32>(MaterialTable.size());
	Stats.AnalyticLights = static_cast<uint32>(LightTable.size());
	Stats.EmissiveTriangles = static_cast<uint32>(EmissiveTriangles.size());
	{
		const assets::STexturePoolStats pool = Textures.GetStats();
		Stats.TexturesResident = pool.ResidentCount;
		Stats.TexturesPending = pool.PendingCount;
		Stats.TextureBytes = pool.ResidentBytes;
	}

#if FRT_WITH_DEV_TOOLS
	// A requested check of the material entries (asset-manager M7 decision 24), now that this Update wrote them and before
	// the next frame's Pump may write a material again (RequestMaterialEntriesCheck).
	if (bMaterialEntriesCheckRequested)
	{
		bMaterialEntriesCheckRequested = false;
		RequestedMaterialEntriesCheck = CheckMaterialEntries();
	}
#endif
	return bChanged;
}

void CGpuScene::BuildLightTables (CRenderContext& Context)
{
	LightTable.clear();
	SunLightIndex = FRT_INVALID_INDEX;
	SkyLightIndex = FRT_INVALID_INDEX;

	const SSkyConstants& sky = FrameSky.Constants;
	if (FrameSky.bSunEnabled && sky.SunIntensity > 0.0f)
	{
		gpu::SLightData sun = {};
		sun.Type = gpu::LightType_Sun;
		sun.Flags = gpu::LightFlag_CastsShadows;
		const float cosRadius = std::cos((std::max)(FrameSky.SunAngularRadius, 1e-4f));
		sun.Radius = cosRadius;
		sun.SolidAngle = 2.0f * kPi * (1.0f - cosRadius);
		// SunDirection points from the sun toward the scene; lights store the direction TO it.
		float dx = -sky.SunDirection.x, dy = -sky.SunDirection.y, dz = -sky.SunDirection.z;
		const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
		if (len > 0.0f)
		{
			dx /= len;
			dy /= len;
			dz /= len;
		}
		sun.AxisU = { dx, dy, dz };
		// SunIntensity is the irradiance at normal incidence; spread it over the disk.
		const float scale = sky.SunIntensity / sun.SolidAngle;
		sun.Radiance = { sky.SunColor.R * scale, sky.SunColor.G * scale, sky.SunColor.B * scale };
		SunLightIndex = static_cast<uint32>(LightTable.size());
		LightTable.push_back(sun);
	}
	if (FrameSky.bSkyEnabled && sky.SkyIntensity > 0.0f)
	{
		gpu::SLightData skyLight = {};
		skyLight.Type = gpu::LightType_Sky;
		SkyLightIndex = static_cast<uint32>(LightTable.size());
		LightTable.push_back(skyLight);
	}
	for (const gpu::SLightData& light : FrameLights)
	{
		LightTable.push_back(light);
	}

	// Selection weights: estimated emitted power (pbrt PowerLightSampler-style). Distant lights
	// are weighted by the power they deliver to a disk of the scene radius; RIS corrects the
	// global estimate per shading point. With portals the scene is a closed interior that sun
	// and sky only enter through the portal openings: weight them by the power crossing those
	// (projected) openings instead. Over the scene disk they would take nearly every NEE sample
	// even where they are occluded, starving the interior emitters (whose light then arrives by
	// BSDF sampling alone, as fireflies). Selection only changes noise, never the expectation.
	std::vector<float> weights;
	weights.reserve(LightTable.size() + EmissiveTriangles.size());
	const float sceneArea = kPi * SceneRadius * SceneRadius;
	float skyArea = sceneArea;
	float portalArea = 0.0f;
	if (bPortalWeightedLightSelection)
	{
		for (const gpu::SPortalData& portal : FramePortals)
		{
			portalArea += portal.Area;
		}
	}
	if (portalArea > 0.0f)
	{
		skyArea = portalArea;
	}
	float sunPower = 0.0f, skyPower = 0.0f, analyticPower = 0.0f, emissivePower = 0.0f;
	for (const gpu::SLightData& light : LightTable)
	{
		float power = 0.0f;
		switch (light.Type)
		{
			case gpu::LightType_Sun:
			{
				float sunArea = sceneArea;
				if (portalArea > 0.0f)
				{
					sunArea = 0.0f;
					for (const gpu::SPortalData& portal : FramePortals)
					{
						const float c = portal.Normal.x * light.AxisU.x + portal.Normal.y * light.AxisU.y
							+ portal.Normal.z * light.AxisU.z;
						sunArea += portal.Area * std::abs(c);
					}
				}
				power = Luminance(light.Radiance.x, light.Radiance.y, light.Radiance.z) * light.SolidAngle * sunArea;
				sunPower += power;
				break;
			}
			case gpu::LightType_Sky:
				power = SkyAverageLuminance * kPi * skyArea;
				skyPower += power;
				break;
			case gpu::LightType_Sphere:
			case gpu::LightType_Spot:
				power = light.Radius > 0.0f
					? Luminance(light.Radiance.x, light.Radiance.y, light.Radiance.z) * 4.0f * kPi * kPi * light.Radius
						* light.Radius
					: Luminance(light.Radiance.x, light.Radiance.y, light.Radiance.z) * 4.0f * kPi;
				break;
			case gpu::LightType_Rect:
			{
				const float u = std::sqrt(
					light.AxisU.x * light.AxisU.x + light.AxisU.y * light.AxisU.y + light.AxisU.z * light.AxisU.z);
				const float v = std::sqrt(
					light.AxisV.x * light.AxisV.x + light.AxisV.y * light.AxisV.y + light.AxisV.z * light.AxisV.z);
				const float sides = (light.Flags & gpu::LightFlag_TwoSided) ? 2.0f : 1.0f;
				power = Luminance(light.Radiance.x, light.Radiance.y, light.Radiance.z) * kPi * 4.0f * u * v * sides;
				break;
			}
			default: break;
		}
		if (light.Type != gpu::LightType_Sun && light.Type != gpu::LightType_Sky)
		{
			analyticPower += (std::max)(power, 0.0f);
		}
		weights.push_back((std::max)(power, 0.0f));
	}
	for (gpu::SLightData& light : LightTable)
	{
		light.SelectionPower = weights[&light - LightTable.data()];
	}
	for (const gpu::SEmissiveTriangle& tri : EmissiveTriangles)
	{
		weights.push_back(tri.Power);
		emissivePower += tri.Power;
	}

	uint64 hash = kHashSeed;
	hash = HashBytes(hash, LightTable.data(), LightTable.size() * sizeof(gpu::SLightData));
	hash = HashValue(hash, EmissiveTriangles.size());
	if (hash != LightHash)
	{
		LightHash = hash;
		const float total = (std::max)(sunPower + skyPower + analyticPower + emissivePower, 1e-30f);
		std::fprintf(
			stdout, "[lights] selection: sun %.3f sky %.3f analytic %.3f emissive %.3f (%zu triangles)%s\n",
			sunPower / total, skyPower / total, analyticPower / total, emissivePower / total, EmissiveTriangles.size(),
			portalArea > 0.0f ? " [portal-weighted distant lights]" : "");
		std::fflush(stdout);
		BuildAliasTable(weights, AliasTable);
		UploadTable(
			Context, AliasBuffer, AliasTable.data(), AliasTable.size() * sizeof(gpu::SAliasEntry),
			sizeof(gpu::SAliasEntry), "LightAliasTable");
	}
	UploadTable(
		Context, LightBuffer, LightTable.data(), LightTable.size() * sizeof(gpu::SLightData), sizeof(gpu::SLightData),
		"Lights");
}

nvrhi::rt::AccelStructBuildFlags CGpuScene::TlasBuildCallFlags (nvrhi::rt::AccelStructBuildFlags DescriptionFlags)
{
	return DescriptionFlags | nvrhi::rt::AccelStructBuildFlags::AllowEmptyInstances;
}

void CGpuScene::BuildTlas (CRenderContext& Context)
{
	FRT_GPU_SCOPE(Context.CommandList, "Scene_BuildTlas");

	// One instance per frame instance, in order, field by field as the native descs were (brief 4.6, R32): the 3x4
	// transform, instance ID 0, the mask, hit group contribution 0, no culling, and the model's BLAS (its record's, built by
	// the pool's queue this Update or before: ServeBlases; two models of one record name the same BLAS, M9b decision 15), or
	// none: a frame instance whose record waits in the queue or whose build failed is drawn in raster and has a null BLAS
	// here (M9b decision 17). nvrhi copies the 64 bytes into D3D12's desc, writes the BLAS's data-buffer address over the
	// pointer and keeps a reference to the BLAS (d3d12-raytracing.cpp:2709-2735; nvrhi.h:1783), and writes a null BLAS as
	// AccelerationStructure 0 (2744-2747), an inactive instance no ray hits, which keeps its index, so the TLAS instance index
	// stays the instance-buffer index the shaders read through InstanceIndex(); each BLAS was built or compacted into behind
	// its bracket's closing UAV barrier.
	static_assert(sizeof(DirectX::XMFLOAT3X4) == sizeof(nvrhi::rt::AffineTransform), "a 3x4 row-major transform");
	const uint32 count = static_cast<uint32>(FrameInstances.size());
	TlasInstances.clear();
	TlasInstances.reserve(count);
	for (const SSceneInstance& src : FrameInstances)
	{
		nvrhi::rt::InstanceDesc instance;
		memcpy(instance.transform, &src.ObjectToWorld, sizeof(instance.transform));
		instance.setInstanceID(0u)
			.setInstanceMask(src.bHelper ? gpu::InstanceMask_Helper : gpu::InstanceMask_Scene)
			.setInstanceContributionToHitGroupIndex(0u)
			// The path tracer decides facing itself; never let the hardware cull.
			.setFlags(nvrhi::rt::InstanceFlags::TriangleCullDisable)
			.setBLAS(Models[src.ModelHandle].Blas);
		TlasInstances.push_back(instance);
	}

	CurrentTlas = (CurrentTlas + 1u) % rhi::MaxFramesInFlight;
	nvrhi::rt::AccelStructHandle& tlas = Tlas[CurrentTlas];
	// A build of more instances than the TLAS holds would be refused by nvrhi's validation layer in Debug
	// (validation-commandlist.cpp:1824-1832) and, once its prebuild outgrew the data buffer, skipped with an error by the
	// backend (d3d12-raytracing.cpp:2669-2678): a stale TLAS either way. So the TLAS is replaced first by one of twice
	// the instances, again until they fit, with the same flags and name, and the old one is retired through the
	// fence-keyed queue (N8), after CGlobalBindings::ForgetTlas has sent the binding sets cached for it the same way
	// (brief 4.7, 2.7): the cache holds at most one entry per TLAS object. CurrentTlas advanced above, so this is never
	// the TLAS PrepareScene's dispatches bind.
	if (count > tlas->getDesc().topLevelMaxInstances)
	{
		size_t capacity = (std::max<size_t>)(tlas->getDesc().topLevelMaxInstances, 1u);
		while (capacity < count)
		{
			capacity *= 2u;
		}
		nvrhi::rt::AccelStructHandle grown = CreateAccelStruct(MakeTlasDesc(capacity));
		frt_assert(grown->getDesc().buildFlags == kTlasBuildFlags);
		Device->GetBindings().ForgetTlas(*Device, tlas.Get());
		Device->DeferRelease(tlas.Get());
		tlas = grown;
	}

	// The build's bracket (brief 2.6, 4.6), in this batch, each end a flush of its own: before the build, the TLAS from
	// its home, AccelStructRead, to AccelStructWrite (a UAV barrier). With automatic barriers off nvrhi requires no state
	// of the TLAS or its BLASes for the build and commits nothing; it puts the instances in the frame list's upload pool
	// and the scratch in its scratch pool, a region per build of a chunk no submission still uses
	// (d3d12-raytracing.cpp:2736-2770; d3d12-upload.cpp:135-159). The call passes the description's flags with
	// AllowEmptyInstances ORed in at the call only (TlasBuildCallFlags, M9b decision 17; GpuGeometryPoolGpuTest's TLAS case
	// builds with it under nvrhi's validation layer): nvrhi's validation layer refuses a null BLAS without it
	// (validation-commandlist.cpp:1901-1918), and every backend strips it before the driver sees the build
	// (d3d12-raytracing.cpp:2649; vulkan-raytracing.cpp:1013), so the description, its prebuild and its assert keep
	// kTlasBuildFlags.
	rhi::CBarrierBatch barriers;
	barriers.Transition(tlas.Get(), nvrhi::ResourceStates::AccelStructWrite);
	barriers.Flush(Context.CommandList);
	Context.CommandList->buildTopLevelAccelStruct(
		tlas, TlasInstances.data(), TlasInstances.size(), TlasBuildCallFlags(tlas->getDesc().buildFlags));
	// After it, the TLAS home (a UAV barrier), before anything reads it: the views' t0, the radiance cache's ray queries
	// and DispatchRays come later in the frame.
	barriers.Transition(tlas.Get(), nvrhi::ResourceStates::AccelStructRead);
	barriers.Flush(Context.CommandList);
}

void CGpuScene::BakeSky (CRenderContext& Context)
{
	FRT_GPU_SCOPE(Context.CommandList, "Scene_BakeSky");
	const SSkyConstants& sky = FrameSky.Constants;

	// CPU estimate of the mean sky luminance for the light selection weight (upper + lower
	// hemisphere average over solid angle, weighting rows by their extent in cos(theta)).
	{
		double sum = 0.0;
		const int rows = 64;
		for (int r = 0; r < rows; ++r)
		{
			const float y = -1.0f + (2.0f * r + 1.0f) / rows;   // uniform in cos = uniform in solid angle
			const DirectX::XMFLOAT3 c = EvalProceduralSkyCpu(sky, y);
			sum += Luminance(c.x, c.y, c.z);
		}
		SkyAverageLuminance = FrameSky.bSkyEnabled ? static_cast<float>(sum / rows) : 0.0f;
	}

	gpu::SSkyBakeConstants constants = {};
	constants.Zenith = { sky.SkyZenithColor.R, sky.SkyZenithColor.G, sky.SkyZenithColor.B, 0.0f };
	constants.Horizon = { sky.SkyHorizonColor.R, sky.SkyHorizonColor.G, sky.SkyHorizonColor.B, 0.0f };
	constants.Ground = { sky.GroundColor.R, sky.GroundColor.G, sky.GroundColor.B, 0.0f };
	constants.Intensity = sky.SkyIntensity;
	constants.HorizonSoftness = sky.HorizonSoftness;
	constants.Size = SkyEnvironmentSize;
	constants.OutEnvironment = SkyEnvironment.Uav;
	constants.OutLuminance = SkyPyramid.MipUavs[0];
	constants.InLuminance = FRT_INVALID_INDEX;
	constants.LuminanceFloor = (std::max)(SkyAverageLuminance * 1e-3f, 1e-6f);

	Context.Barriers.Transition(SkyEnvironment, nvrhi::ResourceStates::UnorderedAccess);
	Context.Barriers.Transition(SkyPyramid, nvrhi::ResourceStates::UnorderedAccess);
	Context.PushPassConstants(constants);
	Context.Dispatch2D(SkyBakePipeline, SkyEnvironmentSize, SkyEnvironmentSize);

	uint32 size = SkyEnvironmentSize;
	for (uint32 mip = 1; mip < SkyPyramid.MipLevels; ++mip)
	{
		size = (std::max)(1u, size / 2u);
		gpu::SSkyBakeConstants down = constants;
		down.Size = size;
		down.InLuminance = SkyPyramid.MipUavs[mip - 1];
		down.OutLuminance = SkyPyramid.MipUavs[mip];
		Context.Barriers.Uav(SkyPyramid);
		Context.PushPassConstants(down);
		Context.Dispatch2D(SkyPyramidPipeline, size, size);
	}
	Context.Barriers.Uav(SkyPyramid);
	Context.Barriers.Transition(SkyEnvironment, nvrhi::ResourceStates::ShaderResource);
	Context.Barriers.Transition(SkyPyramid, nvrhi::ResourceStates::ShaderResource);

	// Image-based lighting for the raster preview (which cannot trace the sky): radiance
	// pre-integrated over GGX lobes per roughness (split-sum) and cosine-convolved irradiance.
	Context.Barriers.Transition(SkyPrefiltered, nvrhi::ResourceStates::UnorderedAccess);
	Context.Barriers.Transition(SkyIrradiance, nvrhi::ResourceStates::UnorderedAccess);
	{
		const uint32 filter[4] = { SkyEnvironment.Srv, SkyPrefiltered.Uav, SkyPrefilterSize, SkyPrefilterSlices };
		Context.SetRootConstants(filter, 4u);
		Context.Dispatch(
			SkyPrefilterPipeline, rhi::DivideRoundUp(SkyPrefilterSize, 8u), rhi::DivideRoundUp(SkyPrefilterSize, 8u),
			SkyPrefilterSlices);
	}
	{
		const uint32 filter[4] = { SkyEnvironment.Srv, SkyIrradiance.Uav, SkyIrradianceSize, 1u };
		Context.SetRootConstants(filter, 4u);
		Context.Dispatch2D(SkyIrradiancePipeline, SkyIrradianceSize, SkyIrradianceSize);
	}
	Context.Barriers.Transition(SkyPrefiltered, nvrhi::ResourceStates::ShaderResource);
	Context.Barriers.Transition(SkyIrradiance, nvrhi::ResourceStates::ShaderResource);
	Context.FlushBarriers();
}

void CGpuScene::BakeEnergyLut (CRenderContext& Context)
{
	if (!Pipelines->IsReady(EnergyLutPipeline))
	{
		return;
	}
	FRT_GPU_SCOPE(Context.CommandList, "Scene_BakeEnergyLut");
	const uint32 constants[4] = { EnergyLut.Uav, 32u, 0u, 0u };
	Context.Barriers.Transition(EnergyLut, nvrhi::ResourceStates::UnorderedAccess);
	Context.FlushBarriers();
	Context.SetRootConstants(constants, 4u);
	Context.Dispatch2D(EnergyLutPipeline, 32u, 32u);
	Context.Barriers.Transition(EnergyLut, nvrhi::ResourceStates::ShaderResource);
	Context.FlushBarriers();
	bEnergyLutBaked = true;
}

void CGpuScene::UpdateRasterLighting ()
{
	// Per instance and section: world area (object area scaled by |det|^(2/3), exact for rotation
	// and uniform scale), mean reflectance from the material factors and the textures' average
	// texels, emitted power. Textures that are still streaming count as white until resident.
	RasterEmitters.clear();
	struct SSurface
	{
		float Area = 0.0f;   // world area x opacity coverage
		float Reflectance[3] = {};
		DirectX::XMFLOAT3 BoundsMin = {};
		DirectX::XMFLOAT3 BoundsMax = {};
	};
	std::vector<SSurface> surfaces;
	double surfaceArea = 0.0;
	double flux[3] = {};
	double surfaceCentroid[3] = {};
	for (size_t i = 0; i < FrameInstances.size(); ++i)
	{
		const SSceneInstance& instance = FrameInstances[i];
		const auto modelIt = Models.find(instance.ModelHandle);
		if (instance.bHelper || modelIt == Models.end() || modelIt->second.Published == nullptr)
		{
			continue;
		}
		const SModelEntry& entry = modelIt->second;
		const SRenderModel& model = *instance.Model;
		// The published version's sections (decision 33): their area, centroid and bounds, as EnsureModel computed them.
		const assets::TAssetSpan<SMeshSection>& meshSections = entry.Published->Sections;
		const DirectX::XMFLOAT3X4& xf = instance.ObjectToWorld;
		const float det = xf.m[0][0] * (xf.m[1][1] * xf.m[2][2] - xf.m[1][2] * xf.m[2][1])
			- xf.m[0][1] * (xf.m[1][0] * xf.m[2][2] - xf.m[1][2] * xf.m[2][0])
			+ xf.m[0][2] * (xf.m[1][0] * xf.m[2][1] - xf.m[1][1] * xf.m[2][0]);
		const float areaScale = std::pow(std::abs(det), 2.0f / 3.0f);

		double emitterArea = 0.0;
		double emitterFlux[3] = {};
		double emitterCentroid[3] = {};
		const uint32 sections = (std::min)(entry.SectionCount, static_cast<uint32>(meshSections.size()));
		for (uint32 s = 0; s < sections; ++s)
		{
			if (entry.GeometryBase + s >= GeometryTable.size())
			{
				break;
			}
			const gpu::SGeometryData& g = GeometryTable[entry.GeometryBase + s];
			const gpu::SMaterialData& m =
				MaterialTable[(std::min)(g.MaterialIndex, static_cast<uint32>(MaterialTable.size() - 1u))];
			const uint32 mi = meshSections[s].MaterialIndex;
			const assets::HAsset material =
				mi < model.Materials.size() ? model.Materials[mi].Handle : assets::HAsset {};
			const DirectX::XMFLOAT4 baseAvg = GetTextureAverage(material, 0u);
			const DirectX::XMFLOAT4 mrAvg = GetTextureAverage(material, 2u);
			const DirectX::XMFLOAT4 emissiveAvg = GetTextureAverage(material, 3u);
			const float area = meshSections[s].Area * areaScale;
			// Masked and blended surfaces only intercept the light their opacity covers.
			const bool bCutout = (m.Flags & (gpu::MaterialFlag_AlphaMask | gpu::MaterialFlag_AlphaBlend)) != 0u;
			const float coverage = bCutout ? std::clamp(m.BaseColorFactor.w * baseAvg.w, 0.0f, 1.0f) : 1.0f;
			const float metallic = std::clamp(m.Metallic * mrAvg.z, 0.0f, 1.0f);
			// Hemispherical reflectance of the glTF model: Fresnel-averaged dielectric coat over
			// the diffuse base, mixed with the metal (whose reflectance is its base colour).
			const float f0 = 0.04f * m.SpecularFactor;
			const float coat = f0 + (1.0f - f0) / 21.0f;
			const float base[3] = {
				m.BaseColorFactor.x * baseAvg.x, m.BaseColorFactor.y * baseAvg.y, m.BaseColorFactor.z * baseAvg.z
			};
			SSurface surface;
			surface.Area = area * coverage;
			for (uint32 c = 0; c < 3u; ++c)
			{
				const float b = std::clamp(base[c], 0.0f, 1.0f);
				surface.Reflectance[c] = (1.0f - metallic) * (b * (1.0f - coat) + coat) + metallic * b;
			}
			{
				const DirectX::XMFLOAT3& oc = meshSections[s].Centroid;
				const DirectX::XMFLOAT3 wc = TransformPoint(xf, oc.x, oc.y, oc.z);
				surfaceArea += surface.Area;
				surfaceCentroid[0] += surface.Area * wc.x;
				surfaceCentroid[1] += surface.Area * wc.y;
				surfaceCentroid[2] += surface.Area * wc.z;
				const DirectX::XMFLOAT3 lo = meshSections[s].BoundsMin;
				const DirectX::XMFLOAT3 hi = meshSections[s].BoundsMax;
				surface.BoundsMin = { 1e30f, 1e30f, 1e30f };
				surface.BoundsMax = { -1e30f, -1e30f, -1e30f };
				for (uint32 corner = 0; corner < 8u; ++corner)
				{
					const DirectX::XMFLOAT3 w = TransformPoint(
						xf, (corner & 1u) ? hi.x : lo.x, (corner & 2u) ? hi.y : lo.y, (corner & 4u) ? hi.z : lo.z);
					surface.BoundsMin = {
						(std::min)(surface.BoundsMin.x, w.x), (std::min)(surface.BoundsMin.y, w.y),
						(std::min)(surface.BoundsMin.z, w.z)
					};
					surface.BoundsMax = {
						(std::max)(surface.BoundsMax.x, w.x), (std::max)(surface.BoundsMax.y, w.y),
						(std::max)(surface.BoundsMax.z, w.z)
					};
				}
			}
			surfaces.push_back(surface);
			if ((g.Flags & gpu::GeometryFlag_Emissive) != 0u)
			{
				// Same convention as the path tracer's emissive triangles: pi * L per unit area.
				const float emitted[3] = {
					m.EmissiveFactor.x * emissiveAvg.x, m.EmissiveFactor.y * emissiveAvg.y,
					m.EmissiveFactor.z * emissiveAvg.z
				};
				const DirectX::XMFLOAT3& oc = meshSections[s].Centroid;
				const DirectX::XMFLOAT3 wc = TransformPoint(xf, oc.x, oc.y, oc.z);
				emitterArea += area;
				emitterCentroid[0] += area * wc.x;
				emitterCentroid[1] += area * wc.y;
				emitterCentroid[2] += area * wc.z;
				for (uint32 c = 0; c < 3u; ++c)
				{
					emitterFlux[c] += kPi * emitted[c] * area;
				}
			}
		}
		if (emitterArea > 0.0)
		{
			SRasterEmitter emitter;
			emitter.Position = {
				static_cast<float>(emitterCentroid[0] / emitterArea),
				static_cast<float>(emitterCentroid[1] / emitterArea),
				static_cast<float>(emitterCentroid[2] / emitterArea)
			};
			// A sphere of the same area and power: radius from 4 pi r^2 = A, radiance = flux / (pi A).
			emitter.Radius = static_cast<float>(std::sqrt(emitterArea / (4.0 * kPi)));
			emitter.Radiance = {
				static_cast<float>(emitterFlux[0] / (kPi * emitterArea)),
				static_cast<float>(emitterFlux[1] / (kPi * emitterArea)),
				static_cast<float>(emitterFlux[2] / (kPi * emitterArea))
			};
			emitter.Power = Luminance(
				static_cast<float>(emitterFlux[0]), static_cast<float>(emitterFlux[1]),
				static_cast<float>(emitterFlux[2]));
			emitter.InstanceIndex = static_cast<uint32>(i);
			if (emitter.Power > 0.0f)
			{
				RasterEmitters.push_back(emitter);
			}
		}
	}
	std::stable_sort(
		RasterEmitters.begin(), RasterEmitters.end(),
		[] (const SRasterEmitter& A, const SRasterEmitter& B) { return A.Power > B.Power; });

	// Only a scene that declares portals says it is closed: then the sun and the sky enter
	// through those openings alone, and the openings absorb whatever reaches them from inside.
	RasterAmbient = {};
	RasterAmbient.bEnclosed = !FramePortals.empty();
	if (!RasterAmbient.bEnclosed)
	{
		return;
	}
	const SSkyConstants& sky = FrameSky.Constants;
	const double surfaceWeight = surfaceArea > 0.0 ? 1.0 / surfaceArea : 0.0;
	// Surfaces and emitters entirely on the outer side of an opening are not in the enclosure
	// (the shading pass makes the same split per pixel): a roof does not absorb interior light.
	auto isOutside = [&] (const DirectX::XMFLOAT3& Lo, const DirectX::XMFLOAT3& Hi)
	{
		for (const gpu::SPortalData& portal : RasterAmbient.Portals)
		{
			bool bAllOutside = true;
			for (uint32 corner = 0; corner < 8u && bAllOutside; ++corner)
			{
				const float x = (corner & 1u) ? Hi.x : Lo.x, y = (corner & 2u) ? Hi.y : Lo.y,
					z = (corner & 4u) ? Hi.z : Lo.z;
				bAllOutside = (x - portal.Center.x) * portal.Normal.x + (y - portal.Center.y) * portal.Normal.y
						+ (z - portal.Center.z) * portal.Normal.z
					< 0.0f;
			}
			if (bAllOutside)
			{
				return true;
			}
		}
		return false;
	};
	const float inside[3] = {
		static_cast<float>(surfaceCentroid[0] * surfaceWeight),
		static_cast<float>(surfaceCentroid[1] * surfaceWeight),
		static_cast<float>(surfaceCentroid[2] * surfaceWeight)
	};
	for (gpu::SPortalData portal : FramePortals)
	{
		const float side = (inside[0] - portal.Center.x) * portal.Normal.x
			+ (inside[1] - portal.Center.y) * portal.Normal.y
			+ (inside[2] - portal.Center.z) * portal.Normal.z;
		if (side < 0.0f)
		{
			portal.Normal = { -portal.Normal.x, -portal.Normal.y, -portal.Normal.z };
		}
		RasterAmbient.Portals.push_back(portal);
	}
	surfaceArea = 0.0;
	double reflectedArea[3] = {};
	for (const SSurface& surface : surfaces)
	{
		if (isOutside(surface.BoundsMin, surface.BoundsMax))
		{
			continue;
		}
		surfaceArea += surface.Area;
		for (uint32 c = 0; c < 3u; ++c)
		{
			reflectedArea[c] += surface.Area * surface.Reflectance[c];
		}
	}
	for (const SRasterEmitter& emitter : RasterEmitters)
	{
		if (!isOutside(emitter.Position, emitter.Position))
		{
			// Flux of the stand-in sphere: pi * L * 4 pi r^2 (the emitting area).
			const float sphereArea = 4.0f * kPi * emitter.Radius * emitter.Radius;
			flux[0] += kPi * emitter.Radiance.x * sphereArea;
			flux[1] += kPi * emitter.Radiance.y * sphereArea;
			flux[2] += kPi * emitter.Radiance.z * sphereArea;
		}
	}
	for (const gpu::SPortalData& portal : RasterAmbient.Portals)
	{
		surfaceArea += portal.Area;
		if (SunLightIndex != FRT_INVALID_INDEX)
		{
			const gpu::SLightData& sun = LightTable[SunLightIndex];
			// The sun must be on the outer side (portal normals face the interior).
			const float c =
				-(portal.Normal.x * sun.AxisU.x + portal.Normal.y * sun.AxisU.y + portal.Normal.z * sun.AxisU.z);
			if (c > 0.0f)
			{
				flux[0] += sun.Radiance.x * sun.SolidAngle * portal.Area * c;
				flux[1] += sun.Radiance.y * sun.SolidAngle * portal.Area * c;
				flux[2] += sun.Radiance.z * sun.SolidAngle * portal.Area * c;
			}
		}
		if (SkyLightIndex != FRT_INVALID_INDEX)
		{
			// Sky irradiance on the opening from outside: cosine-weighted integral over the
			// sphere (rows uniform in y = uniform in solid angle), facing away from the interior.
			const int rows = 32, columns = 32;
			const double cell = 4.0 * kPi / (rows * columns);
			double e[3] = {};
			for (int r = 0; r < rows; ++r)
			{
				const float y = -1.0f + (2.0f * r + 1.0f) / rows;
				const float ring = std::sqrt((std::max)(0.0f, 1.0f - y * y));
				const DirectX::XMFLOAT3 radiance = EvalProceduralSkyCpu(sky, y);
				for (int k = 0; k < columns; ++k)
				{
					const float phi = 2.0f * kPi * (k + 0.5f) / columns;
					const float cosine = -(portal.Normal.x * ring * std::cos(phi) + portal.Normal.y * y
						+ portal.Normal.z * ring * std::sin(phi));
					if (cosine > 0.0f)
					{
						e[0] += radiance.x * cosine * cell;
						e[1] += radiance.y * cosine * cell;
						e[2] += radiance.z * cosine * cell;
					}
				}
			}
			for (uint32 c = 0; c < 3u; ++c)
			{
				flux[c] += e[c] * portal.Area;
			}
		}
	}
	RasterAmbient.Area = static_cast<float>(surfaceArea);
	for (uint32 c = 0; c < 3u; ++c)
	{
		const double albedo = surfaceArea > 0.0 ? (std::min)(reflectedArea[c] / surfaceArea, 0.98) : 0.0;
		const double radiance = surfaceArea > 0.0 ? flux[c] * albedo / (1.0 - albedo) / (kPi * surfaceArea) : 0.0;
		(&RasterAmbient.Albedo.x)[c] = static_cast<float>(albedo);
		(&RasterAmbient.Flux.x)[c] = static_cast<float>(flux[c]);
		(&RasterAmbient.Radiance.x)[c] = static_cast<float>(radiance);
	}
	const float luminance = Luminance(RasterAmbient.Radiance.x, RasterAmbient.Radiance.y, RasterAmbient.Radiance.z);
	if (std::abs(luminance - LoggedAmbientLuminance) > 0.01f * (std::max)(luminance, 1e-12f))
	{
		LoggedAmbientLuminance = luminance;
		std::printf(
			"[raster] enclosure: area %.1f m2, albedo %.3f %.3f %.3f, flux %.2f %.2f %.2f W, ambient radiance %.3g %.3g %.3g, %zu emitter(s)\n",
			RasterAmbient.Area, RasterAmbient.Albedo.x, RasterAmbient.Albedo.y, RasterAmbient.Albedo.z,
			RasterAmbient.Flux.x, RasterAmbient.Flux.y, RasterAmbient.Flux.z, RasterAmbient.Radiance.x,
			RasterAmbient.Radiance.y, RasterAmbient.Radiance.z, RasterEmitters.size());
		for (const gpu::SPortalData& portal : RasterAmbient.Portals)
		{
			std::printf(
				"[raster] portal at %.2f %.2f %.2f, interior normal %.2f %.2f %.2f, %.2f m2\n", portal.Center.x,
				portal.Center.y, portal.Center.z, portal.Normal.x, portal.Normal.y, portal.Normal.z, portal.Area);
		}
	}
}

void CGpuScene::FillFrameConstants (gpu::SFrameConstants& Frame) const
{
	Frame.InstanceBuffer = InstanceBuffer.Srv;
	Frame.GeometryBuffer = GeometryBuffer.Srv;
	Frame.MaterialBuffer = MaterialBuffer.Srv;
	Frame.LightBuffer = LightBuffer.Srv;
	Frame.LightCount = static_cast<uint32>(LightTable.size());
	Frame.EmissiveTriangleBuffer = EmissiveBuffer.Srv;
	Frame.EmissiveTriangleCount = static_cast<uint32>(EmissiveTriangles.size());
	Frame.LightAliasTable = AliasBuffer.Srv;
	Frame.TotalLightCount = Frame.LightCount + Frame.EmissiveTriangleCount;
	Frame.SkyEnvironmentMap = SkyEnvironment.Srv;
	Frame.SkyLuminancePyramid = SkyPyramid.Srv;
	Frame.SkyEnvironmentSize = SkyEnvironmentSize;
	Frame.SkyPyramidMips = SkyPyramid.MipLevels;
	Frame.PortalBuffer = PortalBuffer.Srv;
	Frame.PortalCount = static_cast<uint32>(FramePortals.size());
	Frame.EnergyCompensationLut = bEnergyLutBaked ? EnergyLut.Srv : FRT_INVALID_INDEX;
	Frame.SunLightIndex = SunLightIndex;
	Frame.SkyLightIndex = SkyLightIndex;
	Frame.SceneRadius = SceneRadius;

	const SSkyConstants& sky = FrameSky.Constants;
	Frame.SkyZenithColor = { sky.SkyZenithColor.R, sky.SkyZenithColor.G, sky.SkyZenithColor.B, 1.0f };
	Frame.SkyHorizonColor = { sky.SkyHorizonColor.R, sky.SkyHorizonColor.G, sky.SkyHorizonColor.B, 1.0f };
	Frame.GroundColor = { sky.GroundColor.R, sky.GroundColor.G, sky.GroundColor.B, 1.0f };
	Frame.SkyIntensity = sky.SkyIntensity;
	Frame.HorizonSoftness = sky.HorizonSoftness;
	if (SunLightIndex != FRT_INVALID_INDEX)
	{
		const gpu::SLightData& sun = LightTable[SunLightIndex];
		Frame.SunDirection = sun.AxisU;
		Frame.SunCosAngularRadius = sun.Radius;
		Frame.SunRadiance = sun.Radiance;
		Frame.Flags |= gpu::FrameFlag_SunEnabled;
	}
	if (SkyLightIndex != FRT_INVALID_INDEX)
	{
		Frame.Flags |= gpu::FrameFlag_SkyEnabled;
	}
}

nvrhi::rt::IAccelStruct* CGpuScene::GetTlas () const
{
	return Tlas[CurrentTlas].Get();
}
}
