#include "Assets/Cook/CookReport.h"

#include <algorithm>
#include <map>
#include <tuple>
#include <utility>

#include "Assets/ByteStream.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeJson.h"
#include "Text/JsonWriter.h"


namespace frt::assets
{
namespace
{
using json::CJsonObject;

[[nodiscard]] bool LessBytes (FStringView A, FStringView B) noexcept
{
	return binary::CompareBytes(A, B) < 0;
}

void AppendArray (FString& Out, FStringView Name, std::span<const CJsonObject> Items, bool bFirst = false)
{
	if (!bFirst)
	{
		Out += ",\n";
	}
	json::AppendJsonString(Out, Name);
	Out += ":[";
	for (uint32 i = 0u; i < Items.size(); ++i)
	{
		Out += i == 0u ? "\n" : ",\n";
		Out += Items[i].ToString();
	}
	Out += Items.empty() ? "]" : "\n]";
}

[[nodiscard]] FString ReadText (reflect::HDataNode Node, FStringView Key)
{
	return FString(Node.FindChild(Key).AsText().value_or(FStringView()));
}

[[nodiscard]] uint64 ReadNumber (reflect::HDataNode Node, FStringView Key)
{
	const std::optional<int64> value = Node.FindChild(Key).AsInt64();
	return value && *value > 0 ? static_cast<uint64>(*value) : 0u;
}
}


void SortCookReport (SCookReport& Report)
{
	std::sort(Report.Assets.begin(), Report.Assets.end(), [] (const SCookReportAsset& A, const SCookReportAsset& B)
	{
		return LessBytes(A.Path.View(), B.Path.View()) || (A.Path == B.Path && LessBytes(A.Id.View(), B.Id.View()));
	});
	std::sort(Report.Raw.begin(), Report.Raw.end(), [] (const SCookReportRaw& A, const SCookReportRaw& B)
	{
		const int32 path = binary::CompareBytes(A.Path.View(), B.Path.View());
		if (path != 0)
		{
			return path < 0;
		}
		const int32 from = binary::CompareBytes(A.From.View(), B.From.View());
		return from != 0 ? from < 0 : LessBytes(A.Field.View(), B.Field.View());
	});
	Report.Raw.erase(std::unique(Report.Raw.begin(), Report.Raw.end(), [] (const SCookReportRaw& A, const SCookReportRaw& B)
	{
		return A.Path == B.Path && A.From == B.From && A.Field == B.Field;
	}), Report.Raw.end());
	std::sort(Report.Excluded.begin(), Report.Excluded.end(), [] (const SCookReportExcluded& A, const SCookReportExcluded& B)
	{
		return LessBytes(A.Path.View(), B.Path.View());
	});
}

std::vector<SCookReportTotal> GetCookReportTypeTotals (const SCookReport& Report)
{
	std::map<FString, SCookReportTotal, decltype([] (const FString& A, const FString& B) { return LessBytes(A.View(), B.View()); })> totals;
	for (const SCookReportAsset& asset : Report.Assets)
	{
		SCookReportTotal& total = totals[asset.AssetType];
		total.Name = asset.AssetType;
		++total.Assets;
		total.RawBytes += asset.RawBytes;
		total.StoredBytes += asset.StoredBytes;
		total.FileBytes += asset.FileBytes;
	}
	std::vector<SCookReportTotal> out;
	for (auto& [name, total] : totals)
	{
		out.push_back(std::move(total));
	}
	return out;
}

std::vector<SCookReportTotal> GetCookReportChunkTotals (const SCookReport& Report)
{
	std::map<uint32, SCookReportTotal> totals;
	for (const SCookReportAsset& asset : Report.Assets)
	{
		SCookReportTotal& total = totals[asset.Chunk];
		total.Name = FString::Format("{}", asset.Chunk);
		++total.Assets;
		total.RawBytes += asset.RawBytes;
		total.StoredBytes += asset.StoredBytes;
		total.FileBytes += asset.FileBytes;
	}
	std::vector<SCookReportTotal> out;
	for (auto& [chunk, total] : totals)
	{
		out.push_back(std::move(total));
	}
	return out;
}

std::vector<const SCookReportAsset*> GetCookReportLargest (const SCookReport& Report, uint32 Count)
{
	std::vector<const SCookReportAsset*> out;
	for (const SCookReportAsset& asset : Report.Assets)
	{
		out.push_back(&asset);
	}
	std::sort(out.begin(), out.end(), [] (const SCookReportAsset* A, const SCookReportAsset* B)
	{
		return A->StoredBytes != B->StoredBytes ? A->StoredBytes > B->StoredBytes : LessBytes(A->Path.View(), B->Path.View());
	});
	if (out.size() > Count)
	{
		out.resize(Count);
	}
	return out;
}

FString WriteCookReport (const SCookReport& InReport)
{
	SCookReport report = InReport;
	SortCookReport(report);
	const auto totalObject = [] (const SCookReportTotal& Total, FStringView Key)
	{
		return CJsonObject().AddString(Key, Total.Name).AddUInt("assets", Total.Assets).AddUInt("rawBytes", Total.RawBytes)
			.AddUInt("storedBytes", Total.StoredBytes).AddUInt("fileBytes", Total.FileBytes);
	};
	uint64 rawBytes = 0u;
	uint64 storedBytes = 0u;
	uint64 fileBytes = 0u;
	std::vector<CJsonObject> assets;
	for (const SCookReportAsset& asset : report.Assets)
	{
		rawBytes += asset.RawBytes;
		storedBytes += asset.StoredBytes;
		fileBytes += asset.FileBytes;
		CJsonObject entry;
		entry.AddString("id", asset.Id).AddString("guid", asset.Guid).AddString("path", asset.Path)
			.AddString("assetType", asset.AssetType).AddString("type", asset.Type).AddUInt("chunk", asset.Chunk).AddUInt("chunks", asset.Chunks)
			.AddUInt("rawBytes", asset.RawBytes).AddUInt("storedBytes", asset.StoredBytes).AddUInt("fileBytes", asset.FileBytes)
			.AddString("instigator", asset.Instigator).AddString("ruleSource", asset.RuleSource);
		// Only when set (M9c decision 41): a report without a tool-built asset keeps its bytes.
		if (!asset.ToolVersion.IsEmpty())
		{
			entry.AddString("toolVersion", asset.ToolVersion);
		}
		assets.push_back(std::move(entry));
	}
	std::vector<CJsonObject> raw;
	for (const SCookReportRaw& reference : report.Raw)
	{
		raw.push_back(CJsonObject().AddString("path", reference.Path).AddString("assetType", reference.AssetType).AddString("from", reference.From)
			.AddString("field", reference.Field));
	}
	std::vector<CJsonObject> excluded;
	for (const SCookReportExcluded& entry : report.Excluded)
	{
		excluded.push_back(CJsonObject().AddString("path", entry.Path).AddString("assetType", entry.AssetType).AddString("reason", entry.Reason));
	}
	std::vector<CJsonObject> byType;
	for (const SCookReportTotal& total : GetCookReportTypeTotals(report))
	{
		byType.push_back(totalObject(total, "assetType"));
	}
	std::vector<CJsonObject> byChunk;
	for (const SCookReportTotal& total : GetCookReportChunkTotals(report))
	{
		byChunk.push_back(totalObject(total, "chunk"));
	}
	std::vector<CJsonObject> largest;
	for (const SCookReportAsset* asset : GetCookReportLargest(report, CookReportLargestCount))
	{
		largest.push_back(CJsonObject().AddString("path", asset->Path).AddString("assetType", asset->AssetType).AddUInt("storedBytes", asset->StoredBytes));
	}

	const FString head = CJsonObject().AddUInt("format", report.Format).AddString("target", report.Target).AddString("cookId", report.CookId)
		.AddBool("developmentContent", report.bDevelopmentContent).AddUInt("assets", report.Assets.size()).AddUInt("rawBytes", rawBytes)
		.AddUInt("storedBytes", storedBytes).AddUInt("fileBytes", fileBytes).ToString();
	// The head's fields, then one array element per line.
	FString out = "{";
	out += head.View().Mid(1u, head.Len() - 2u);
	out += ",\n";
	AppendArray(out, "assetList", assets, true);
	AppendArray(out, "raw", raw);
	AppendArray(out, "excluded", excluded);
	AppendArray(out, "totalsByType", byType);
	AppendArray(out, "totalsByChunk", byChunk);
	AppendArray(out, "largest", largest);
	out += "\n}\n";
	return out;
}

bool ReadCookReport (FStringView Text, SCookReport& Out, FString* OutError)
{
	Out = SCookReport {};
	reflect::CDataTree tree;
	SDiagnostic error;
	if (!reflect::ParseJson(Text, tree, &error))
	{
		if (OutError != nullptr)
		{
			*OutError = FString::Format("not JSON: {} (line {})", error.Message, error.Line);
		}
		return false;
	}
	const reflect::HDataNode root = tree.GetRoot();
	if (!root.IsMap() || ReadNumber(root, "format") != CookReportFormat)
	{
		if (OutError != nullptr)
		{
			*OutError = FString::Format("not a cook report of format {}", CookReportFormat);
		}
		return false;
	}
	Out.Target = ReadText(root, "target");
	Out.CookId = ReadText(root, "cookId");
	Out.bDevelopmentContent = root.FindChild("developmentContent").AsBool().value_or(false);
	for (const reflect::SDataChild& child : root.FindChild("assetList").GetChildren())
	{
		const reflect::HDataNode node = child.Value;
		SCookReportAsset& asset = Out.Assets.emplace_back();
		asset.Id = ReadText(node, "id");
		asset.Guid = ReadText(node, "guid");
		asset.Path = ReadText(node, "path");
		asset.AssetType = ReadText(node, "assetType");
		asset.Type = ReadText(node, "type");
		asset.Chunk = static_cast<uint32>(ReadNumber(node, "chunk"));
		asset.Chunks = static_cast<uint32>(ReadNumber(node, "chunks"));
		asset.RawBytes = ReadNumber(node, "rawBytes");
		asset.StoredBytes = ReadNumber(node, "storedBytes");
		asset.FileBytes = ReadNumber(node, "fileBytes");
		asset.Instigator = ReadText(node, "instigator");
		asset.RuleSource = ReadText(node, "ruleSource");
		asset.ToolVersion = ReadText(node, "toolVersion");   // absent: empty
	}
	for (const reflect::SDataChild& child : root.FindChild("raw").GetChildren())
	{
		const reflect::HDataNode node = child.Value;
		Out.Raw.push_back(SCookReportRaw { ReadText(node, "path"), ReadText(node, "assetType"), ReadText(node, "from"), ReadText(node, "field") });
	}
	for (const reflect::SDataChild& child : root.FindChild("excluded").GetChildren())
	{
		const reflect::HDataNode node = child.Value;
		Out.Excluded.push_back(SCookReportExcluded { ReadText(node, "path"), ReadText(node, "assetType"), ReadText(node, "reason") });
	}
	return true;
}
}
