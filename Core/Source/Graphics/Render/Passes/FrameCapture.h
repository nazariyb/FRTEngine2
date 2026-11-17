#pragma once

#include <filesystem>
#include <vector>

#include "Containers/String.h"
#include "Graphics/Render/RHI/Device.h"


namespace frt::graphics
{
/**
 * GPU -> disk captures without stalling: a copy into an nvrhi staging texture is recorded this
 * frame and the file is written once the frame's fence has completed (Poll). 8-bit targets become
 * PNG (WIC), float targets become PFM (linear RGB, bottom-up), for automated verification and
 * reference comparisons. A format neither writer takes is written raw instead, beside the path
 * asked for (<path>.raw, the format below).
 *
 * The copy is a round trip of the source through the caller's barrier batch: to CopySource, a
 * flush, the copy, back to the state the source was in, a flush. The source ends where it started,
 * and its barriers are the batch's.
 *
 * Pass dumps (FRT_DUMP_FRAME, read by CRenderer): on one frame, raw copies of named targets in
 * the order they are recorded, and a dumps.txt listing them in that order, written once every copy
 * of the frame is (Tools/Verify/CompareDumps.py compares two such directories). A raw file is the
 * header line "FRTRAW <width> <height> <format> <bytes per pixel>\n", then the rows top-down
 * without padding. The format is the name of the DXGI format the texture's resource is created in,
 * without DXGI_FORMAT_ (R16G16B16A16_FLOAT), and stays that name whatever API the renderer runs on:
 * dumps of two builds compare by it.
 */
class FRT_CORE_API CFrameCapture
{
public:
	CFrameCapture () = default;
	CFrameCapture (const CFrameCapture&) = delete;
	CFrameCapture& operator= (const CFrameCapture&) = delete;

	// LiveObjects: the backend's guard, which every staging texture joins (brief 4.0 rule 9); it outlives this.
	void Initialize (rhi::CDevice& Device, rhi::CLiveNvrhiObjects& LiveObjects);
	// The caller has flushed. Copies not yet read back are dropped, with a line that says so.
	void Shutdown ();

	// Copies Source, a 2D texture of one mip and one array slice, on CommandList, the frame's list. The round trip's
	// transitions go through Barriers, whose requests already recorded are flushed first; Source is left in the state it
	// is in.
	void Record (nvrhi::ICommandList* CommandList, rhi::CBarrierBatch& Barriers, rhi::SGpuTexture& Source,
		const std::filesystem::path& Path);

	// Writes every capture whose copy has completed. Returns the number of files written.
	uint32 Poll (uint64 CompletedFenceValue);
	bool HasPending () const { return !Pending.empty(); }

	// ---- pass dumps ----
	// Frame counts the frames the renderer records, from 1. Directory holds the raw files and dumps.txt.
	void SetDumpFrame (uint64 Frame, const std::filesystem::path& Directory);
	bool IsDumpFrame (uint64 Frame) const { return DumpFrame != 0u && Frame == DumpFrame; }
	// A raw copy of Source, made as Record makes one, listed as Name. Names are unique within the first view that
	// dumps on the frame; another view's names are prefixed with its own name.
	void RecordDump (nvrhi::ICommandList* CommandList, rhi::CBarrierBatch& Barriers, FStringView View, FStringView Name,
		rhi::SGpuTexture& Source);

private:
	// The file a copy becomes, chosen by its texture's format (FrameCapture.cpp).
	enum class EWriter : uint8
	{
		Raw,        // the raw format: every pass dump, and a capture whose format neither image writer takes
		Png,        // 8-bit RGBA, alpha forced to 255
		PngBgra,    // 8-bit BGRA, swapped to RGBA, alpha forced to 255
		Pfm,        // RGBA16_FLOAT or RGBA32_FLOAT, as RGB floats, bottom-up
	};

	struct SPending
	{
		nvrhi::StagingTextureHandle Staging;   // the copy: a readback buffer at the source's footprint
		uint32 Width = 0u;
		uint32 Height = 0u;
		uint32 Rows = 0u;          // rows of texel blocks (Height for every uncompressed format)
		uint64 RowBytes = 0u;      // bytes of one row without padding
		nvrhi::Format Format = nvrhi::Format::UNKNOWN;
		FString FormatName;        // the raw header's and dumps.txt's name of the format
		EWriter Writer = EWriter::Raw;
		std::filesystem::path Path;   // the file written: the path asked for, with .raw added for a capture written raw
		uint64 FenceValue = 0u;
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

	SPending& Enqueue (nvrhi::ICommandList* CommandList, rhi::CBarrierBatch& Barriers, rhi::SGpuTexture& Source,
		const std::filesystem::path& Path);
	bool WriteFile (const SPending& Capture, const uint8* Base, uint32 RowPitch) const;
	void WriteDumpList ();

	rhi::CDevice* Device = nullptr;
	rhi::CLiveNvrhiObjects* LiveObjects = nullptr;
	std::vector<SPending> Pending;

	uint64 DumpFrame = 0u;
	std::filesystem::path DumpDirectory;
	FString DumpFirstView;          // the first view that dumped on the frame: its names have no prefix
	std::vector<SDump> Dumps;
	bool bDumpListWritten = false;
};
}
