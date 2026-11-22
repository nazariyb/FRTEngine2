#include "Assets/Pipeline/Builders/AssetBuilder.h"


// Stage-0 stub (design M6 brief, S0 item 9): Raw's outputs in a provisional form - Header the size alone (8 bytes, little
// endian), Data the bytes unchanged - so Core-TestGame's Test.Blob builder, which writes its frt.Raw records through
// WriteRawOutputs, already produces both values. Piece C6 replaces this file with the Raw builder and Raw's Header as
// §11.3 has it; the game builder follows without an edit.
namespace frt::assets
{
void WriteRawOutputs (std::span<const uint8> Bytes, SBuildOutputs& Out)
{
	std::vector<uint8>& header = Out.Add("Header");
	const uint64 size = Bytes.size();
	for (uint32 i = 0u; i < 8u; ++i)
	{
		header.push_back(static_cast<uint8>(size >> (8u * i)));
	}
	// Added after the header is written: Add may move the values.
	std::vector<uint8>& data = Out.Add("Data");
	data.assign(Bytes.begin(), Bytes.end());
}
}
