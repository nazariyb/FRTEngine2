#include "Graphics/Render/RHI/Pipelines.h"

#include <algorithm>
#include <cstdio>

#include "Assets/FileWatcherService.h"
#include "Log/Log.h"
#include "Platform/FileSystem.h"
#include "Graphics/Render/RHI/Device.h"


namespace frt::graphics::rhi
{
namespace
{
D3D12_STATIC_SAMPLER_DESC MakeSampler (
	uint32 Register,
	D3D12_FILTER Filter,
	D3D12_TEXTURE_ADDRESS_MODE Address,
	uint32 Anisotropy = 1u)
{
	D3D12_STATIC_SAMPLER_DESC desc = {};
	desc.Filter = Filter;
	desc.AddressU = Address;
	desc.AddressV = Address;
	desc.AddressW = Address;
	desc.MipLODBias = 0.0f;
	desc.MaxAnisotropy = Anisotropy;
	desc.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	desc.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
	desc.MinLOD = 0.0f;
	desc.MaxLOD = D3D12_FLOAT32_MAX;
	desc.ShaderRegister = Register;
	desc.RegisterSpace = 0u;
	desc.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	return desc;
}

// The engine's global graphics root signature (Pipelines.h), with the input assembler for the raster programs' vertex
// buffers (interim until W8, brief 4.13).
ComPtr<ID3D12RootSignature> CreateGlobalRootSignature (ID3D12Device* Device)
{
	D3D12_ROOT_PARAMETER1 params[RootParam_Count] = {};

	params[RootParam_Constants].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	params[RootParam_Constants].Constants.ShaderRegister = 0u;
	params[RootParam_Constants].Constants.RegisterSpace = 0u;
	params[RootParam_Constants].Constants.Num32BitValues = RootConstantCount;
	params[RootParam_Constants].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

	params[RootParam_FrameConstants].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[RootParam_FrameConstants].Descriptor.ShaderRegister = 1u;
	params[RootParam_FrameConstants].Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE;
	params[RootParam_FrameConstants].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

	params[RootParam_PassConstants].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[RootParam_PassConstants].Descriptor.ShaderRegister = 2u;
	params[RootParam_PassConstants].Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE;
	params[RootParam_PassConstants].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

	params[RootParam_SceneTlas].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	params[RootParam_SceneTlas].Descriptor.ShaderRegister = 0u;
	params[RootParam_SceneTlas].Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE;
	params[RootParam_SceneTlas].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

	const D3D12_STATIC_SAMPLER_DESC samplers[] = {
		MakeSampler(0, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_WRAP),
		MakeSampler(1, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP),
		MakeSampler(2, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP),
		MakeSampler(3, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_WRAP),
		MakeSampler(4, D3D12_FILTER_ANISOTROPIC, D3D12_TEXTURE_ADDRESS_MODE_WRAP, 16u),
		MakeSampler(5, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_BORDER),
	};

	D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc = {};
	desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
	desc.Desc_1_1.NumParameters = RootParam_Count;
	desc.Desc_1_1.pParameters = params;
	desc.Desc_1_1.NumStaticSamplers = static_cast<UINT>(std::size(samplers));
	desc.Desc_1_1.pStaticSamplers = samplers;
	desc.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
		D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

	ComPtr<ID3DBlob> blob;
	ComPtr<ID3DBlob> error;
	const HRESULT hr = D3D12SerializeVersionedRootSignature(&desc, &blob, &error);
	if (FAILED(hr))
	{
		if (error)
		{
			// Bytes, not a C string: the blob may or may not end in a NUL.
			FString text(FStringView(static_cast<const char*>(error->GetBufferPointer()), error->GetBufferSize()));
			text.TrimToNullTerminator();
			std::fprintf(stderr, "[rhi] root signature: %s\n", text.CStr());
		}
		THROW_IF_FAILED(hr);
	}

	ComPtr<ID3D12RootSignature> rootSignature;
	THROW_IF_FAILED(Device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rootSignature)));
	SetDebugName(rootSignature.Get(), "GlobalRootSignature(Graphics)");
	return rootSignature;
}

// A ray-tracing program's entries in its DXIL library and the names its pipeline exports them under (brief 4.8):
// ray generation and miss under their own names, closest hit and any hit in the hit group, which nvrhi exports renamed
// itself. MakeRayTracingPipelineDesc and the shader table name them from here, so the two always agree.
constexpr const char* kRayGenShader = "RayGen";
constexpr const char* kMissShader = "Miss";
constexpr const char* kClosestHitShader = "ClosestHit";
constexpr const char* kAnyHitShader = "AnyHit";
constexpr const char* kHitGroup = "HitGroup";
}


nvrhi::rt::PipelineDesc MakeRayTracingPipelineDesc (const SRayTracingPipelineDesc& Desc, nvrhi::IShaderLibrary& Library,
	const nvrhi::BindingLayoutVector& Layouts)
{
	// No local root signature anywhere: nothing has local arguments, so every shader-table record is an identifier.
	nvrhi::rt::PipelineDesc desc;
	desc.addShader(nvrhi::rt::PipelineShaderDesc().setExportName(kRayGenShader)
		.setShader(Library.getShader(kRayGenShader, nvrhi::ShaderType::RayGeneration)).setBindingLayout(nullptr));
	desc.addShader(nvrhi::rt::PipelineShaderDesc().setExportName(kMissShader)
		.setShader(Library.getShader(kMissShader, nvrhi::ShaderType::Miss)).setBindingLayout(nullptr));
	desc.addHitGroup(nvrhi::rt::PipelineHitGroupDesc().setExportName(kHitGroup)
		.setClosestHitShader(Library.getShader(kClosestHitShader, nvrhi::ShaderType::ClosestHit))
		.setAnyHitShader(Library.getShader(kAnyHitShader, nvrhi::ShaderType::AnyHit))
		.setIntersectionShader(nullptr).setBindingLayout(nullptr).setIsProceduralPrimitive(false));
	desc.globalBindingLayouts = Layouts;
	desc.setMaxPayloadSize(Desc.MaxPayloadBytes).setMaxAttributeSize(Desc.MaxAttributeBytes)
		.setMaxRecursionDepth(Desc.MaxRecursionDepth)
		.setHlslExtensionsUAV(-1).setAllowOpacityMicromaps(false).setAllowClusters(false);
	return desc;
}


void CPipelineLibrary::Init (CDevice& InDevice, CLiveNvrhiObjects& InLiveObjects, CShaderCache& InShaders,
	assets::CFileWatcherService* Watcher)
{
	Device = &InDevice;
	LiveObjects = &InLiveObjects;
	Shaders = &InShaders;
	GraphicsRootSignature = CreateGlobalRootSignature(Device->GetNativeDevice());
	FileWatcher = Watcher;
	// One subscription for the whole shader root, where every source and include lives: a file read
	// from elsewhere gets one for its directory as a build finds it (Watch).
	WatchDirectory(Shaders->GetCompiler().GetShaderRoot());
}

CPipelineLibrary::~CPipelineLibrary ()
{
	Unwatch();
}

void CPipelineLibrary::Unwatch ()
{
	if (FileWatcher)
	{
		for (const auto& [directory, handle] : WatchedDirectories)
		{
			FileWatcher->Unsubscribe(handle);
		}
	}
	WatchedDirectories.clear();
	FileWatcher = nullptr;
	bAnyChanged = false;
}

void CPipelineLibrary::Shutdown ()
{
	Unwatch();
	// Through the fence-keyed queue, as every nvrhi object the engine drops (N8); CDevice::Shutdown retires it.
	for (SProgram& program : Programs)
	{
		if (program.ComputePipeline)
		{
			Device->DeferRelease(program.ComputePipeline.Get());
			program.ComputePipeline = nullptr;
		}
		// A shader table holds its pipeline, so either order releases both.
		if (program.ShaderTable)
		{
			Device->DeferRelease(program.ShaderTable.Get());
			program.ShaderTable = nullptr;
		}
		if (program.RayTracingPipeline)
		{
			Device->DeferRelease(program.RayTracingPipeline.Get());
			program.RayTracingPipeline = nullptr;
		}
	}
	Programs.clear();
	for (TStringMap<uint32>& byName : ProgramIndex)
	{
		byName.clear();
	}
	GraphicsRootSignature.Reset();
}

namespace
{
[[maybe_unused]] bool SameShader (const SShaderCompileDesc& A, const SShaderCompileDesc& B)
{
	if (A.SourcePath != B.SourcePath || A.EntryPoint != B.EntryPoint || A.Profile != B.Profile ||
		A.ExtraArguments != B.ExtraArguments || A.Defines.size() != B.Defines.size())
	{
		return false;
	}
	for (size_t i = 0; i < A.Defines.size(); ++i)
	{
		if (A.Defines[i].Name != B.Defines[i].Name || A.Defines[i].Value != B.Defines[i].Value)
		{
			return false;
		}
	}
	return true;
}

[[maybe_unused]] bool SameGraphics (const SGraphicsPipelineDesc& A, const SGraphicsPipelineDesc& B)
{
	if (!SameShader(A.VertexShader, B.VertexShader) || !SameShader(A.PixelShader, B.PixelShader) ||
		A.RenderTargetCount != B.RenderTargetCount || A.DepthFormat != B.DepthFormat ||
		A.bDepthTest != B.bDepthTest || A.bDepthWrite != B.bDepthWrite || A.DepthFunc != B.DepthFunc ||
		A.CullMode != B.CullMode || A.bAlphaBlend != B.bAlphaBlend || A.Topology != B.Topology ||
		A.InputLayout.size() != B.InputLayout.size())
	{
		return false;
	}
	for (uint32 i = 0; i < A.RenderTargetCount && i < 8u; ++i)
	{
		if (A.RenderTargetFormats[i] != B.RenderTargetFormats[i])
		{
			return false;
		}
	}
	for (size_t i = 0; i < A.InputLayout.size(); ++i)
	{
		const D3D12_INPUT_ELEMENT_DESC& a = A.InputLayout[i];
		const D3D12_INPUT_ELEMENT_DESC& b = B.InputLayout[i];
		if (FStringView(a.SemanticName) != FStringView(b.SemanticName) || a.SemanticIndex != b.SemanticIndex ||
			a.Format != b.Format || a.InputSlot != b.InputSlot || a.AlignedByteOffset != b.AlignedByteOffset ||
			a.InputSlotClass != b.InputSlotClass || a.InstanceDataStepRate != b.InstanceDataStepRate)
		{
			return false;
		}
	}
	return true;
}

[[maybe_unused]] bool SameRayTracing (const SRayTracingPipelineDesc& A, const SRayTracingPipelineDesc& B)
{
	return SameShader(A.Library, B.Library) && A.MaxPayloadBytes == B.MaxPayloadBytes &&
		A.MaxAttributeBytes == B.MaxAttributeBytes && A.MaxRecursionDepth == B.MaxRecursionDepth;
}
}

uint32 CPipelineLibrary::FindOrAdd (EKind Kind, FStringView Name, SProgram&& Program)
{
	TStringMap<uint32>& byName = ProgramIndex[static_cast<size_t>(Kind)];
	if (const auto it = byName.find(Name); it != byName.end())
	{
		// Same name, different program: two passes picked one name for different shaders.
		[[maybe_unused]] const SProgram& existing = Programs[it->second];
		frt_assert(Kind == EKind::Graphics ? SameGraphics(existing.Graphics, Program.Graphics)
			: Kind == EKind::RayTracing ? SameRayTracing(existing.RayTracing, Program.RayTracing)
			: SameShader(existing.Shader, Program.Shader));
		return it->second;
	}

	Program.Name = Name;
	Program.Kind = Kind;
	Build(Program);
	Programs.push_back(std::move(Program));
	const uint32 index = static_cast<uint32>(Programs.size() - 1u);
	byName.try_emplace(FString(Name), index);
	return index;
}

HPipeline CPipelineLibrary::CreateCompute (FStringView Name, const SShaderCompileDesc& Shader)
{
	SProgram program;
	program.Shader = Shader;
	return static_cast<HPipeline>(FindOrAdd(EKind::Compute, Name, std::move(program)));
}

HPipeline CPipelineLibrary::CreateGraphics (FStringView Name, const SGraphicsPipelineDesc& Desc)
{
	SProgram program;
	program.Graphics = Desc;
	return static_cast<HPipeline>(FindOrAdd(EKind::Graphics, Name, std::move(program)));
}

HPipeline CPipelineLibrary::CreateRayTracing (FStringView Name, const SRayTracingPipelineDesc& Desc)
{
	SProgram program;
	program.RayTracing = Desc;
	return static_cast<HPipeline>(FindOrAdd(EKind::RayTracing, Name, std::move(program)));
}

bool CPipelineLibrary::IsReady (HPipeline Handle) const
{
	if (Handle >= Programs.size())
	{
		return false;
	}
	const SProgram& program = Programs[Handle];
	switch (program.Kind)
	{
	case EKind::Compute:
		return program.ComputePipeline != nullptr;
	case EKind::Graphics:
		return program.Pso != nullptr;
	case EKind::RayTracing:
		return program.ShaderTable != nullptr;
	}
	return false;
}

nvrhi::IComputePipeline* CPipelineLibrary::GetCompute (HPipeline Handle) const
{
	if (Handle >= Programs.size())
	{
		return nullptr;
	}
	frt_assert(Programs[Handle].Kind == EKind::Compute);
	return Programs[Handle].ComputePipeline.Get();
}

ID3D12PipelineState* CPipelineLibrary::Get (HPipeline Handle) const
{
	if (Handle >= Programs.size())
	{
		return nullptr;
	}
	// Graphics handles only (brief 4.7): a compute program has no native PSO since W6, so a compute readiness test
	// still made through Get() would skip its pass silently. IsReady is the test for every kind.
	frt_assert(Programs[Handle].Kind == EKind::Graphics);
	return Programs[Handle].Pso.Get();
}

nvrhi::rt::IShaderTable* CPipelineLibrary::GetShaderTable (HPipeline Handle)
{
	if (Handle >= Programs.size())
	{
		return nullptr;
	}
	SProgram& program = Programs[Handle];
	frt_assert(program.Kind == EKind::RayTracing);
	if (program.Version != program.BuiltVersion && program.Library.bSuccess)
	{
		// Recorded before the build, so a library whose pipeline fails is tried again only at its next version and
		// logs once, not every frame.
		program.BuiltVersion = program.Version;
		BuildRayTracingPipeline(program);
	}
	return program.ShaderTable.Get();
}

bool CPipelineLibrary::BuildRayTracingPipeline (SProgram& Program)
{
	// The DXIL as cached, byte for byte: nvrhi copies the library without parsing it (d3d12-shader.cpp:224-232).
	nvrhi::IDevice* nvrhiDevice = Device->GetNvrhi();
	const nvrhi::ShaderLibraryHandle library = nvrhiDevice->createShaderLibrary(Program.Library.Blob->GetBufferPointer(),
		Program.Library.Blob->GetBufferSize());
	// A root signature of its own from the global binding contract, equal to the compute pipelines' in content but not
	// the object nvrhi caches for them (d3d12-raytracing.cpp:1800). nvrhi names neither it nor the state object.
	nvrhi::rt::PipelineHandle pipeline;
	if (library)
	{
		pipeline = nvrhiDevice->createRayTracingPipeline(MakeRayTracingPipelineDesc(Program.RayTracing, *library,
			Device->GetBindings().GetPipelineLayouts()));
	}
	// Uncached: the table has no buffer, so nothing of it is ever transitioned. A cached one would commit a CopyDest and
	// a ShaderResource barrier on its buffer at every rebuild, automatic barriers off or not
	// (d3d12-raytracing.cpp:2109-2125). One record each, as every TraceRay of the libraries uses record index 0, so a
	// miss or hit group added anywhere but at index 0 is a failure.
	nvrhi::rt::ShaderTableHandle table;
	if (pipeline)
	{
		table = pipeline->createShaderTable();
	}
	bool bComplete = false;
	if (table)
	{
		table->setRayGenerationShader(kRayGenShader);
		bComplete = table->addMissShader(kMissShader) == 0 && table->addHitGroup(kHitGroup) == 0;
	}
	if (!bComplete)
	{
		// The old pipeline and table stay. nvrhi's own line names no program (d3d12-raytracing.cpp:1895), so this one does.
		Errors.push_back(Program.Name + ": createRayTracingPipeline failed");
		log::Error("rhi", "error: ray-tracing pipeline {} could not be created", Program.Name);
		return false;
	}
	LiveObjects->Add(pipeline.Get(), "ray-tracing pipeline", Program.Name);
	LiveObjects->Add(table.Get(), "shader table", Program.Name);
	// A list that set the old pair holds them until its fence (d3d12-raytracing.cpp:2130, 2157); the queue holds them
	// until this frame's (N8).
	Device->DeferRelease(Program.ShaderTable.Get());
	Device->DeferRelease(Program.RayTracingPipeline.Get());
	Program.RayTracingPipeline = std::move(pipeline);
	Program.ShaderTable = std::move(table);
	log::Info("rhi", "ray-tracing pipeline {} built (library version {})", Program.Name, Program.BuiltVersion);
	return true;
}

void CPipelineLibrary::Watch (SProgram& Program, const std::vector<std::filesystem::path>& Dependencies)
{
	for (const std::filesystem::path& dep : Dependencies)
	{
		bool bKnown = false;
		for (const SWatchedFile& file : Program.Watched)
		{
			if (file.Path == dep)
			{
				bKnown = true;
				break;
			}
		}
		if (!bKnown)
		{
			std::error_code ec;
			Program.Watched.push_back({ dep, std::filesystem::last_write_time(dep, ec) });
			WatchDirectory(dep.parent_path());
		}
	}
}

void CPipelineLibrary::WatchDirectory (const std::filesystem::path& Directory)
{
	if (!FileWatcher || Directory.empty())
	{
		return;
	}
	const std::filesystem::path directory = platform::NormalizePath(Directory);
	for (const auto& [watched, handle] : WatchedDirectories)
	{
		if (platform::IsAtOrBelow(directory, watched))
		{
			return;
		}
	}
	const SDelegateHandle handle = FileWatcher->Subscribe(Directory, {},
		[this] (std::span<const assets::SFileChange> Changes) { OnFilesChanged(Changes); });
	WatchedDirectories.emplace_back(directory, handle);
}

void CPipelineLibrary::OnFilesChanged (std::span<const assets::SFileChange> Changes)
{
	// Level-triggered: a change only says where to look. A program is rebuilt when a file it read
	// has another write time than its last build saw, the comparison the per-frame poll before the
	// watcher made. A file that is gone keeps the program as it is.
	const assets::CAffectedFiles affected(Changes);
	if (affected.IsEmpty())
	{
		return;
	}
	for (SProgram& program : Programs)
	{
		if (program.bChanged)
		{
			continue;
		}
		for (const SWatchedFile& file : program.Watched)
		{
			if (!affected.Contains(file.Path))
			{
				continue;
			}
			std::error_code ec;
			const auto writeTime = std::filesystem::last_write_time(file.Path, ec);
			if (!ec && writeTime != file.WriteTime)
			{
				program.bChanged = true;
				bAnyChanged = true;
				break;
			}
		}
	}
}

std::vector<std::pair<std::filesystem::path, uint32>> CPipelineLibrary::GetWatchedFiles () const
{
	TPathMap<std::pair<std::filesystem::path, uint32>> byPath;
	for (const SProgram& program : Programs)
	{
		for (const SWatchedFile& file : program.Watched)
		{
			auto [it, inserted] = byPath.try_emplace(FString::FromPath(file.Path.lexically_normal(), EPathStyle::Generic), file.Path, 0u);
			++it->second.second;
		}
	}
	std::vector<std::pair<std::filesystem::path, uint32>> files;
	files.reserve(byPath.size());
	for (auto& entry : byPath)
	{
		files.push_back(std::move(entry.second));
	}
	std::sort(files.begin(), files.end(), [] (const auto& A, const auto& B) { return A.first < B.first; });
	return files;
}

bool CPipelineLibrary::Build (SProgram& Program)
{
	// Refresh the watch list's timestamps up front: a failed build must not be retried every
	// frame, only after the next edit; and a write that lands while it compiles leaves a newer time
	// behind, which that write's own report sees.
	for (SWatchedFile& file : Program.Watched)
	{
		std::error_code ec;
		file.WriteTime = std::filesystem::last_write_time(file.Path, ec);
	}

	if (Program.Kind == EKind::RayTracing)
	{
		// The library only: GetShaderTable builds the pipeline from it at the next frame that traces, once per version.
		SShaderBinary binary = Shaders->Compile(Program.RayTracing.Library);
		Watch(Program, binary.Dependencies);
		if (!binary.bSuccess)
		{
			Errors.push_back(Program.Name + ":\n" + binary.Log);
			return false;
		}
		Program.Library = std::move(binary);
		++Program.Version;
		return true;
	}

	if (Program.Kind == EKind::Compute)
	{
		SShaderBinary cs = Shaders->Compile(Program.Shader);
		Watch(Program, cs.Dependencies);
		if (!cs.bSuccess)
		{
			Errors.push_back(Program.Name + ":\n" + cs.Log);
			return false;
		}

		// The DXIL as cached, byte for byte: nvrhi copies it verbatim (d3d12-shader.cpp:66-74). nvrhi's validation layer
		// takes only a Compute shader for a compute pipeline, and then returns none (validation-device.cpp:1198-1209).
		nvrhi::IDevice* nvrhiDevice = Device->GetNvrhi();
		nvrhi::ShaderDesc shaderDesc;
		shaderDesc.shaderType = nvrhi::ShaderType::Compute;
		shaderDesc.debugName = Program.Name.CStr();
		shaderDesc.entryName = Program.Shader.EntryPoint.CStr();
		const nvrhi::ShaderHandle shader = nvrhiDevice->createShader(shaderDesc, cs.Blob->GetBufferPointer(), cs.Blob->GetBufferSize());
		// The PSO of before but for its root signature, the one nvrhi builds from the global binding contract and caches
		// for every compute pipeline (d3d12-compute.cpp:44-97). nvrhi names no PSO, so debuggers show it unnamed.
		nvrhi::ComputePipelineHandle pipeline;
		if (shader)
		{
			nvrhi::ComputePipelineDesc pipelineDesc;
			pipelineDesc.CS = shader;
			pipelineDesc.bindingLayouts = Device->GetBindings().GetPipelineLayouts();
			pipeline = nvrhiDevice->createComputePipeline(pipelineDesc);
		}
		if (!pipeline)
		{
			// The old pipeline stays. nvrhi's own line names no program (d3d12-compute.cpp:74), so this one does.
			Errors.push_back(Program.Name + ": createComputePipeline failed");
			log::Error("rhi", "error: compute pipeline {} could not be created", Program.Name);
			return false;
		}
		LiveObjects->Add(pipeline.Get(), "compute pipeline", Program.Name);
		// A list that bound the old one holds it until its runGarbageCollection (d3d12-compute.cpp:124-129); the queue
		// holds it until the frame's fence (N8).
		Device->DeferRelease(Program.ComputePipeline.Get());
		Program.ComputePipeline = std::move(pipeline);
		++Program.Version;
		return true;
	}

	// Graphics
	ID3D12Device5* device = Device->GetNativeDevice();
	const SGraphicsPipelineDesc& g = Program.Graphics;
	SShaderBinary vs = Shaders->Compile(g.VertexShader);
	SShaderBinary ps = Shaders->Compile(g.PixelShader);
	Watch(Program, vs.Dependencies);
	Watch(Program, ps.Dependencies);
	if (!vs.bSuccess || !ps.bSuccess)
	{
		Errors.push_back(Program.Name + ":\n" + vs.Log + ps.Log);
		return false;
	}

	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
	desc.pRootSignature = GraphicsRootSignature.Get();
	desc.VS = vs.GetBytecode();
	desc.PS = ps.GetBytecode();
	desc.BlendState.AlphaToCoverageEnable = FALSE;
	desc.BlendState.IndependentBlendEnable = FALSE;
	for (uint32 i = 0; i < 8; ++i)
	{
		D3D12_RENDER_TARGET_BLEND_DESC& rt = desc.BlendState.RenderTarget[i];
		rt.BlendEnable = g.bAlphaBlend ? TRUE : FALSE;
		rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
		rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
		rt.BlendOp = D3D12_BLEND_OP_ADD;
		rt.SrcBlendAlpha = D3D12_BLEND_ONE;
		rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
		rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
		rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	}
	desc.SampleMask = UINT_MAX;
	desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	desc.RasterizerState.CullMode = g.CullMode;
	desc.RasterizerState.FrontCounterClockwise = FALSE;
	desc.RasterizerState.DepthClipEnable = TRUE;
	desc.DepthStencilState.DepthEnable = g.bDepthTest ? TRUE : FALSE;
	desc.DepthStencilState.DepthWriteMask = g.bDepthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
	desc.DepthStencilState.DepthFunc = g.DepthFunc;
	desc.InputLayout.pInputElementDescs = g.InputLayout.empty() ? nullptr : g.InputLayout.data();
	desc.InputLayout.NumElements = static_cast<UINT>(g.InputLayout.size());
	desc.PrimitiveTopologyType = g.Topology;
	desc.NumRenderTargets = g.RenderTargetCount;
	for (uint32 i = 0; i < g.RenderTargetCount; ++i)
	{
		desc.RTVFormats[i] = g.RenderTargetFormats[i];
	}
	desc.DSVFormat = g.DepthFormat;
	desc.SampleDesc.Count = 1;

	ComPtr<ID3D12PipelineState> pso;
	const HRESULT hr = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso));
	if (FAILED(hr))
	{
		Errors.push_back(Program.Name + ": CreateGraphicsPipelineState failed");
		std::fprintf(stderr, "[rhi] CreateGraphicsPipelineState failed for %s (0x%08lx)\n", Program.Name.CStr(), hr);
		return false;
	}
	SetDebugName(pso.Get(), Program.Name);
	if (Program.Pso)
	{
		Device->DeferRelease(ComPtr<IUnknown>(Program.Pso));
	}
	Program.Pso = std::move(pso);
	++Program.Version;
	return true;
}

bool CPipelineLibrary::RebuildChangedPrograms ()
{
	if (!bHotReload || !bAnyChanged)
	{
		return false;
	}
	bAnyChanged = false;

	bool bAnyRebuilt = false;
	for (SProgram& program : Programs)
	{
		if (!program.bChanged)
		{
			continue;
		}
		program.bChanged = false;
		std::fprintf(stdout, "[shader] hot reload: %s\n", program.Name.CStr());
		if (Build(program))
		{
			bAnyRebuilt = true;
			++HotReloads;
		}
	}
	if (bAnyRebuilt)
	{
		Errors.clear();
	}
	return bAnyRebuilt;
}
}
