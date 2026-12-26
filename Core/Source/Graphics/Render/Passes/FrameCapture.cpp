#include "Graphics/Render/Passes/FrameCapture.h"

#include <DirectXPackedVector.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <stdexcept>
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
	Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
	const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	const bool bUninit = SUCCEEDED(init);
	bool bOk = false;
	if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
	{
		Microsoft::WRL::ComPtr<IWICStream> stream;
		Microsoft::WRL::ComPtr<IWICBitmapEncoder> encoder;
		Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frame;
		if (SUCCEEDED(factory->CreateStream(&stream))
			&& SUCCEEDED(stream->InitializeFromFilename(Path.c_str(), GENERIC_WRITE))
			&& SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))
			&& SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))
			&& SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr))
			&& SUCCEEDED(frame->Initialize(nullptr))
			&& SUCCEEDED(frame->SetSize(Width, Height)))
		{
			// BGRA is the PNG encoder's native 32-bit format; RGBA gets negotiated away.
			std::vector<uint8> bgra(Rgba);
			for (size_t i = 0; i + 3 < bgra.size(); i += 4)
			{
				std::swap(bgra[i], bgra[i + 2]);
			}
			WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
			if (SUCCEEDED(frame->SetPixelFormat(&format)) && format == GUID_WICPixelFormat32bppBGRA
				&& SUCCEEDED(frame->WritePixels(Height, Width * 4u, static_cast<UINT>(bgra.size()), bgra.data()))
				&& SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit()))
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

// The name a raw file and dumps.txt give a texture's format: the name of the DXGI format nvrhi creates its resource in,
// without DXGI_FORMAT_, which is the name it had before the port (brief 4.5). nvrhi creates a typeless description's
// resource in the typeless format of its family, and any other in its own typed format (d3d12-texture.cpp
// convertTextureDesc). The table holds every description that gives one of the formats named before the port. Any other
// is named after nvrhi's format, which no source has.
FString GetFormatName (nvrhi::Format Format, bool bTypeless)
{
	if (bTypeless)
	{
		switch (Format)
		{
			case nvrhi::Format::RGBA32_UINT:
			case nvrhi::Format::RGBA32_SINT:
			case nvrhi::Format::RGBA32_FLOAT: return "R32G32B32A32_TYPELESS";
			case nvrhi::Format::RGBA16_UINT:
			case nvrhi::Format::RGBA16_SINT:
			case nvrhi::Format::RGBA16_FLOAT:
			case nvrhi::Format::RGBA16_UNORM:
			case nvrhi::Format::RGBA16_SNORM: return "R16G16B16A16_TYPELESS";
			case nvrhi::Format::RGBA8_UINT:
			case nvrhi::Format::RGBA8_SINT:
			case nvrhi::Format::RGBA8_UNORM:
			case nvrhi::Format::RGBA8_SNORM:
			case nvrhi::Format::SRGBA8_UNORM: return "R8G8B8A8_TYPELESS";
			case nvrhi::Format::R32_UINT:
			case nvrhi::Format::R32_SINT:
			case nvrhi::Format::R32_FLOAT:
			case nvrhi::Format::D32: return "R32_TYPELESS";
			// A family without a typeless format: the resource has the format itself.
			case nvrhi::Format::R11G11B10_FLOAT: return "R11G11B10_FLOAT";
			default: break;
		}
	}
	else
	{
		switch (Format)
		{
			case nvrhi::Format::RGBA32_FLOAT: return "R32G32B32A32_FLOAT";
			case nvrhi::Format::RGBA32_UINT: return "R32G32B32A32_UINT";
			case nvrhi::Format::RGB32_FLOAT: return "R32G32B32_FLOAT";
			case nvrhi::Format::RGBA16_FLOAT: return "R16G16B16A16_FLOAT";
			case nvrhi::Format::RGBA16_UNORM: return "R16G16B16A16_UNORM";
			case nvrhi::Format::RG32_FLOAT: return "R32G32_FLOAT";
			case nvrhi::Format::RG32_UINT: return "R32G32_UINT";
			case nvrhi::Format::R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
			case nvrhi::Format::R11G11B10_FLOAT: return "R11G11B10_FLOAT";
			case nvrhi::Format::RGBA8_UNORM: return "R8G8B8A8_UNORM";
			case nvrhi::Format::SRGBA8_UNORM: return "R8G8B8A8_UNORM_SRGB";
			case nvrhi::Format::BGRA8_UNORM: return "B8G8R8A8_UNORM";
			case nvrhi::Format::SBGRA8_UNORM: return "B8G8R8A8_UNORM_SRGB";
			case nvrhi::Format::RG16_FLOAT: return "R16G16_FLOAT";
			case nvrhi::Format::RG16_UNORM: return "R16G16_UNORM";
			case nvrhi::Format::R32_FLOAT: return "R32_FLOAT";
			case nvrhi::Format::R32_UINT: return "R32_UINT";
			case nvrhi::Format::D32: return "D32_FLOAT";
			case nvrhi::Format::RG8_UNORM: return "R8G8_UNORM";
			case nvrhi::Format::R16_FLOAT: return "R16_FLOAT";
			case nvrhi::Format::R16_UNORM: return "R16_UNORM";
			case nvrhi::Format::R16_UINT: return "R16_UINT";
			case nvrhi::Format::R8_UNORM: return "R8_UNORM";
			case nvrhi::Format::R8_UINT: return "R8_UINT";
			default: break;
		}
	}
	return FString::Format("NVRHI_{}{}", nvrhi::getFormatInfo(Format).name, bTypeless ? "_TYPELESS" : "");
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
bool WriteRaw (
	const std::filesystem::path& Path,
	uint32 Width,
	uint32 Height,
	uint32 Rows,
	uint64 RowBytes,
	const FString& FormatName,
	const uint8* Base,
	uint32 RowPitch)
{
	// A block-compressed format's rows are rows of blocks, with no bytes per pixel to name.
	if (Width == 0u || Rows != Height || RowBytes % Width != 0u)
	{
		std::fprintf(
			stderr, "[capture] format %s has no raw layout (%s)\n", FormatName.CStr(), FString::FromPath(Path).CStr());
		return false;
	}
	std::ofstream file(Path, std::ios::binary | std::ios::trunc);
	if (!file)
	{
		return false;
	}
	const FString header = FString::Format("FRTRAW {} {} {} {}\n", Width, Height, FormatName, RowBytes / Width);
	file.write(header.GetData(), header.Len());
	for (uint32 y = 0; y < Rows; ++y)
	{
		file.write(
			reinterpret_cast<const char*>(Base + static_cast<size_t>(y) * RowPitch),
			static_cast<std::streamsize>(RowBytes));
	}
	file.close();
	return !file.fail();
}
}


void CFrameCapture::Initialize (rhi::CDevice& InDevice, rhi::CLiveNvrhiObjects& InLiveObjects)
{
	Device = &InDevice;
	LiveObjects = &InLiveObjects;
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
	const size_t dumps = static_cast<size_t>(
		std::count_if(Pending.begin(), Pending.end(), [] (const SPending& P) { return P.DumpIndex >= 0; }));
	if (dumps > 0u)
	{
		std::fprintf(
			stderr,
			"[capture] dropped %zu pass dumps of frame %llu: the renderer shut down before they were read back\n",
			dumps, static_cast<unsigned long long>(DumpFrame));
	}
	if (Pending.size() > dumps)
	{
		std::fprintf(
			stderr, "[capture] dropped %zu captures: the renderer shut down before they were read back\n",
			Pending.size() - dumps);
	}
	// Retired through the fence-keyed queue, which CDevice::Shutdown empties before the guard's sweep destroys them.
	for (SPending& p : Pending)
	{
		Device->DeferRelease(p.Staging.Get());
	}
	Pending.clear();
	LiveObjects = nullptr;
	Device = nullptr;
}

CFrameCapture::SPending& CFrameCapture::Enqueue (
	nvrhi::ICommandList* CommandList,
	rhi::CBarrierBatch& Barriers,
	rhi::SGpuTexture& Source,
	const std::filesystem::path& Path)
{
	frt_assert(Source.Texture);
	const nvrhi::TextureDesc& desc = Source.Texture->getDesc();
	// One subresource: the batch's transitions cover every subresource of the source, where the copy's own barriers
	// named subresource 0 before the staging textures, so the GPU sees the same barriers (brief 4.5).
	frt_assert(desc.dimension == nvrhi::TextureDimension::Texture2D && desc.mipLevels == 1u && desc.arraySize == 1u);

	SPending capture;
	capture.Width = desc.width;
	capture.Height = desc.height;
	capture.Format = desc.format;
	capture.FormatName = GetFormatName(desc.format, desc.isTypeless);
	// Rows of texel blocks of the description's format, without padding: Height rows of Width x bytes per pixel for an
	// uncompressed format, the rows and row size GetCopyableFootprints gives the subresource.
	const nvrhi::FormatInfo& info = nvrhi::getFormatInfo(desc.format);
	const uint32 blockSize = (std::max<uint32>)(info.blockSize, 1u);
	capture.Rows = (desc.height + blockSize - 1u) / blockSize;
	capture.RowBytes = static_cast<uint64>((desc.width + blockSize - 1u) / blockSize) * info.bytesPerBlock;
	capture.Path = Path;
	capture.FenceValue = Device->GetSubmissionFenceValue();

	// A staging texture of the source's description: one readback buffer, in COPY_DEST for good, laid out at the
	// footprint GetCopyableFootprints gives each subresource (d3d12-texture.cpp createStagingTexture), the footprint the
	// copy was read through before. Named, as nvrhi names the buffer after the description, the source's otherwise.
	nvrhi::TextureDesc stagingDesc = desc;
	stagingDesc.debugName = "FrameCaptureStaging";
	capture.Staging = Device->GetNvrhi()->createStagingTexture(stagingDesc, nvrhi::CpuAccessMode::Read);
	if (!capture.Staging)
	{
		// nvrhi has logged why, as "[nvrhi] error: ...".
		throw std::runtime_error("nvrhi: a capture's staging texture could not be created");
	}
	// Its buffer's destructor uses the device's state, so it must not outlive nvrhi's device.
	LiveObjects->Add(capture.Staging.Get(), "staging texture", "FrameCaptureStaging");

	// The round trip: the source to CopySource and back to the state it was in, each a flush of the batch. The first
	// flush also commits what the batch held already, so the copy reads the source as the frame's recording left it.
	// A source already in CopySource needs neither transition (the batch skips a transition to the state a resource is in).
	const nvrhi::ResourceStates sourceState = Source.State;
	Barriers.Transition(Source, nvrhi::ResourceStates::CopySource);
	Barriers.Flush(CommandList);
	// With automatic barriers off, copyTexture requires no state, and its commit finds nothing pending after the flush.
	// It records one CopyTextureRegion of the whole subresource into the staging footprint at offset 0, and holds the
	// source and the staging texture in the list's instance until runGarbageCollection retires the submission
	// (d3d12-texture.cpp copyTexture).
	CommandList->copyTexture(capture.Staging, nvrhi::TextureSlice(), Source.Texture, nvrhi::TextureSlice());
	Barriers.Transition(Source, sourceState);
	Barriers.Flush(CommandList);

	Pending.push_back(std::move(capture));
	return Pending.back();
}

void CFrameCapture::Record (
	nvrhi::ICommandList* CommandList,
	rhi::CBarrierBatch& Barriers,
	rhi::SGpuTexture& Source,
	const std::filesystem::path& Path)
{
	SPending& capture = Enqueue(CommandList, Barriers, Source, Path);
	// The writer the DXGI format nvrhi creates the resource in had before the staging textures (brief 4.5): a PNG for
	// R8G8B8A8_UNORM, R8G8B8A8_UNORM_SRGB and R8G8B8A8_TYPELESS (RGBA8_UNORM and SRGBA8_UNORM, typeless or not, and the
	// other RGBA8 formats when typeless) and for B8G8R8A8_UNORM (BGRA8_UNORM, swapped to RGBA); a PFM for
	// R16G16B16A16_FLOAT and R32G32B32A32_FLOAT (RGBA16_FLOAT and RGBA32_FLOAT). Every other resource format is written
	// raw, beside the path asked for: those of a typeless BGRA8 or float description too.
	const bool bTypeless = Source.Texture->getDesc().isTypeless;
	switch (capture.Format)
	{
		case nvrhi::Format::RGBA8_UNORM:
		case nvrhi::Format::SRGBA8_UNORM: capture.Writer = EWriter::Png; break;
		case nvrhi::Format::RGBA8_UINT:
		case nvrhi::Format::RGBA8_SINT:
		case nvrhi::Format::RGBA8_SNORM: capture.Writer = bTypeless ? EWriter::Png : EWriter::Raw; break;
		case nvrhi::Format::BGRA8_UNORM: capture.Writer = bTypeless ? EWriter::Raw : EWriter::PngBgra; break;
		case nvrhi::Format::RGBA16_FLOAT:
		case nvrhi::Format::RGBA32_FLOAT: capture.Writer = bTypeless ? EWriter::Raw : EWriter::Pfm; break;
		default: capture.Writer = EWriter::Raw; break;
	}
	if (capture.Writer == EWriter::Raw)
	{
		capture.Path += ".raw";
	}
}

void CFrameCapture::SetDumpFrame (uint64 Frame, const std::filesystem::path& Directory)
{
	DumpFrame = Frame;
	DumpDirectory = Directory;
	DumpFirstView.Clear();
	Dumps.clear();
	bDumpListWritten = false;
}

void CFrameCapture::RecordDump (
	nvrhi::ICommandList* CommandList,
	rhi::CBarrierBatch& Barriers,
	FStringView View,
	FStringView Name,
	rhi::SGpuTexture& Source)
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
	SPending& capture = Enqueue(CommandList, Barriers, Source, DumpDirectory / dump.File.ToPath());
	capture.Writer = EWriter::Raw;
	capture.DumpIndex = static_cast<int32>(Dumps.size());
	dump.Width = capture.Width;
	dump.Height = capture.Height;
	dump.Format = capture.FormatName;
	dump.BytesPerPixel = capture.Width != 0u ? static_cast<uint32>(capture.RowBytes / capture.Width) : 0u;
	Dumps.push_back(std::move(dump));
}

bool CFrameCapture::WriteFile (const SPending& Capture, const uint8* Base, uint32 RowPitch) const
{
	std::error_code ec;
	std::filesystem::create_directories(Capture.Path.parent_path(), ec);
	const uint32 w = Capture.Width;
	const uint32 h = Capture.Height;

	switch (Capture.Writer)
	{
		case EWriter::Png:
		case EWriter::PngBgra:
		{
			const bool bBgra = Capture.Writer == EWriter::PngBgra;
			std::vector<uint8> rgba(static_cast<size_t>(w) * h * 4u);
			for (uint32 y = 0; y < h; ++y)
			{
				const uint8* row = Base + static_cast<size_t>(y) * RowPitch;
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
		case EWriter::Pfm:
		{
			const bool bHalf = Capture.Format == nvrhi::Format::RGBA16_FLOAT;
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
				const uint32 y = h - 1u - yy;   // PFM rows are stored bottom-up
				const uint8* row = Base + static_cast<size_t>(y) * RowPitch;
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
				file.write(
					reinterpret_cast<const char*>(rgb.data()),
					static_cast<std::streamsize>(rgb.size() * sizeof(float)));
			}
			return true;
		}
		case EWriter::Raw:
		default:
			return WriteRaw(Capture.Path, w, h, Capture.Rows, Capture.RowBytes, Capture.FormatName, Base, RowPitch);
	}
}

void CFrameCapture::WriteDumpList ()
{
	bDumpListWritten = true;
	FString text = FString::Format(
		"# Pass dumps of frame {}, in recording order: name, file, width, height, format, bytes per pixel\n",
		DumpFrame);
	for (const SDump& dump : Dumps)
	{
		text.Append(FString::Format(
			"{} {} {} {} {} {}\n", dump.Name, dump.File, dump.Width, dump.Height, dump.Format, dump.BytesPerPixel));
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
	std::fprintf(
		stdout, "[capture] wrote %s (%zu pass dumps of frame %llu)\n", FString::FromPath(path).CStr(), Dumps.size(),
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
		// The copy has completed. The map waits only for nvrhi's own fence of the submission that copied, which the queue
		// signals before the engine's value EndFrame signals, so it returns at once with subresource 0 at its footprint's
		// row pitch (d3d12-texture.cpp mapStagingTexture). A map that fails has logged why and returns null: no file then.
		nvrhi::IDevice* const device = Device->GetNvrhi();
		size_t rowPitch = 0u;
		const uint8* const base = static_cast<const uint8*>(
			device->mapStagingTexture(it->Staging, nvrhi::TextureSlice(), nvrhi::CpuAccessMode::Read, &rowPitch));
		bool bWritten = false;
		if (base)
		{
			bWritten = WriteFile(*it, base, static_cast<uint32>(rowPitch));
			device->unmapStagingTexture(it->Staging);
		}
		if (bWritten)
		{
			// A pass dump is reported with its frame's list (WriteDumpList).
			if (it->DumpIndex < 0)
			{
				std::fprintf(stdout, "[capture] wrote %s\n", FString::FromPath(it->Path).CStr());
				std::fflush(stdout);
			}
			++written;
		}
		else
		{
			std::fprintf(stderr, "[capture] FAILED %s\n", FString::FromPath(it->Path).CStr());
		}
		// Retired through the fence-keyed queue, as everything the engine drops; the guard's sweep destroys it once
		// nothing else holds it.
		Device->DeferRelease(it->Staging.Get());
		it = Pending.erase(it);
	}
	// The dump frame's list, once the last of its copies is on disk (a failed one stays listed: the
	// comparison then finds its file missing).
	if (!Dumps.empty() && !bDumpListWritten
		&& std::none_of(Pending.begin(), Pending.end(), [] (const SPending& P) { return P.DumpIndex >= 0; }))
	{
		WriteDumpList();
	}
	return written;
}
}
