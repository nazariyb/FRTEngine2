#include "Graphics/Render/RHI/PortConversions.h"

#include <nvrhi/d3d12.h>

#include "Containers/String.h"
#include "Graphics/Render/RHI/Device.h"
#include "Log/Log.h"


namespace frt::graphics::rhi::port
{
namespace
{
struct SFormatRow
{
	DXGI_FORMAT Dxgi;           // the engine's resource format
	nvrhi::Format Format;
	bool bTypeless;
};

// Map 6.1's table: every format the engine creates a texture in. nvrhi gives a typed format its own DXGI format
// back as the resource format and a typeless one its typeless format (d3d12-texture.cpp:243, dxgi-format.cpp).
constexpr SFormatRow kTextureFormats[] = {
	{ DXGI_FORMAT_R16G16B16A16_FLOAT, nvrhi::Format::RGBA16_FLOAT, false },
	{ DXGI_FORMAT_R32G32B32A32_FLOAT, nvrhi::Format::RGBA32_FLOAT, false },
	{ DXGI_FORMAT_R32_FLOAT, nvrhi::Format::R32_FLOAT, false },
	{ DXGI_FORMAT_R16G16_FLOAT, nvrhi::Format::RG16_FLOAT, false },
	{ DXGI_FORMAT_R16_FLOAT, nvrhi::Format::R16_FLOAT, false },
	{ DXGI_FORMAT_R8G8B8A8_UNORM, nvrhi::Format::RGBA8_UNORM, false },
	{ DXGI_FORMAT_R32G32_UINT, nvrhi::Format::RG32_UINT, false },
	{ DXGI_FORMAT_R11G11B10_FLOAT, nvrhi::Format::R11G11B10_FLOAT, false },
	{ DXGI_FORMAT_R8_UINT, nvrhi::Format::R8_UINT, false },
	{ DXGI_FORMAT_R8_UNORM, nvrhi::Format::R8_UNORM, false },
	{ DXGI_FORMAT_R8G8B8A8_TYPELESS, nvrhi::Format::RGBA8_UNORM, true },
	{ DXGI_FORMAT_R32_TYPELESS, nvrhi::Format::D32, true },   // the depth targets: a D32 DSV and an R32_FLOAT SRV
};

struct SStateRow
{
	D3D12_RESOURCE_STATES D3d12;
	nvrhi::ResourceStates State;
};

// Each D3D12 state bit and the nvrhi state nvrhi converts back to exactly that bit (d3d12-constants.cpp:243-276).
constexpr SStateRow kStates[] = {
	{ D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, nvrhi::ResourceStates::VertexBuffer },
	{ D3D12_RESOURCE_STATE_INDEX_BUFFER, nvrhi::ResourceStates::IndexBuffer },
	{ D3D12_RESOURCE_STATE_RENDER_TARGET, nvrhi::ResourceStates::RenderTarget },
	{ D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nvrhi::ResourceStates::UnorderedAccess },
	{ D3D12_RESOURCE_STATE_DEPTH_WRITE, nvrhi::ResourceStates::DepthWrite },
	{ D3D12_RESOURCE_STATE_DEPTH_READ, nvrhi::ResourceStates::DepthRead },
	{ D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nvrhi::ResourceStates::NonPixelShaderResource },
	{ D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nvrhi::ResourceStates::PixelShaderResource },
	{ D3D12_RESOURCE_STATE_STREAM_OUT, nvrhi::ResourceStates::StreamOut },
	{ D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, nvrhi::ResourceStates::IndirectArgument },
	{ D3D12_RESOURCE_STATE_COPY_DEST, nvrhi::ResourceStates::CopyDest },
	{ D3D12_RESOURCE_STATE_COPY_SOURCE, nvrhi::ResourceStates::CopySource },
	{ D3D12_RESOURCE_STATE_RESOLVE_DEST, nvrhi::ResourceStates::ResolveDest },
	{ D3D12_RESOURCE_STATE_RESOLVE_SOURCE, nvrhi::ResourceStates::ResolveSource },
	{ D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, nvrhi::ResourceStates::AccelStructRead },
	{ D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE, nvrhi::ResourceStates::ShadingRateSurface },
};

bool Has (nvrhi::ResourceStates States, nvrhi::ResourceStates Bit)
{
	return (States & Bit) != nvrhi::ResourceStates::Unknown;
}
}


nvrhi::Format ToNvrhiFormat (DXGI_FORMAT Format, bool& bOutTypeless)
{
	for (const SFormatRow& row : kTextureFormats)
	{
		if (row.Dxgi == Format)
		{
			bOutTypeless = row.bTypeless;
			return row.Format;
		}
	}
	frt_assert(false);   // a texture format the engine has not created before: add it to the table, checked
	bOutTypeless = false;
	return nvrhi::Format::UNKNOWN;
}

nvrhi::Format ToNvrhiViewFormat (DXGI_FORMAT Format)
{
	switch (Format)
	{
		case DXGI_FORMAT_UNKNOWN: return nvrhi::Format::UNKNOWN;
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return nvrhi::Format::SRGBA8_UNORM;
		case DXGI_FORMAT_D32_FLOAT: return nvrhi::Format::D32;   // its SRV reads R32_FLOAT, as CreateTexture made it
		default: break;
	}
	for (const SFormatRow& row : kTextureFormats)
	{
		if (row.Dxgi == Format && !row.bTypeless)
		{
			return row.Format;
		}
	}
	frt_assert(false);
	return nvrhi::Format::UNKNOWN;
}

nvrhi::ResourceStates ToNvrhiStates (D3D12_RESOURCE_STATES States)
{
	if (States == D3D12_RESOURCE_STATE_COMMON)
	{
		return nvrhi::ResourceStates::Common;
	}
	nvrhi::ResourceStates result = nvrhi::ResourceStates::Unknown;
	uint32 remaining = static_cast<uint32>(States);
	for (const SStateRow& row : kStates)
	{
		if ((States & row.D3d12) == row.D3d12)
		{
			result = result | row.State;
			remaining &= ~static_cast<uint32>(row.D3d12);
		}
	}
	frt_assert(remaining == 0u);   // a state nvrhi cannot express (video, predication aside from indirect argument)
	return result;
}

D3D12_RESOURCE_STATES ToD3D12States (nvrhi::ResourceStates States)
{
	using EStates = nvrhi::ResourceStates;
	if (States == EStates::Common)
	{
		return D3D12_RESOURCE_STATE_COMMON;
	}
	D3D12_RESOURCE_STATES result = D3D12_RESOURCE_STATE_COMMON;
	if (Has(States, EStates::ConstantBuffer)) { result |= D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER; }
	if (Has(States, EStates::VertexBuffer)) { result |= D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER; }
	if (Has(States, EStates::IndexBuffer)) { result |= D3D12_RESOURCE_STATE_INDEX_BUFFER; }
	if (Has(States, EStates::IndirectArgument)) { result |= D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT; }
	if (Has(States, EStates::PixelShaderResource)) { result |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE; }
	if (Has(States, EStates::NonPixelShaderResource)) { result |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; }
	if (Has(States, EStates::UnorderedAccess)) { result |= D3D12_RESOURCE_STATE_UNORDERED_ACCESS; }
	if (Has(States, EStates::RenderTarget)) { result |= D3D12_RESOURCE_STATE_RENDER_TARGET; }
	if (Has(States, EStates::DepthWrite)) { result |= D3D12_RESOURCE_STATE_DEPTH_WRITE; }
	if (Has(States, EStates::DepthRead)) { result |= D3D12_RESOURCE_STATE_DEPTH_READ; }
	if (Has(States, EStates::StreamOut)) { result |= D3D12_RESOURCE_STATE_STREAM_OUT; }
	if (Has(States, EStates::CopyDest)) { result |= D3D12_RESOURCE_STATE_COPY_DEST; }
	if (Has(States, EStates::CopySource)) { result |= D3D12_RESOURCE_STATE_COPY_SOURCE; }
	if (Has(States, EStates::ResolveDest)) { result |= D3D12_RESOURCE_STATE_RESOLVE_DEST; }
	if (Has(States, EStates::ResolveSource)) { result |= D3D12_RESOURCE_STATE_RESOLVE_SOURCE; }
	if (Has(States, EStates::Present)) { result |= D3D12_RESOURCE_STATE_PRESENT; }
	if (Has(States, EStates::AccelStructRead)) { result |= D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE; }
	if (Has(States, EStates::AccelStructWrite)) { result |= D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE; }
	if (Has(States, EStates::AccelStructBuildInput)) { result |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; }
	if (Has(States, EStates::AccelStructBuildBlas)) { result |= D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE; }
	if (Has(States, EStates::ShadingRateSurface)) { result |= D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE; }
	if (Has(States, EStates::OpacityMicromapBuildInput)) { result |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; }
	if (Has(States, EStates::OpacityMicromapWrite)) { result |= D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE; }
	if (Has(States, EStates::ConvertCoopVecMatrixInput)) { result |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; }
	if (Has(States, EStates::ConvertCoopVecMatrixOutput)) { result |= D3D12_RESOURCE_STATE_UNORDERED_ACCESS; }
	return result;
}

DXGI_FORMAT ToDxgiViewFormat (nvrhi::Format Format)
{
	switch (Format)
	{
		case nvrhi::Format::SRGBA8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
		case nvrhi::Format::D32: return DXGI_FORMAT_R32_FLOAT;
		default: break;
	}
	for (const SFormatRow& row : kTextureFormats)
	{
		if (row.Format == Format && !row.bTypeless)
		{
			return row.Dxgi;
		}
	}
	frt_assert(false);
	return DXGI_FORMAT_UNKNOWN;
}

DXGI_FORMAT ToDxgiDepthFormat (nvrhi::Format Format)
{
	frt_assert(Format == nvrhi::Format::D32);   // the engine's only depth format
	return Format == nvrhi::Format::D32 ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_UNKNOWN;
}

nvrhi::TextureDesc ToNvrhiTextureDesc (const STextureDesc& Desc, STextureViews& OutViews)
{
	bool bTypeless = false;
	const nvrhi::Format format = ToNvrhiFormat(Desc.Format, bTypeless);
	const bool bDepth = nvrhi::getFormatInfo(format).hasDepth;
	// Today's descriptions map onto nvrhi's flags exactly when a depth format has a DSV and no RTV, a colour format
	// no DSV, and only a depth target goes without an SRV: nvrhi derives DEPTH_STENCIL or RENDER_TARGET from the
	// format (d3d12-texture.cpp:273-285), and every texture that is a shader resource gets its SRV slot.
	frt_assert(bDepth == Desc.bDsv && !(bDepth && Desc.bRtv));
	frt_assert(Desc.bSrv || Desc.bDsv);
	frt_assert(!Desc.bDsv || Desc.DsvFormat == DXGI_FORMAT_UNKNOWN || Desc.DsvFormat == ToDxgiDepthFormat(format));

	nvrhi::TextureDesc out;
	out.width = Desc.Width;
	out.height = Desc.Height;
	out.mipLevels = Desc.MipLevels;
	switch (Desc.Dimension)
	{
		case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
			out.dimension = nvrhi::TextureDimension::Texture3D;
			out.depth = Desc.DepthOrArraySize;
			break;
		case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
			out.dimension = Desc.DepthOrArraySize > 1u ? nvrhi::TextureDimension::Texture2DArray : nvrhi::TextureDimension::Texture2D;
			out.arraySize = Desc.DepthOrArraySize;
			break;
		case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
			out.dimension = Desc.DepthOrArraySize > 1u ? nvrhi::TextureDimension::Texture1DArray : nvrhi::TextureDimension::Texture1D;
			out.arraySize = Desc.DepthOrArraySize;
			break;
		default:
			frt_assert(false);
			break;
	}
	out.format = format;
	out.isTypeless = bTypeless;
	out.isShaderResource = !(Desc.bDsv && !Desc.bSrv);
	out.isRenderTarget = Desc.bRtv || Desc.bDsv;
	out.isUAV = Desc.bUav;
	// The engine owns the state: the texture is created in today's initial state and nothing returns it there.
	out.initialState = ToNvrhiStates(Desc.InitialState);
	out.keepInitialState = false;
	if (Desc.ClearValue)
	{
		// nvrhi gives the clear value the format a render target or depth view of the texture has, and reads depth
		// from r and stencil from g (d3d12-texture.cpp:290-310).
		const D3D12_CLEAR_VALUE& clear = *Desc.ClearValue;
		frt_assert(clear.Format == (bDepth ? ToDxgiDepthFormat(format) : ToDxgiViewFormat(format)));
		out.setClearValue(bDepth
			? nvrhi::Color(clear.DepthStencil.Depth, static_cast<float>(clear.DepthStencil.Stencil), 0.0f, 0.0f)
			: nvrhi::Color(clear.Color[0], clear.Color[1], clear.Color[2], clear.Color[3]));
	}
	out.debugName = FString(Desc.Name).CStr();

	OutViews = {};
	OutViews.SrvFormat = ToNvrhiViewFormat(Desc.SrvFormat);
	return out;
}

nvrhi::BufferDesc ToNvrhiBufferDesc (const SBufferDesc& Desc, SBufferViews& OutViews)
{
	frt_assert(Desc.HeapType == D3D12_HEAP_TYPE_DEFAULT || Desc.HeapType == D3D12_HEAP_TYPE_READBACK);
	// Of the resource flags nvrhi expresses only ALLOW_UNORDERED_ACCESS (canHaveUAVs) and the acceleration
	// structure's (isAccelStructStorage), which is all the engine asks for.
	frt_assert((Desc.Flags & ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0);

	nvrhi::BufferDesc out;
	out.byteSize = Desc.Size;
	out.structStride = Desc.Stride;
	out.canHaveUAVs = Desc.UavKind != EBufferViewKind::None || Desc.bAccelerationStructure ||
		(Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
	out.canHaveRawViews = Desc.SrvKind == EBufferViewKind::Raw || Desc.UavKind == EBufferViewKind::Raw;
	out.isAccelStructStorage = Desc.bAccelerationStructure;
	// Vertex and index buffers are bound natively until W8: SBufferDesc carries no such use, so neither flag is set
	// here (W5 sets them where GpuScene's creation switches to nvrhi::BufferDesc).
	out.isVertexBuffer = false;
	out.isIndexBuffer = false;
	out.cpuAccess = Desc.HeapType == D3D12_HEAP_TYPE_READBACK ? nvrhi::CpuAccessMode::Read : nvrhi::CpuAccessMode::None;
	// The states the buffer is created in, which nvrhi forces as today's code did (d3d12-buffer.cpp:117-134):
	// COPY_DEST on the readback heap, RAYTRACING_ACCELERATION_STRUCTURE for a structure, otherwise COMMON.
	out.initialState = Desc.HeapType == D3D12_HEAP_TYPE_READBACK ? nvrhi::ResourceStates::CopyDest
		: (Desc.bAccelerationStructure ? nvrhi::ResourceStates::AccelStructRead : nvrhi::ResourceStates::Common);
	out.keepInitialState = false;
	out.debugName = FString(Desc.Name).CStr();

	OutViews = {};
	OutViews.Srv = Desc.SrvKind;
	OutViews.Uav = Desc.UavKind;
	return out;
}

D3D12_RESOURCE_STATES GetCreationState (const nvrhi::TextureDesc& Desc)
{
	return ToD3D12States(Desc.initialState);
}

D3D12_RESOURCE_STATES GetCreationState (const nvrhi::BufferDesc& Desc)
{
	switch (Desc.cpuAccess)
	{
		case nvrhi::CpuAccessMode::Read:
			frt_assert(Desc.initialState != nvrhi::ResourceStates::ResolveDest);   // nvrhi's custom readback heap
			return D3D12_RESOURCE_STATE_COPY_DEST;
		case nvrhi::CpuAccessMode::Write:
			return D3D12_RESOURCE_STATE_GENERIC_READ;
		case nvrhi::CpuAccessMode::None:
		default:
		{
			const D3D12_RESOURCE_STATES state = ToD3D12States(Desc.initialState);
			return state == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE ? state : D3D12_RESOURCE_STATE_COMMON;
		}
	}
}

#if FRT_BUILD_DEBUG
namespace
{
// Today's resource descriptions, as CDevice::CreateTexture and CreateBuffer built them at 95e7d9a (Device.cpp).
D3D12_RESOURCE_DESC MakeLegacyResourceDesc (const STextureDesc& Desc)
{
	D3D12_RESOURCE_DESC resourceDesc = {};
	resourceDesc.Dimension = Desc.Dimension;
	resourceDesc.Width = Desc.Width;
	resourceDesc.Height = Desc.Height;
	resourceDesc.DepthOrArraySize = Desc.DepthOrArraySize;
	resourceDesc.MipLevels = Desc.MipLevels;
	resourceDesc.Format = Desc.Format;
	resourceDesc.SampleDesc.Count = 1;
	resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	if (Desc.bUav)
	{
		resourceDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	}
	if (Desc.bRtv)
	{
		resourceDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	}
	if (Desc.bDsv)
	{
		resourceDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
		if (!Desc.bSrv)
		{
			resourceDesc.Flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
		}
	}
	return resourceDesc;
}

D3D12_RESOURCE_DESC MakeLegacyResourceDesc (const SBufferDesc& Desc)
{
	D3D12_RESOURCE_DESC resourceDesc = {};
	resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	resourceDesc.Width = AlignUp(Desc.Size, 16u);
	resourceDesc.Height = 1;
	resourceDesc.DepthOrArraySize = 1;
	resourceDesc.MipLevels = 1;
	resourceDesc.SampleDesc.Count = 1;
	resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	resourceDesc.Flags = Desc.Flags;
	if (Desc.UavKind != EBufferViewKind::None || Desc.bAccelerationStructure)
	{
		resourceDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	}
	if (Desc.bAccelerationStructure)
	{
		resourceDesc.Flags |= D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE;
	}
	return resourceDesc;
}

// Compares every field today's code set, and the heap type, and reports each difference.
void CheckAgainst (ID3D12Resource* Resource, const D3D12_RESOURCE_DESC& Expected, D3D12_HEAP_TYPE ExpectedHeap, FStringView Kind,
	FStringView Name)
{
	frt_assert(Resource);
	if (!Resource)
	{
		return;
	}
	const D3D12_RESOURCE_DESC actual = Resource->GetDesc();
	D3D12_HEAP_PROPERTIES heap = {};
	const bool bHeap = SUCCEEDED(Resource->GetHeapProperties(&heap, nullptr));
	FString differences;
	const auto compare = [&] (const char* Field, uint64 Value, uint64 ExpectedValue)
	{
		if (Value != ExpectedValue)
		{
			differences += FString::Format(" {} {} instead of {};", Field, Value, ExpectedValue);
		}
	};
	compare("Dimension", static_cast<uint64>(actual.Dimension), static_cast<uint64>(Expected.Dimension));
	compare("Width", actual.Width, Expected.Width);
	compare("Height", actual.Height, Expected.Height);
	compare("DepthOrArraySize", actual.DepthOrArraySize, Expected.DepthOrArraySize);
	compare("MipLevels", actual.MipLevels, Expected.MipLevels);
	compare("Format", static_cast<uint64>(actual.Format), static_cast<uint64>(Expected.Format));
	compare("SampleCount", actual.SampleDesc.Count, Expected.SampleDesc.Count);
	compare("SampleQuality", actual.SampleDesc.Quality, Expected.SampleDesc.Quality);
	compare("Layout", static_cast<uint64>(actual.Layout), static_cast<uint64>(Expected.Layout));
	// The runtime does not report RAYTRACING_ACCELERATION_STRUCTURE: GetDesc and GetDesc1 of a buffer created with
	// ALLOW_UNORDERED_ACCESS | RAYTRACING_ACCELERATION_STRUCTURE return ALLOW_UNORDERED_ACCESS alone, with the debug
	// layer and without it (Agility 1.619; W2's scratch probe), so today's resources read the same. The buffer check
	// compares that flag on the description nvrhi was given instead.
	compare("Flags", static_cast<uint64>(actual.Flags),
		static_cast<uint64>(Expected.Flags & ~D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE));
	compare("HeapType", bHeap ? static_cast<uint64>(heap.Type) : 0u, static_cast<uint64>(ExpectedHeap));
	if (!differences.IsEmpty())
	{
		log::Error("rhi", "error: the {} '{}' nvrhi created differs from the one the engine created before:{}", Kind, Name, differences);
		frt_assert(false);
	}
}
}

void CheckCreatedResource (ID3D12Resource* Resource, const STextureDesc& Desc, const nvrhi::TextureDesc& Converted,
	const STextureViews& Views)
{
	CheckAgainst(Resource, MakeLegacyResourceDesc(Desc), D3D12_HEAP_TYPE_DEFAULT, "texture", Desc.Name);

	// The views: today's code wrote an SRV for bSrv, UAVs for bUav, an RTV for bRtv and a DSV for bDsv, in these formats
	// (Device.cpp at 95e7d9a). CDevice::CreateTexture writes them from the converted description: the SRV and UAVs
	// through the bindless table, so in the view format nvrhi's createSRV and createUAV give the format CDevice passes
	// (convertFormat is the same lookup), the RTV and DSV natively.
	const bool bDepth = nvrhi::getFormatInfo(Converted.format).hasDepth;
	FString differences;
	const auto compare = [&] (const char* View, bool bWritten, bool bExpected, DXGI_FORMAT Format, DXGI_FORMAT ExpectedFormat)
	{
		if (bWritten != bExpected || (bExpected && Format != ExpectedFormat))
		{
			differences += FString::Format(" {} {} in format {} instead of {} in format {};", View, bWritten ? "written" : "not written",
				static_cast<uint32>(Format), bExpected ? "written" : "not written", static_cast<uint32>(ExpectedFormat));
		}
	};
	DXGI_FORMAT legacySrv = Desc.SrvFormat != DXGI_FORMAT_UNKNOWN ? Desc.SrvFormat : Desc.Format;
	if (legacySrv == DXGI_FORMAT_D32_FLOAT)
	{
		legacySrv = DXGI_FORMAT_R32_FLOAT;
	}
	const bool bLegacyDepth = Desc.Format == DXGI_FORMAT_D32_FLOAT || Desc.Format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
		Desc.Format == DXGI_FORMAT_D16_UNORM || Desc.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
	const DXGI_FORMAT legacyDsv = Desc.DsvFormat != DXGI_FORMAT_UNKNOWN ? Desc.DsvFormat : (bLegacyDepth ? Desc.Format : DXGI_FORMAT_D32_FLOAT);
	compare("SRV", Converted.isShaderResource, Desc.bSrv, nvrhi::d3d12::convertFormat(CDevice::GetSrvFormat(Converted, Views)),
		legacySrv);
	compare("UAV", Converted.isUAV, Desc.bUav, nvrhi::d3d12::convertFormat(Converted.format), Desc.Format);
	compare("RTV", Converted.isRenderTarget && !bDepth, Desc.bRtv, ToDxgiViewFormat(Converted.format), Desc.Format);
	compare("DSV", Converted.isRenderTarget && bDepth, Desc.bDsv, bDepth ? ToDxgiDepthFormat(Converted.format) : DXGI_FORMAT_UNKNOWN, legacyDsv);
	if (!differences.IsEmpty())
	{
		log::Error("rhi", "error: the views of texture '{}' differ from those the engine wrote before:{}", Desc.Name, differences);
		frt_assert(false);
	}
}

void CheckCreatedResource (ID3D12Resource* Resource, const SBufferDesc& Desc, const nvrhi::BufferDesc& Converted)
{
	const D3D12_RESOURCE_DESC legacy = MakeLegacyResourceDesc(Desc);
	CheckAgainst(Resource, legacy, Desc.HeapType, "buffer", Desc.Name);
	// The flags the resource cannot show, on the description nvrhi was given: isAccelStructStorage is what nvrhi
	// turns into RAYTRACING_ACCELERATION_STRUCTURE, and canHaveUAVs into ALLOW_UNORDERED_ACCESS (d3d12-buffer.cpp:89-95).
	const bool bLegacyStructure = (legacy.Flags & D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE) != 0;
	const bool bLegacyUav = (legacy.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
	if (Converted.isAccelStructStorage != bLegacyStructure || Converted.canHaveUAVs != bLegacyUav)
	{
		log::Error("rhi", "error: the buffer '{}' was described to nvrhi with isAccelStructStorage {} and canHaveUAVs {}, where the "
			"engine created it with flags {}", Desc.Name, Converted.isAccelStructStorage, Converted.canHaveUAVs,
			static_cast<uint32>(legacy.Flags));
		frt_assert(false);
	}
}

void CheckNativeWrap (ID3D12Resource* Resource, const nvrhi::TextureDesc& Desc)
{
	frt_assert(Resource);
	if (!Resource)
	{
		return;
	}
	// A typed colour format: convertFormat gives its view format, which is then the resource's own format too.
	frt_assert(!Desc.isTypeless && !nvrhi::getFormatInfo(Desc.format).hasDepth);
	D3D12_RESOURCE_DIMENSION dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	uint64 depthOrArraySize = Desc.arraySize;
	switch (Desc.dimension)
	{
		case nvrhi::TextureDimension::Texture1D:
		case nvrhi::TextureDimension::Texture1DArray:
			dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
			break;
		case nvrhi::TextureDimension::Texture3D:
			dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
			depthOrArraySize = Desc.depth;
			break;
		default:
			break;
	}
	const D3D12_RESOURCE_DESC actual = Resource->GetDesc();
	FString differences;
	const auto compare = [&differences] (const char* Field, uint64 Value, uint64 Described)
	{
		if (Value != Described)
		{
			differences += FString::Format(" {} {} where the description says {};", Field, Value, Described);
		}
	};
	compare("Dimension", static_cast<uint64>(actual.Dimension), static_cast<uint64>(dimension));
	compare("Width", actual.Width, Desc.width);
	compare("Height", actual.Height, Desc.height);
	compare("DepthOrArraySize", actual.DepthOrArraySize, depthOrArraySize);
	compare("MipLevels", actual.MipLevels, Desc.mipLevels);
	compare("Format", static_cast<uint64>(actual.Format), static_cast<uint64>(nvrhi::d3d12::convertFormat(Desc.format)));
	compare("SampleCount", actual.SampleDesc.Count, Desc.sampleCount);
	if (!differences.IsEmpty())
	{
		log::Error("rhi", "error: the texture '{}' nvrhi wraps is not the one its description describes:{}",
			FStringView(Desc.debugName.c_str(), Desc.debugName.size()), differences);
		frt_assert(false);
	}
}

void CheckNativeWrap (ID3D12Resource* Resource, const nvrhi::BufferDesc& Desc)
{
	frt_assert(Resource);
	if (!Resource)
	{
		return;
	}
	// A view's range resolves against byteSize, so the resource must hold at least that much (R12, R43).
	const D3D12_RESOURCE_DESC actual = Resource->GetDesc();
	if (actual.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || actual.Width < Desc.byteSize)
	{
		log::Error("rhi", "error: the buffer '{}' nvrhi wraps is not the one its description describes: dimension {}, {} bytes for "
			"a byteSize of {}", FStringView(Desc.debugName.c_str(), Desc.debugName.size()), static_cast<uint32>(actual.Dimension),
			actual.Width, Desc.byteSize);
		frt_assert(false);
	}
}
#endif
}
