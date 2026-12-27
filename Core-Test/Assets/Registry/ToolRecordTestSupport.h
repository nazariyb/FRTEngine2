#pragma once

// Piece R's tool-backed test records (M9c decisions 30, 36-38): a game importer, "Test.ToolRecords" (".rtool" files, frt.Raw
// records), that runs an external tool through the dev seams - its Translate step and its tool, "FakeTool", named by
// SetTranslateRowForTest (CScopedToolRecords), the tool itself S0's CFakeExternalTool set through
// CExternalTools::SetToolForTest - and analyzes as a tool importer does (Model.Blender's Analyze, decisions 28 and 37):
// - its tool unavailable (GetStatus): ImporterUnavailable, with IMP010 (a warning, DescribeToolUnavailable's text) and the
//   label index's sub-entries when it has the file's, else none;
// - available, and the label index has the file's labels: one `part:<name>` frt.Raw sub-entry per label, each with an edge to
//   the record's own sibling `part:` before it (so a sub-entry's edge is there to keep), and a warning on the last one;
// - available, without the file's labels: LabelsPending, no sub-entries.
// The label index is CToolLabels: the labels an export found, by the file's mount path and its bytes (a stand-in for
// ToolLabelIndex's stat key, which piece S writes at the Translate's commit). The importer's Translate reads the source and
// records its "label <name>" lines there - or fails, while ToolRecordsState().bTranslateFails is set or for a "fail" line -
// so an EnsureTranslate followed by a re-analysis gives the record its labels. It names no builds (GetBuilds empty): the
// cases plan, translate and analyze, and build nothing - unless bMainBuild names Core's Raw builder for the main asset (a
// cook's member: the cook report's toolVersion case), or bPartBuilds one of what the export gave (ToolPartBuilder_T). Its
// counters (Analyzes, Translates) say what ran. Dev builds only.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/Builders/TestBuilders.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/RawBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Tools/FakeExternalTool.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Platform/FileSystem.h"
#include "Reflect/TypeRegistry.h"


namespace frt::test::tool_records
{
inline constexpr FStringLiteral ImporterName = "Test.ToolRecords";
inline constexpr FStringLiteral TranslateBuilderName = "Translate:Test.ToolRecords";
inline constexpr FStringLiteral ToolName = "FakeTool";
inline constexpr FStringLiteral Extensions[] = { ".rtool" };
inline constexpr FStringLiteral kPartBuilderName = "Test.ToolPart";
inline constexpr FStringLiteral kLabelsValue = "Labels";   // what an export writes: a line for each label
inline constexpr FStringLiteral PartWarning = "Test.ToolRecords: the last part warns";


// What the importer did, and how its next Translate calls end.
struct SToolRecordsState
{
	std::atomic<uint32> Analyzes { 0u };
	std::atomic<uint32> Translates { 0u };
	std::atomic<uint32> SourcesRead { 0u };   // Translates that have read their source (before their hold)
	std::atomic<bool> bTranslateFails { false };
	// While set, a Translate that has read its source waits until the case clears it (at most 60 s, so a regression fails
	// instead of hanging): an export in flight of the bytes it read, which the case lets go of - an event, never a delay
	// (log decision 22). TranslatesHeld: those waiting now.
	std::atomic<bool> bHoldTranslate { false };
	std::atomic<uint32> TranslatesHeld { 0u };
	// While set, an Analyze that has asked its tool's status waits (at most 10 s) before it returns: a case changes the
	// tool's availability under an analysis that saw the other one.
	std::atomic<bool> bHoldAnalyze { false };
	std::atomic<uint32> AnalyzesHeld { 0u };
	// While set, a hit also declares the record's own hard edge to each part (an importer's AddOwnSubAssetEdge: "<file>#part:
	// <name>", field "Parts"), as a model declares its meshes and materials.
	std::atomic<bool> bOwnEdges { false };
	// While set, GetBuilds names Core's Raw builder for the main asset, so a cook builds and cooks it (M9c decision 41's
	// toolVersion in CookReport.json).
	std::atomic<bool> bMainBuild { false };
	// While set, GetBuilds names Test.ToolPart (ToolPartBuilder_T) for each part, and for the main asset where bMainBuild asks
	// for a build of that, so that a load of any of them ends Ready.
	std::atomic<bool> bPartBuilds { false };

	void Reset () noexcept
	{
		Analyzes.store(0u);
		Translates.store(0u);
		SourcesRead.store(0u);
		bTranslateFails.store(false);
		bHoldTranslate.store(false);
		TranslatesHeld.store(0u);
		bHoldAnalyze.store(false);
		AnalyzesHeld.store(0u);
		bOwnEdges.store(false);
		bMainBuild.store(false);
		bPartBuilds.store(false);
	}
};


inline SToolRecordsState& ToolRecordsState ()
{
	static SToolRecordsState state;
	return state;
}


// The label index stand-in: the labels the last export of a file found, with the bytes it was exported from.
class CToolLabels
{
public:
	void Set (FStringView MountPath, std::vector<uint8> Bytes, std::vector<FString> Labels)
	{
		const std::lock_guard lock(Mutex);
		Entries[FString(MountPath)] = SEntry { std::move(Bytes), std::move(Labels) };
	}

	// The labels of MountPath when they were exported from Bytes; nullopt otherwise (a miss: another version of the file).
	[[nodiscard]] std::optional<std::vector<FString>> Find (FStringView MountPath, std::span<const uint8> Bytes) const
	{
		const std::lock_guard lock(Mutex);
		const auto it = Entries.find(FString(MountPath));
		if (it == Entries.end() || it->second.Bytes.size() != Bytes.size()
			|| !std::equal(Bytes.begin(), Bytes.end(), it->second.Bytes.begin()))
		{
			return std::nullopt;
		}
		return it->second.Labels;
	}

	void Clear ()
	{
		const std::lock_guard lock(Mutex);
		Entries.clear();
	}

private:
	struct SEntry
	{
		std::vector<uint8> Bytes;
		std::vector<FString> Labels;
	};


	mutable std::mutex Mutex;
	std::map<FString, SEntry> Entries;
};


inline CToolLabels& ToolLabels ()
{
	static CToolLabels labels;
	return labels;
}

// The "label <name>" lines of Bytes, in order: the labels an export of such a file finds.
inline std::vector<FString> ParseLabels (std::span<const uint8> Bytes)
{
	std::vector<FString> labels;
	FStringView rest(reinterpret_cast<const char*>(Bytes.data()), static_cast<uint32>(Bytes.size()));
	while (!rest.IsEmpty())
	{
		FStringView line = rest.ConsumeToken('\n');
		line = line.TrimEnd();
		if (line.RemoveFromStart("label "))
		{
			labels.emplace_back(line);
		}
	}
	return labels;
}


class CToolRecordsImporter final : public assets::IAssetImporter
{
public:
	CToolRecordsImporter ()
	{
		Desc.Name = ImporterName;
		Desc.Extensions = Extensions;
		Desc.AnalyzeVersion = assets::SGuid {
			{ 0x6e, 0x21, 0x9a, 0x47, 0x3c, 0xd8, 0x4b, 0x05, 0x9f, 0x12, 0xa4, 0x7b, 0x30, 0xc6, 0x5e, 0x8d }
		};
		Desc.MainType = assets::EAssetTypeIndex::Raw;
		Desc.bAvailable = true;
	}

	[[nodiscard]] virtual const assets::SImporterDesc& GetInfo () const noexcept override { return Desc; }

	virtual bool Analyze (
		const assets::SAnalyzeInput& In,
		const assets::SResolvedSettings& /*Settings*/,
		assets::SAnalyzeResult& Out) const override
	{
		ToolRecordsState().Analyzes.fetch_add(1u, std::memory_order_acq_rel);
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(In.Path);
		if (!bytes)
		{
			return false;
		}
		const assets::SToolStatus status = assets::CExternalTools::Get().GetStatus(assets::GetExternalTool(Desc));
		if (SToolRecordsState& state = ToolRecordsState(); state.bHoldAnalyze.load(std::memory_order_acquire))
		{
			state.AnalyzesHeld.fetch_add(1u, std::memory_order_acq_rel);
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			while (state.bHoldAnalyze.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}
		const std::optional<std::vector<FString>> labels = ToolLabels().Find(In.FileMountPath, *bytes);
		if (!status.bAvailable)
		{
			Out.Status = assets::EImportStatus::ImporterUnavailable;
			SDiagnostic diagnostic;
			diagnostic.Code = assets::Imp010;
			diagnostic.Severity = ESeverity::Warning;
			diagnostic.Subject = In.FileMountPath;
			diagnostic.File = In.SourceFile;
			diagnostic.Message = assets::DescribeToolUnavailable(status);
			Out.Diagnostics.push_back(std::move(diagnostic));
		}
		if (labels.has_value())
		{
			for (size_t i = 0u; i < labels->size(); ++i)
			{
				const FString label = FString::Format("part:{}", (*labels)[i]);
				assets::SSubEntryDecl& sub = Out.SubEntries.emplace_back();
				sub.Label = label;
				sub.SubId = assets::MakeSubId(label);
				sub.Type = assets::GetReflectedTypeOf(assets::EAssetTypeIndex::Raw);
				if (ToolRecordsState().bOwnEdges.load(std::memory_order_acquire))
				{
					assets::SEdgeDecl& own = Out.Edges.emplace_back();
					own.TargetPath = FString::Format("{}#{}", In.FileMountPath, label);
					own.Flags = assets::EDepFlags::Hard | assets::EDepFlags::Declared;
					own.FieldPath = FString("Parts");
				}
				if (i > 0u)
				{
					assets::SEdgeDecl& edge = Out.Edges.emplace_back();
					edge.FromSub = sub.SubId;
					edge.TargetPath = FString::Format("{}#part:{}", In.FileMountPath, (*labels)[i - 1u]);
					edge.Flags = assets::EDepFlags::Declared;
					edge.FieldPath = FString::Format("Parts.{}", i);
				}
				if (i + 1u == labels->size() && status.bAvailable)
				{
					SDiagnostic warning;
					warning.Severity = ESeverity::Warning;
					warning.Subject = FString::Format("{}#{}", In.FileMountPath, label);
					warning.File = In.SourceFile;
					warning.Message = PartWarning;
					Out.Diagnostics.push_back(std::move(warning));
				}
			}
		}
		else if (status.bAvailable)
		{
			Out.Flags |= assets::ERecordFlags::LabelsPending;
		}
		return true;
	}

	virtual void GetBuilds (
		const assets::SAnalyzeResult& Analysis,
		std::vector<assets::SBuildRequest>& Out) const override
	{
		const bool bPartBuilds = ToolRecordsState().bPartBuilds.load(std::memory_order_acquire);
		if (ToolRecordsState().bMainBuild.load(std::memory_order_acquire))
		{
			Out.push_back(assets::SBuildRequest { bPartBuilds ? kPartBuilderName : assets::RawBuilderName, 0u });
		}
		if (bPartBuilds)
		{
			for (const assets::SSubEntryDecl& sub : Analysis.SubEntries)
			{
				Out.push_back(assets::SBuildRequest { kPartBuilderName, sub.SubId });
			}
		}
	}

	virtual assets::EBuildResult Translate (
		assets::IBuildContext& Context,
		const assets::SResolvedSettings& /*Settings*/,
		assets::SBuildOutputs& Out) const override
	{
		SToolRecordsState& state = ToolRecordsState();
		state.Translates.fetch_add(1u, std::memory_order_acq_rel);
		const std::span<const uint8> source = Context.ReadSource();
		state.SourcesRead.fetch_add(1u, std::memory_order_acq_rel);
		if (state.bHoldTranslate.load(std::memory_order_acquire))
		{
			state.TranslatesHeld.fetch_add(1u, std::memory_order_acq_rel);
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
			while (state.bHoldTranslate.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			state.TranslatesHeld.fetch_sub(1u, std::memory_order_acq_rel);
		}
		const FStringView text(reinterpret_cast<const char*>(source.data()), static_cast<uint32>(source.size()));
		if (state.bTranslateFails.load(std::memory_order_acquire) || text.StartsWith("fail\n")
			|| text.Contains("\nfail\n"))
		{
			SDiagnostic diagnostic;
			diagnostic.Code = assets::Build001;
			diagnostic.Severity = ESeverity::Error;
			diagnostic.Message = "Test.ToolRecords: asked to fail";
			Context.Report(diagnostic);
			return assets::EBuildResult::Failed;
		}
		std::vector<FString> labels = ParseLabels(source);
		std::vector<uint8>& value = Out.Add(kLabelsValue);
		for (const FString& label : labels)
		{
			const std::span<const uint8> labelBytes = label.View().AsBytes();
			value.insert(value.end(), labelBytes.begin(), labelBytes.end());
			value.push_back('\n');
		}
		ToolLabels().Set(
			Context.GetAsset().MountPath.View(), std::vector<uint8>(source.begin(), source.end()), std::move(labels));
		return assets::EBuildResult::Ok;
	}

private:
	assets::SImporterDesc Desc {};
};


#if FRT_WITH_DEV_TOOLS
/**
 * What the export gave, as frt.Raw. Like the builds of every tool importer that ships, it reads its record's Translate step
 * and never the tool's file, so a load finds its output current without a worker. (Core's Raw builder reads the file: a step
 * of it over a tool's file goes to a worker, and needs the Translate step again, at each new revision of the registry.)
 */
class ToolPartBuilder_T final : public test::CTestBuilderBase
{
public:
	ToolPartBuilder_T () noexcept
		: CTestBuilderBase(test::detail::MakeTestBuilderInfo(kPartBuilderName, "5b0e6c1f9a2d4d37b84c7e1f3a6d9025"))
	{}

	virtual assets::EBuildResult Build (
		assets::IBuildContext& Context,
		const assets::SResolvedSettings& /*Settings*/,
		assets::SBuildOutputs& Out) const override
	{
		CountBuild();
		assets::SBlobView labels;
		switch (Context.GetIntermediate(kLabelsValue, labels))
		{
			case assets::EInputResult::Ok: break;
			case assets::EInputResult::NotReady: return assets::EBuildResult::NeedInputs;
			case assets::EInputResult::Missing:
			case assets::EInputResult::Failed: return assets::EBuildResult::Failed;   // the context reported why
		}
		assets::WriteRawOutputs(labels.Bytes, Out);
		return assets::EBuildResult::Ok;
	}
};


/**
 * The importer registered as a game importer with its parts' builder, its Translate step and its tool named by the seam,
 * the fake tool in place, the label index and the counters empty - for a case's scope: everything is withdrawn, and the
 * tools reset (CExternalTools::ResetForTest), however the case ends.
 */
class CScopedToolRecords
{
public:
	CScopedToolRecords ()
	{
		ToolRecordsState().Reset();
		ToolLabels().Clear();
		reflect::SRegisterContext context;
		context.ModuleName = "Core-Test.ToolRecords";
		for (uint8& byte : context.CodeStamp.Bytes)
		{
			byte = 0x5Du;
		}
		bRegistered = assets::CBuilderRegistry::Get().RegisterModule(PartBuilder, context)
			&& assets::RegisterGameImporter(Importer, context);
		assets::SBuilderKeyVersion version;
		version.Version = assets::SGuid {
			{ 0x2a, 0x93, 0x5c, 0x1e, 0x77, 0x40, 0x4d, 0xb8, 0x8e, 0x05, 0xc1, 0x6f, 0x29, 0xd3, 0x4a, 0x70 }
		};
		assets::SetTranslateRowForTest(ImporterName, TranslateBuilderName, version, ToolName);
		assets::CExternalTools::Get().SetToolForTest(&Tool);
	}

	~CScopedToolRecords ()
	{
		assets::CExternalTools::Get().ResetForTest();
		assets::SetTranslateRowForTest(FStringView(), FStringView(), assets::SBuilderKeyVersion {});
		(void)assets::CBuilderRegistry::Get().Unregister(PartBuilder);
		if (bRegistered)
		{
			(void)assets::UnregisterGameImporter(Importer);
		}
		ToolLabels().Clear();
		ToolRecordsState().Reset();
	}

	CScopedToolRecords (const CScopedToolRecords&) = delete;
	CScopedToolRecords& operator= (const CScopedToolRecords&) = delete;

	[[nodiscard]] bool IsRegistered () const noexcept { return bRegistered; }

	CToolRecordsImporter Importer;
	ToolPartBuilder_T PartBuilder;
	CFakeExternalTool Tool { ToolName };
	bool bRegistered = false;
};
#endif
}
