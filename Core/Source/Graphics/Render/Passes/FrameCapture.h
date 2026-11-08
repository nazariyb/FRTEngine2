#pragma once

#include <filesystem>
#include <vector>

#include "Containers/String.h"
#include "Graphics/Render/RHI/Device.h"


namespace frt::graphics
{
/**
 * GPU -> disk captures without stalling: a copy into a readback buffer is recorded this frame
 * and the file is written once the frame's fence has completed (Poll). 8-bit targets become
 * PNG (WIC), float targets become PFM (linear RGB, bottom-up), for automated verification and
 * reference comparisons. A format neither writer takes is written raw instead, beside the path
 * asked for (<path>.raw, the format below).
 *
 * Pass dumps (FRT_DUMP_FRAME, read by CRenderer): on one frame, raw copies of named targets in
 * the order they are recorded, and a dumps.txt listing them in that order, written once every copy
 * of the frame is (Tools/Verify/CompareDumps.py compares two such directories). A raw file is the
 * header line "FRTRAW <width> <height> <format> <bytes per pixel>\n", then the rows top-down
 * without padding. The format is the DXGI format's name without DXGI_FORMAT_ (R16G16B16A16_FLOAT),
 * and stays that name whatever API the renderer runs on: dumps of two builds compare by it.
 */
class FRT_CORE_API CFrameCapture
{
public:
	void Initialize (rhi::CDevice& Device);
	void Shutdown ();

	// Copies subresource 0 of Source, which is in SourceState and is left in it.
	void Record (ID3D12GraphicsCommandList* CommandList, ID3D12Resource* Source, D3D12_RESOURCE_STATES SourceState,
		const std::filesystem::path& Path);

	// Writes every capture whose copy has completed. Returns the number of files written.
	uint32 Poll (uint64 CompletedFenceValue);
	bool HasPending () const { return !Pending.empty(); }

	// ---- pass dumps ----
	// Frame counts the frames the renderer records, from 1. Directory holds the raw files and dumps.txt.
	void SetDumpFrame (uint64 Frame, const std::filesystem::path& Directory);
	bool IsDumpFrame (uint64 Frame) const { return DumpFrame != 0u && Frame == DumpFrame; }
	// A raw copy of subresource 0 of Source, which is in SourceState and is left in it, listed as Name.
	// Names are unique within the first view that dumps on the frame; another view's names are prefixed
	// with its own name.
	void RecordDump (ID3D12GraphicsCommandList* CommandList, FStringView View, FStringView Name, ID3D12Resource* Source,
		D3D12_RESOURCE_STATES SourceState);

private:
	struct SPending
	{
		rhi::SGpuBuffer Readback;
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint = {};
		uint32 Width = 0u;
		uint32 Height = 0u;
		uint32 Rows = 0u;          // footprint rows (Height for every uncompressed format)
		uint64 RowBytes = 0u;      // bytes of one row without padding
		DXGI_FORMAT Format = DXGI_FORMAT_UNKNOWN;
		std::filesystem::path Path;
		uint64 FenceValue = 0u;
		bool bRaw = false;
		int32 DumpIndex = -1;      // into Dumps, for a pass dump
	};

	struct SDump
	{
		FString Name;
		FString File;              // relative to DumpDirectory
		uint32 Width = 0u;
		uint32 Height = 0u;
		FString Format;
		uint32 BytesPerPixel = 0u;
	};

	SPending& Enqueue (ID3D12GraphicsCommandList* CommandList, ID3D12Resource* Source, D3D12_RESOURCE_STATES SourceState,
		const std::filesystem::path& Path);
	bool WriteFile (const SPending& Capture, std::filesystem::path& OutWritten) const;
	void WriteDumpList ();

	rhi::CDevice* Device = nullptr;
	std::vector<SPending> Pending;

	uint64 DumpFrame = 0u;
	std::filesystem::path DumpDirectory;
	FString DumpFirstView;          // the first view that dumped on the frame: its names have no prefix
	std::vector<SDump> Dumps;
	bool bDumpListWritten = false;
};
}
