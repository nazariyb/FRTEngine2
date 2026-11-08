#include "Graphics/Render/Passes/FrameCapture.h"

#include <DirectXPackedVector.h>
#include <wincodec.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <utility>

#include "Containers/String.h"
#include "Unicode/Ascii.h"

#pragma comment(lib, "windowscodecs.lib")


namespace frt::graphics
{
namespace
{
bool WritePng (const std::filesystem::path& Path, uint32 Width, uint32 Height, const std::vector<uint8>& Rgba)
{
	rhi::ComPtr<IWICImagingFactory> factory;
	const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	const bool bUninit = SUCCEEDED(init);
	bool bOk = false;
	if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
	{
		rhi::ComPtr<IWICStream> stream;
		rhi::ComPtr<IWICBitmapEncoder> encoder;
		rhi::ComPtr<IWICBitmapFrameEncode> frame;
		if (SUCCEEDED(factory->CreateStream(&stream)) &&
			SUCCEEDED(stream->InitializeFromFilename(Path.c_str(), GENERIC_WRITE)) &&
			SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
			SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
			SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) &&
			SUCCEEDED(frame->Initialize(nullptr)) &&
			SUCCEEDED(frame->SetSize(Width, Height)))
		{
			// BGRA is the PNG encoder's native 32-bit format; RGBA gets negotiated away.
			std::vector<uint8> bgra(Rgba);
			for (size_t i = 0; i + 3 < bgra.size(); i += 4)
			{
				std::swap(bgra[i], bgra[i + 2]);
			}
			WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
			if (SUCCEEDED(frame->SetPixelFormat(&format)) && format == GUID_WICPixelFormat32bppBGRA &&
				SUCCEEDED(frame->WritePixels(Height, Width * 4u, static_cast<UINT>(bgra.size()), bgra.data())) &&
				SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit()))
			{
				bOk = true;
			}
		}
	}
	if (bUninit)
	{
		CoUninitialize();
	}
	return bOk;
}

// The name a raw file and dumps.txt give a format: the DXGI name without DXGI_FORMAT_ for the
// uncompressed formats the renderer creates, DXGI_<number> for any other.
FString GetFormatName (DXGI_FORMAT Format)
{
	switch (Format)
	{
		case DXGI_FORMAT_R32G32B32A32_TYPELESS: return "R32G32B32A32_TYPELESS";
		case DXGI_FORMAT_R32G32B32A32_FLOAT: return "R32G32B32A32_FLOAT";
		case DXGI_FORMAT_R32G32B32A32_UINT: return "R32G32B32A32_UINT";
		case DXGI_FORMAT_R32G32B32_FLOAT: return "R32G32B32_FLOAT";
		case DXGI_FORMAT_R16G16B16A16_TYPELESS: return "R16G16B16A16_TYPELESS";
		case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
		case DXGI_FORMAT_R16G16B16A16_UNORM: return "R16G16B16A16_UNORM";
		case DXGI_FORMAT_R32G32_FLOAT: return "R32G32_FLOAT";
		case DXGI_FORMAT_R32G32_UINT: return "R32G32_UINT";
		case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
		case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10_FLOAT";
		case DXGI_FORMAT_R8G8B8A8_TYPELESS: return "R8G8B8A8_TYPELESS";
		case DXGI_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
		case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "B8G8R8A8_UNORM_SRGB";
		case DXGI_FORMAT_R16G16_FLOAT: return "R16G16_FLOAT";
		case DXGI_FORMAT_R16G16_UNORM: return "R16G16_UNORM";
		case DXGI_FORMAT_R32_TYPELESS: return "R32_TYPELESS";
		case DXGI_FORMAT_R32_FLOAT: return "R32_FLOAT";
		case DXGI_FORMAT_R32_UINT: return "R32_UINT";
		case DXGI_FORMAT_D32_FLOAT: return "D32_FLOAT";
		case DXGI_FORMAT_R8G8_UNORM: return "R8G8_UNORM";
		case DXGI_FORMAT_R16_FLOAT: return "R16_FLOAT";
		case DXGI_FORMAT_R16_UNORM: return "R16_UNORM";
		case DXGI_FORMAT_R16_UINT: return "R16_UINT";
		case DXGI_FORMAT_R8_UNORM: return "R8_UNORM";
		case DXGI_FORMAT_R8_UINT: return "R8_UINT";
		default: return FString::Format("DXGI_{}", static_cast<uint32>(Format));
	}
}

// Letters, digits, '.', '-' and '_' only: a dump's name is a file name and a dumps.txt token.
FString MakeDumpName (FStringView Text)
{
	FString name;
	for (const char c : Text)
	{
		name.AppendChar(ascii::IsAlnum(c) || c == '.' || c == '-' || c == '_' ? c : '_');
	}
	return name;
}

// The raw format (FrameCapture.h): the header line, then the rows top-down without their padding.
bool WriteRaw (const std::filesystem::path& Path, uint32 Width, uint32 Height, uint32 Rows, uint64 RowBytes, DXGI_FORMAT Format,
	const uint8* Base, uint32 RowPitch)
{
	// A block-compressed format's rows are rows of blocks, with no bytes per pixel to name.
	if (Width == 0u || Rows != Height || RowBytes % Width != 0u)
	{
		std::fprintf(stderr, "[capture] format %s has no raw layout (%s)\n", GetFormatName(Format).CStr(), FString::FromPath(Path).CStr());
		return false;
	}
	std::ofstream file(Path, std::ios::binary | std::ios::trunc);
	if (!file)
	{
		return false;
	}
	const FString header = FString::Format("FRTRAW {} {} {} {}\n", Width, Height, GetFormatName(Format), RowBytes / Width);
	file.write(header.GetData(), header.Len());
	for (uint32 y = 0; y < Rows; ++y)
	{
		file.write(reinterpret_cast<const char*>(Base + static_cast<size_t>(y) * RowPitch), static_cast<std::streamsize>(RowBytes));
	}
	file.close();
	return !file.fail();
}
}

void CFrameCapture::Initialize (rhi::CDevice& InDevice)
{
	Device = &InDevice;
}

void CFrameCapture::Shutdown ()
{
	if (!Device)
	{
		return;
	}
	// Copies not yet read back are dropped, which a line says: a run whose exit frame is its dump frame
	// ends before the dumps reach the disk unless a capture holds the exit (the automation waits for
	// captures, not for dumps).
	const size_t dumps = static_cast<size_t>(std::count_if(Pending.begin(), Pending.end(),
		[] (const SPending& P) { return P.DumpIndex >= 0; }));
	if (dumps > 0u)
	{
		std::fprintf(stderr, "[capture] dropped %zu pass dumps of frame %llu: the renderer shut down before they were read back\n",
			dumps, static_cast<unsigned long long>(DumpFrame));
	}
	if (Pending.size() > dumps)
	{
		std::fprintf(stderr, "[capture] dropped %zu captures: the renderer shut down before they were read back\n", Pending.size() - dumps);
	}
	for (SPending& p : Pending)
	{
		Device->Destroy(p.Readback);
	}
	Pending.clear();
	Device = nullptr;
}

CFrameCapture::SPending& CFrameCapture::Enqueue (
	ID3D12GraphicsCommandList* CommandList,
	ID3D12Resource* Source,
	D3D12_RESOURCE_STATES SourceState,
	const std::filesystem::path& Path)
{
	const D3D12_RESOURCE_DESC desc = Source->GetDesc();
	SPending capture;
	capture.Width = static_cast<uint32>(desc.Width);
	capture.Height = desc.Height;
	capture.Format = desc.Format;
	capture.Path = Path;
	capture.FenceValue = Device->GetSubmissionFenceValue();

	UINT64 totalBytes = 0u;
	UINT rows = 0u;
	UINT64 rowBytes = 0u;
	Device->GetNativeDevice()->GetCopyableFootprints(&desc, 0, 1, 0, &capture.Footprint, &rows, &rowBytes, &totalBytes);
	capture.Rows = rows;
	capture.RowBytes = rowBytes;

	rhi::SBufferDesc readback;
	readback.Size = totalBytes;
	readback.HeapType = D3D12_HEAP_TYPE_READBACK;
	readback.Name = "FrameCaptureReadback";
	capture.Readback = Device->CreateBuffer(readback);

	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = Source;
	barrier.Transition.Subresource = 0;
	barrier.Transition.StateBefore = SourceState;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
	if (SourceState != D3D12_RESOURCE_STATE_COPY_SOURCE)
	{
		CommandList->ResourceBarrier(1, &barrier);
	}

	D3D12_TEXTURE_COPY_LOCATION dst = {};
	dst.pResource = capture.Readback.Resource.Get();
	dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dst.PlacedFootprint = capture.Footprint;
	D3D12_TEXTURE_COPY_LOCATION src = {};
	src.pResource = Source;
	src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	src.SubresourceIndex = 0;
	CommandList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

	if (SourceState != D3D12_RESOURCE_STATE_COPY_SOURCE)
	{
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		CommandList->ResourceBarrier(1, &barrier);
	}
	Pending.push_back(std::move(capture));
	return Pending.back();
}

void CFrameCapture::Record (
	ID3D12GraphicsCommandList* CommandList,
	ID3D12Resource* Source,
	D3D12_RESOURCE_STATES SourceState,
	const std::filesystem::path& Path)
{
	Enqueue(CommandList, Source, SourceState, Path);
}

void CFrameCapture::SetDumpFrame (uint64 Frame, const std::filesystem::path& Directory)
{
	DumpFrame = Frame;
	DumpDirectory = Directory;
	DumpFirstView.Clear();
	Dumps.clear();
	bDumpListWritten = false;
}

void CFrameCapture::RecordDump (ID3D12GraphicsCommandList* CommandList, FStringView View, FStringView Name, ID3D12Resource* Source,
	D3D12_RESOURCE_STATES SourceState)
{
	if (Dumps.empty())
	{
		DumpFirstView = FString(View);
	}
	SDump dump;
	if (!DumpFirstView.Equals(View))
	{
		dump.Name.Append(MakeDumpName(View)).AppendChar('.');
	}
	dump.Name.Append(MakeDumpName(Name));
	dump.File = FString::Format("{:03}-{}.raw", Dumps.size() + 1u, dump.Name);
	SPending& capture = Enqueue(CommandList, Source, SourceState, DumpDirectory / dump.File.ToPath());
	capture.bRaw = true;
	capture.DumpIndex = static_cast<int32>(Dumps.size());
	dump.Width = capture.Width;
	dump.Height = capture.Height;
	dump.Format = GetFormatName(capture.Format);
	dump.BytesPerPixel = capture.Width != 0u ? static_cast<uint32>(capture.RowBytes / capture.Width) : 0u;
	Dumps.push_back(std::move(dump));
}

bool CFrameCapture::WriteFile (const SPending& Capture, std::filesystem::path& OutWritten) const
{
	std::error_code ec;
	std::filesystem::create_directories(Capture.Path.parent_path(), ec);
	OutWritten = Capture.Path;
	const uint8* base = Capture.Readback.Mapped;
	const uint32 rowPitch = Capture.Footprint.Footprint.RowPitch;
	const uint32 w = Capture.Width;
	const uint32 h = Capture.Height;

	if (Capture.bRaw)
	{
		return WriteRaw(Capture.Path, w, h, Capture.Rows, Capture.RowBytes, Capture.Format, base, rowPitch);
	}
	switch (Capture.Format)
	{
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		{
			const bool bBgra = Capture.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
			std::vector<uint8> rgba(static_cast<size_t>(w) * h * 4u);
			for (uint32 y = 0; y < h; ++y)
			{
				const uint8* row = base + static_cast<size_t>(y) * rowPitch;
				for (uint32 x = 0; x < w; ++x)
				{
					uint8* o = &rgba[(static_cast<size_t>(y) * w + x) * 4u];
					o[0] = row[x * 4u + (bBgra ? 2u : 0u)];
					o[1] = row[x * 4u + 1u];
					o[2] = row[x * 4u + (bBgra ? 0u : 2u)];
					o[3] = 255u;
				}
			}
			return WritePng(Capture.Path, w, h, rgba);
		}
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
		{
			const bool bHalf = Capture.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
			std::ofstream file(Capture.Path, std::ios::binary);
			if (!file)
			{
				return false;
			}
			const FString header = FString::Format("PF\n{} {}\n-1.0\n", w, h);
			file.write(header.GetData(), header.Len());
			std::vector<float> rgb(static_cast<size_t>(w) * 3u);
			for (uint32 yy = 0; yy < h; ++yy)
			{
				const uint32 y = h - 1u - yy; // PFM rows are stored bottom-up
				const uint8* row = base + static_cast<size_t>(y) * rowPitch;
				for (uint32 x = 0; x < w; ++x)
				{
					for (uint32 c = 0; c < 3u; ++c)
					{
						if (bHalf)
						{
							const uint16 hv = reinterpret_cast<const uint16*>(row)[x * 4u + c];
							rgb[x * 3u + c] = DirectX::PackedVector::XMConvertHalfToFloat(hv);
						}
						else
						{
							rgb[x * 3u + c] = reinterpret_cast<const float*>(row)[x * 4u + c];
						}
					}
				}
				file.write(reinterpret_cast<const char*>(rgb.data()), static_cast<std::streamsize>(rgb.size() * sizeof(float)));
			}
			return true;
		}
		default:
			// Neither writer takes this format: the raw file, beside the path asked for.
			OutWritten += ".raw";
			return WriteRaw(OutWritten, w, h, Capture.Rows, Capture.RowBytes, Capture.Format, base, rowPitch);
	}
}

void CFrameCapture::WriteDumpList ()
{
	bDumpListWritten = true;
	FString text = FString::Format("# Pass dumps of frame {}, in recording order: name, file, width, height, format, bytes per pixel\n",
		DumpFrame);
	for (const SDump& dump : Dumps)
	{
		text.Append(FString::Format("{} {} {} {} {} {}\n", dump.Name, dump.File, dump.Width, dump.Height, dump.Format, dump.BytesPerPixel));
	}
	std::error_code ec;
	std::filesystem::create_directories(DumpDirectory, ec);
	const std::filesystem::path path = DumpDirectory / "dumps.txt";
	std::ofstream file(path, std::ios::binary | std::ios::trunc);
	file.write(text.GetData(), text.Len());
	file.close();
	if (file.fail())
	{
		std::fprintf(stderr, "[capture] FAILED %s\n", FString::FromPath(path).CStr());
		return;
	}
	std::fprintf(stdout, "[capture] wrote %s (%zu pass dumps of frame %llu)\n", FString::FromPath(path).CStr(), Dumps.size(),
		static_cast<unsigned long long>(DumpFrame));
	std::fflush(stdout);
}

uint32 CFrameCapture::Poll (uint64 CompletedFenceValue)
{
	uint32 written = 0u;
	for (auto it = Pending.begin(); it != Pending.end();)
	{
		if (it->FenceValue > CompletedFenceValue)
		{
			++it;
			continue;
		}
		std::filesystem::path path;
		if (WriteFile(*it, path))
		{
			// A pass dump is reported with its frame's list (WriteDumpList).
			if (it->DumpIndex < 0)
			{
				std::fprintf(stdout, "[capture] wrote %s\n", FString::FromPath(path).CStr());
				std::fflush(stdout);
			}
			++written;
		}
		else
		{
			std::fprintf(stderr, "[capture] FAILED %s\n", FString::FromPath(path).CStr());
		}
		Device->Destroy(it->Readback);
		it = Pending.erase(it);
	}
	// The dump frame's list, once the last of its copies is on disk (a failed one stays listed: the
	// comparison then finds its file missing).
	if (!Dumps.empty() && !bDumpListWritten &&
		std::none_of(Pending.begin(), Pending.end(), [] (const SPending& P) { return P.DumpIndex >= 0; }))
	{
		WriteDumpList();
	}
	return written;
}
}
