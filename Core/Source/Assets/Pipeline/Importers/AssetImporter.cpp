#include "Assets/Pipeline/Importers/AssetImporter.h"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <type_traits>
#include <unordered_set>
#include <utility>

#include "Asserts.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "BuildConfig.h"
#include "Assets/Meta/MetaTypes.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/RawBuilder.h"
#include "Assets/Pipeline/Importers/CsvTableImporter.h"
#include "Assets/Pipeline/Importers/DocumentImporter.h"
#include "Assets/Pipeline/Importers/ImporterUtils.h"
#include "Assets/Registry/RegistryTables.h"
#include "Containers/StringMap.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"
#include "Unicode/Ascii.h"


namespace frt::assets
{
namespace importers
{
namespace
{
/**
 * Raw (fonts, the Raw lists of the rule files): the file is its own payload, so Analyze has nothing to read and
 * records no tags (§7.11). Its record exists so the cook can find the file and references can resolve to it. Its build
 * is the Raw builder's (M7 decision 21: Core's importers name their own builds).
 */
class CRawImporter final : public IAssetImporter
{
public:
	virtual const SImporterDesc& GetInfo () const noexcept override
	{
		static const SImporterDesc* const desc = FindImporter("Raw");
		return *desc;
	}

	virtual bool Analyze (
		const SAnalyzeInput& /*In*/,
		const SResolvedSettings& /*Settings*/,
		SAnalyzeResult& /*Out*/) const override
	{
		return true;
	}

	virtual void GetBuilds (const SAnalyzeResult& /*Analysis*/, std::vector<SBuildRequest>& Out) const override
	{
		Out.push_back(SBuildRequest { RawBuilderName, 0u });
	}
};
}


const IAssetImporter& GetRawImporter () noexcept
{
	static const CRawImporter importer;
	return importer;
}

bool IsValidRowKey (FStringView Key) noexcept
{
	constexpr uint32 MaxRowKeyLength = 63u;
	if (Key.IsEmpty() || Key.Len() > MaxRowKeyLength || !(ascii::IsAlpha(Key[0]) || Key[0] == '_'))
	{
		return false;
	}
	for (uint32 i = 1u; i < Key.Len(); ++i)
	{
		const char ch = Key[i];
		if (!(ascii::IsAlnum(ch) || ch == '_' || ch == '.' || ch == '-'))
		{
			return false;
		}
	}
	return true;
}

std::optional<uint64> ParseRowIdPin (FStringView Text) noexcept
{
	constexpr uint32 PinTextLength = 17u;   // '$' + 16 hex digits
	if (Text.Len() != PinTextLength || Text[0] != '$')
	{
		return std::nullopt;
	}
	const FStringView digits = Text.RightChop(1u);
	for (uint32 i = 0u; i < digits.Len(); ++i)
	{
		if (!ascii::IsHexDigit(digits[i]))
		{
			return std::nullopt;
		}
	}
	return digits.ToUInt64(16u);
}

CTableRowIds::CTableRowIds (size_t Rows)
{
	Keys.reserve(Rows);
	Ids.reserve(Rows);
}

bool CTableRowIds::AcceptKey (
	FStringView Key,
	uint32 KeyLine,
	uint32 KeyColumn,
	FStringView FieldPath,
	const SAnalyzeInput& In,
	std::vector<SDiagnostic>& Out)
{
	const auto report = [&] (FString Message)
	{
		SDiagnostic diagnostic = MakeFileDiagnostic(In, ESeverity::Error, std::move(Message), Row001);
		diagnostic.Line = KeyLine;
		diagnostic.Column = KeyColumn;
		diagnostic.FieldPath = FString(FieldPath);
		Out.push_back(std::move(diagnostic));
		return false;
	};
	if (!IsValidRowKey(Key))
	{
		return report(
			FString::Format("the row key '{}' is not [A-Za-z_][A-Za-z0-9_.-]{{0,62}}: the row is not registered", Key));
	}
	const auto [caseTwin, bNewKey] = Keys.try_emplace(FString(Key), FString(Key));
	if (!bNewKey)
	{
		return report(FString::Format(
			"the row keys '{}' and '{}' differ only in case: the second is not registered", caseTwin->second, Key));
	}
	return true;
}

bool CTableRowIds::AcceptValue (
	FStringView Key,
	reflect::HDataNode Value,
	FStringView FieldPath,
	const SAnalyzeInput& In,
	std::vector<SDiagnostic>& Out)
{
	if (Value.IsMap() || Value.IsNull() || !Value.IsValid())
	{
		return true;
	}
	SDiagnostic diagnostic = MakeFileDiagnostic(
		In, ESeverity::Error, FString::Format("the row '{}' is no map of its fields: it is not registered", Key),
		Data009);
	diagnostic.Line = Value.GetLine();
	diagnostic.Column = Value.GetColumn();
	diagnostic.FieldPath = FString(FieldPath);
	Out.push_back(std::move(diagnostic));
	return false;
}

std::optional<CTableRowIds::SRowId> CTableRowIds::AssignId (
	FStringView Key,
	uint32 KeyLine,
	uint32 KeyColumn,
	reflect::HDataNode Pin,
	FStringView FieldPath,
	const SAnalyzeInput& In,
	std::vector<SDiagnostic>& Out)
{
	SRowId id { MakeSubId(FString::Format("row:{}", Key)), false };
	if (Pin.IsValid() && !Pin.IsNull())
	{
		const std::optional<uint64> pinned = Pin.IsScalar() ? ParseRowIdPin(Pin.GetText()) : std::nullopt;
		if (!pinned)
		{
			SDiagnostic diagnostic = MakeFileDiagnostic(
				In, ESeverity::Error,
				FString::Format(
					"the row '{}' has a malformed $id pin (expected $ and 16 hex digits): the row is not registered",
					Key),
				Row001);
			diagnostic.Line = Pin.GetLine();
			diagnostic.Column = Pin.GetColumn();
			diagnostic.FieldPath = FString::Format("{}.$id", FieldPath);
			Out.push_back(std::move(diagnostic));
			return std::nullopt;
		}
		id = SRowId { *pinned != 0u ? *pinned : 1u, true };
	}
	const auto [existing, bNewId] = Ids.try_emplace(id.SubId, FString(Key));
	if (!bNewId)
	{
		SDiagnostic diagnostic = MakeFileDiagnostic(
			In, ESeverity::Error,
			FString::Format(
				"the rows '{}' and '{}' have the same id {:016x}: the second is not registered", existing->second, Key,
				id.SubId),
			Row001);
		diagnostic.Line = KeyLine;
		diagnostic.Column = KeyColumn;
		diagnostic.FieldPath = FString(FieldPath);
		Out.push_back(std::move(diagnostic));
		return std::nullopt;
	}
	return id;
}

SDiagnostic MakeFileDiagnostic (const SAnalyzeInput& In, ESeverity Severity, FString Message, uint32 Code)
{
	SDiagnostic diagnostic;
	diagnostic.Severity = Severity;
	diagnostic.Code = Code;
	diagnostic.Subject = In.FileMountPath;
	diagnostic.File = In.SourceFile;
	diagnostic.Message = std::move(Message);
	return diagnostic;
}

std::optional<std::vector<uint8>> ReadWholeFileHashed (const SAnalyzeInput& In, SAnalyzeResult& Out, uint64 MaxBytes)
{
	const auto tooLarge = [&] (uint64 Size)
	{
		Out.Diagnostics.push_back(MakeFileDiagnostic(
			In, ESeverity::Error,
			FString::Format(
				"the file is {} bytes, more than the {} bytes this "
				"importer reads whole: not analyzed (a file of another kind under this extension?)",
				Size, MaxBytes)));
		return std::nullopt;
	};
	if (const std::optional<platform::SFileStat> stat = platform::Stat(In.Path);
		stat.has_value() && !stat->bDirectory && stat->Size > MaxBytes)
	{
		return tooLarge(stat->Size);
	}
	std::vector<uint8> bytes;
	hash::CContentHasher hasher;
	uint64 total = 0u;
	const platform::EStableRead read = platform::ReadFileChunksStable(In.Path, [&] (std::span<const uint8> Chunk)
	{
		total += Chunk.size();
		if (total <= MaxBytes)   // a file that grew past the cap after the stat is not buffered further
		{
			bytes.insert(bytes.end(), Chunk.begin(), Chunk.end());
		}
		hasher.Update(Chunk);
	});
	if (read == platform::EStableRead::Stable && total > MaxBytes)
	{
		return tooLarge(total);
	}
	if (read == platform::EStableRead::Stable)
	{
		Out.ContentHash = hasher.Finalize();
		return bytes;
	}
	if (read == platform::EStableRead::Changed)
	{
		Out.bSourceChanged = true;
		Out.Diagnostics.push_back(MakeFileDiagnostic(
			In, ESeverity::Error,
			FString::Format(
				"the file changed while it was read ({}): analyze it again once it settles",
				FString::FromPath(In.Path))));
	}
	else
	{
		Out.Diagnostics.push_back(
			MakeFileDiagnostic(In, ESeverity::Error, FString::Format("cannot read {}", FString::FromPath(In.Path))));
	}
	return std::nullopt;
}

std::optional<FString> DecodeSourceText (std::vector<uint8>&& Bytes, const SAnalyzeInput& In, SAnalyzeResult& Out)
{
	if (Bytes.size() > 0xFFFFFFFFull)
	{
		// FString's length is 32-bit: never parse a truncated text that was hashed whole.
		Out.Diagnostics.push_back(
			MakeFileDiagnostic(In, ESeverity::Error, "the file is larger than 4 GiB: not analyzed"));
		return std::nullopt;
	}
	FString raw(FStringView(reinterpret_cast<const char*>(Bytes.data()), static_cast<uint32>(Bytes.size())));
	Bytes = {};
	std::optional<FString> text = platform::DecodeTextFile(std::move(raw));
	if (!text)
	{
		Out.Diagnostics.push_back(MakeFileDiagnostic(
			In, ESeverity::Error, "the file starts with a UTF-16 byte order mark but has an odd number of bytes"));
	}
	return text;
}

std::optional<FString> ResolveRelativeReference (
	FStringView FileMountPath,
	FStringView Reference,
	EReferenceProblem* OutProblem)
{
	return ResolveFolderReference(GetMountPathParent(FileMountPath), Reference, OutProblem);
}

std::optional<FString> ResolveFolderReference (
	FStringView FolderMountPath,
	FStringView Reference,
	EReferenceProblem* OutProblem)
{
	const auto fail = [OutProblem] (EReferenceProblem Problem) -> std::optional<FString>
	{
		if (OutProblem != nullptr)
		{
			*OutProblem = Problem;
		}
		return std::nullopt;
	};
	if (Reference.IsEmpty() || Reference[0] == '/' || Reference[0] == '\\' || Reference.Contains(':'))
	{
		return fail(EReferenceProblem::NotRelative);
	}
	std::optional<FString> path = ResolveMountPath(FolderMountPath, Reference);
	if (!path)
	{
		return fail(EReferenceProblem::LeavesMount);
	}
	if (OutProblem != nullptr)
	{
		*OutProblem = EReferenceProblem::None;
	}
	return path;
}

FStringLiteral DescribeReferenceProblem (EReferenceProblem Problem) noexcept
{
	switch (Problem)
	{
		case EReferenceProblem::NotRelative:
			return "it is not a path relative to the file's folder (an absolute path, a drive or a URI scheme)";
		case EReferenceProblem::LeavesMount: return "it climbs above the mount root";
		default: return "it names no file";
	}
}

void AddOwnSubAssetEdge (SAnalyzeResult& Out, FStringView FileMountPath, FStringView Label, FString FieldPath)
{
	SEdgeDecl& edge = Out.Edges.emplace_back();
	edge.TargetPath.Reserve(FileMountPath.Len() + 1u + Label.Len());
	edge.TargetPath += FileMountPath;
	edge.TargetPath += '#';
	edge.TargetPath += Label;
	edge.Flags = EDepFlags::Hard | EDepFlags::Declared;
	edge.FieldPath = std::move(FieldPath);
}

bool NamesOwnSubAsset (const SEdgeDecl& Edge, FStringView FileMountPath, FStringView Label) noexcept
{
	const FStringView path = Edge.TargetPath.View();
	return !Edge.Target.IsValid() && Edge.TargetName.IsEmpty() && path.Len() == FileMountPath.Len() + 1u + Label.Len()
		&& path[FileMountPath.Len()] == '#' && path.RightChop(FileMountPath.Len() + 1u) == Label
		&& path.Left(FileMountPath.Len()).Equals<ESearchCase::IgnoreCase>(FileMountPath);
}
}


namespace
{
// ImporterTable's available rows, in its order: GetAssetImporters()[i].GetInfo() is GetImporters()[i].
const IAssetImporter* const* GetImporterList () noexcept
{
	static const IAssetImporter* const list[] = {
		&importers::GetTextureImporter(),
		&importers::GetGltfImporter(),
		&importers::GetLegacyMaterialImporter(),
		&importers::GetLegacyInputImporter(),
		&importers::GetRawImporter(),
		&importers::GetDocumentImporter(),
		&importers::GetCsvTableImporter(),
		&importers::GetPsdImporter(),
		&importers::GetKritaImporter(),
		&importers::GetBlenderImporter(),
	};
	return list;
}

constexpr uint32 ImporterCount = 10u;

// Fills what the conventions of SAnalyzeResult ask and an importer may leave out.
void CompleteDiagnostics (const SAnalyzeInput& In, SAnalyzeResult& Out)
{
	for (SDiagnostic& diagnostic : Out.Diagnostics)
	{
		if (diagnostic.Subject.IsEmpty())
		{
			diagnostic.Subject = In.FileMountPath;
		}
		if (diagnostic.File.IsEmpty())
		{
			diagnostic.File = In.SourceFile;
		}
	}
}

#if FRT_BUILD_DEBUG
// An importer emits exactly the keys its type declares (AssetTypes.h): a key outside the table would be dropped
// or mistyped by the store.
void CheckTags (reflect::TypeId Type, const std::vector<STagDecl>& Tags)
{
	for (const STagDecl& tag : Tags)
	{
		const std::optional<uint32> key = FindTagKey(Type, tag.Key);
		frt_assert(key.has_value() && GetTagKeys(Type)[*key].Type == tag.Value.Type);
	}
}
#endif

template <typename TResult>
void AppendRecordUpsertImpl (
	TResult&& Result,
	const SEffectiveFileSettings& Settings,
	FStringView FileMountPath,
	SRegistryDelta& Delta,
	const SGuid& Guid,
	const SAssetMeta* Meta)
{
	constexpr bool bMove = !std::is_lvalue_reference_v<TResult>;
	const auto take = [] (auto& Member) -> decltype(auto)
	{
		if constexpr (bMove)
		{
			return std::move(Member);
		}
		else
		{
			return static_cast<const std::remove_reference_t<decltype(Member)>&>(Member);
		}
	};

	SRecordUpsert& record = Delta.RecordUpserts.emplace_back();
	record.FileMountPath = FString(FileMountPath);
	record.Guid = Guid.IsValid() ? Guid : MakeProvisionalGuid(FileMountPath);
	record.Type = Result.Type;
	record.AssetType = Result.AssetType;
	if (Settings.Importer != nullptr)
	{
		record.Importer = FString(Settings.Importer->Name);
		// M9c decision 37: an ImporterUnavailable record of an importer that runs an external tool (the tool missing on this
		// machine) is stamped too, its ToolTerm saying so, so a scan analyzes it again exactly when the tool appears. One of a
		// row with no implementation in this build stays unstamped, analyzed again at every scan.
		if (Result.Status == EImportStatus::Analyzed || Result.Status == EImportStatus::AnalyzeFailed
			|| (Result.Status == EImportStatus::ImporterUnavailable && !GetExternalTool(*Settings.Importer).IsEmpty()))
		{
			record.AnalyzeStamp = MakeRecordAnalyzeStamp(*Settings.Importer, Settings.Settings.AnalyzeHash);
		}
	}
	record.Flags = Result.Flags;
	// Read through a redirect: the document (Result), or its settings, one of which named an enum entry by a former name.
	if (Result.bThroughRedirect || Settings.bSettingsThroughRedirect)
	{
		record.Flags |= ERecordFlags::LoadedThroughRedirect;
	}
	if (Result.bComputedTagsDeferred)
	{
		record.Flags |= ERecordFlags::TagsPending;
	}
	record.CookRule = Settings.CookRule;
	record.Chunk = Settings.Chunk;
	record.RuleLabels = Settings.RuleLabels;
	record.AuthoredLabels = Settings.AuthoredLabels;
	if ((Result.Flags & ERecordFlags::Primary) != ERecordFlags::None)
	{
		record.PrimaryName = Result.PrimaryName;
	}
	record.ImportStatus = Result.Status;
	record.Tags = take(Result.Tags);
	record.SubEntries = take(Result.SubEntries);
	record.Edges = take(Result.Edges);
	record.Companions = take(Result.Companions);
	if (record.AssetType == EAssetTypeIndex::DataTable)
	{
		record.RowType = Result.RowType;
	}
	SetBundleDecls(record);
	AppendRenamedSubAliases(record.Guid, record.SubEntries, record.Aliases);
	if (Meta != nullptr)
	{
		for (const SGuid& alias : Meta->Aliases)
		{
			record.Aliases.push_back(SAssetId { alias, 0u });
		}
		record.FormerPaths = Meta->FormerPaths;
		record.FormerNames = Meta->FormerNames;
	}

	Delta.ProblemClears.push_back(SProblemsClear { FString(FileMountPath), EProblemSource::Analyze });
	// One set per subject, subjects in their first diagnostic's order, diagnostics in theirs (a map from subject
	// to its set keeps a file with thousands of subjects linear).
	TStringMap<size_t> setOf;
	for (auto& diagnostic : Result.Diagnostics)
	{
		const auto [it, bInserted] = setOf.try_emplace(diagnostic.Subject, Delta.Problems.size());
		if (bInserted)
		{
			SProblemsSet& added = Delta.Problems.emplace_back();
			added.Subject = diagnostic.Subject;
			added.Source = EProblemSource::Analyze;
		}
		Delta.Problems[it->second].Diagnostics.push_back(take(diagnostic));
	}
}
}


std::optional<SAnalyzeInput> SAnalyzeInput::FromMount (const SMount& Mount, FStringView FileMountPath)
{
	FStringView mountName;
	FStringView relative;
	if (!IsWellFormedMountPath(FileMountPath) || !SplitMountPath(FileMountPath, mountName, relative)
		|| relative.IsEmpty() || !mountName.Equals<ESearchCase::IgnoreCase>(Mount.Name.View()))
	{
		return std::nullopt;
	}
	std::optional<std::filesystem::path> path = Mount.ToAbsolute(relative);
	if (!path.has_value())
	{
		return std::nullopt;
	}
	SAnalyzeInput input;
	input.FileMountPath = JoinMountPath(Mount.Name, relative);   // the mount's own spelling of its name
	input.Path = std::move(*path);
	input.SourceFile = Mount.GetSourceFile(relative);
	return input;
}

std::span<const IAssetImporter* const> GetAssetImporters () noexcept
{
	return std::span<const IAssetImporter* const>(GetImporterList(), ImporterCount);
}

const IAssetImporter* FindAssetImporter (const SImporterDesc& Importer) noexcept
{
	for (const IAssetImporter* importer : GetAssetImporters())
	{
		if (&importer->GetInfo() == &Importer)
		{
			return importer;
		}
	}
	// A game importer's row (M6 decision 2, ImporterTable.h): its module's object implements it, so AnalyzeFile runs it
	// rather than recording the file ImporterUnavailable.
	return FindGameImporter(Importer);
}

const IAssetImporter* FindAssetImporter (FStringView Name) noexcept
{
	const SImporterDesc* desc = FindImporter(Name);
	return desc != nullptr ? FindAssetImporter(*desc) : nullptr;
}

bool AnalyzeFile (const SAnalyzeInput& In, const SEffectiveFileSettings& Settings, SAnalyzeResult& Out)
{
	Out.Reset();
	if (Settings.Importer == nullptr)
	{
		return false;
	}
	Out.AssetType = Settings.Importer->GetMainType(GetMountPathLeaf(In.FileMountPath));
	Out.Type = GetReflectedTypeOf(Out.AssetType);

	const IAssetImporter* importer = FindAssetImporter(*Settings.Importer);
	if (importer == nullptr)
	{
		Out.Status = EImportStatus::ImporterUnavailable;
		Out.Diagnostics.push_back(importers::MakeFileDiagnostic(
			In, ESeverity::Info,
			FString::Format("the importer {} is not available in this build", Settings.Importer->Name)));
		return false;
	}

	const bool bAnalyzed = importer->Analyze(In, Settings.Settings, Out);
	// An ImporterUnavailable the importer set is its own verdict (M9c decisions 36 and 37): the external tool it runs is
	// missing on this machine. The record is registered, explained (its IMP010), stamped (AppendRecordUpsert), never built and
	// never dropped, whatever Analyze returned: the file is analyzed as far as this machine can. Only an importer that runs a
	// tool has that verdict (the cross-piece review's layering-2): any other's status - a game importer's included - is set
	// from Analyze's result as before M9c, so no record without a tool is ImporterUnavailable with an implementation, which
	// GetRecordBuildPlan would plan builds for and AppendRecordUpsert would leave unstamped.
	const bool bToolMissing =
		Out.Status == EImportStatus::ImporterUnavailable && !GetExternalTool(*Settings.Importer).IsEmpty();
	if (!bToolMissing)
	{
		Out.Status = bAnalyzed ? EImportStatus::Analyzed : EImportStatus::AnalyzeFailed;
	}
	if (!bAnalyzed && !bToolMissing)
	{
		bool bReported = false;
		for (const SDiagnostic& diagnostic : Out.Diagnostics)
		{
			bReported = bReported || diagnostic.Severity != ESeverity::Info;
		}
		if (!bReported)
		{
			Out.Diagnostics.push_back(importers::MakeFileDiagnostic(
				In, ESeverity::Error,
				FString::Format("the {} importer could not analyze the file", Settings.Importer->Name)));
		}
	}
	CompleteDiagnostics(In, Out);
#if FRT_BUILD_DEBUG
	CheckTags(Out.Type, Out.Tags);
	for (const SSubEntryDecl& sub : Out.SubEntries)
	{
		CheckTags(sub.Type, sub.Tags);
	}
#endif
	return bAnalyzed || bToolMissing;
}

void RemoveSubEntries (SAnalyzeResult& Result, FStringView FileMountPath, TFunctionRef<bool(reflect::TypeId)> Keep)
{
	std::vector<uint64> removed;
	std::vector<FString> removedLabels;
	std::vector<FString> removedSubjects;
	std::erase_if(Result.SubEntries, [&] (const SSubEntryDecl& Sub)
	{
		if (Keep(Sub.Type))
		{
			return false;
		}
		removed.push_back(Sub.SubId);
		removedLabels.push_back(Sub.Label);
		removedSubjects.push_back(FString(FileMountPath) + "#" + Sub.Label);
		return true;
	});
	if (removed.empty())
	{
		return;
	}
	// The record's own use of a removed sub-asset (importers::AddOwnSubAssetEdge) goes with it: no record is left to name.
	std::erase_if(Result.Edges, [&] (const SEdgeDecl& Edge)
	{
		return std::any_of(
			removedLabels.begin(), removedLabels.end(),
			[&] (const FString& Label) { return importers::NamesOwnSubAsset(Edge, FileMountPath, Label); });
	});
	for (SEdgeDecl& edge : Result.Edges)
	{
		if (edge.FromSub != 0u && std::find(removed.begin(), removed.end(), edge.FromSub) != removed.end())
		{
			edge.FromSub = 0u;
		}
	}
	std::erase_if(Result.Diagnostics, [&] (const SDiagnostic& Diagnostic)
	{
		return std::find(removedSubjects.begin(), removedSubjects.end(), Diagnostic.Subject) != removedSubjects.end();
	});
}

bool AreLabelsUnknown (const SAnalyzeResult& Result) noexcept
{
	return Result.SubEntries.empty()
		&& (HasAnyFlags(Result.Flags, ERecordFlags::LabelsPending)
			|| Result.Status == EImportStatus::ImporterUnavailable);
}

// Starts the older label of a sub-asset that steps aside (OrderSubAssetRenames): no file's label starts so.
constexpr FStringLiteral kAsideLabelStart = "\x1F";

std::vector<std::pair<FString, FString>> OrderSubAssetRenames (std::vector<std::pair<FString, FString>> Renames)
{
	std::map<FString, FString> olderOf;
	std::set<FString> olders;
	for (const auto& [label, older] : Renames)
	{
		olderOf.emplace(label, older);
		olders.insert(older);
	}
	const bool bIndependent = olderOf.size() == Renames.size() && olders.size() == Renames.size()
		&& std::none_of(Renames.begin(), Renames.end(), [&olderOf] (const std::pair<FString, FString>& Entry)
	{
		return olderOf.contains(Entry.second);
	});
	if (bIndependent)
	{
		return Renames;
	}
	std::vector<std::pair<FString, FString>> ordered;
	std::set<FString> done;
	for (const auto& start : olderOf)
	{
		// From a label to the one whose id it wants, which has to give that id up before, and so on to the last of them.
		std::vector<FString> chain;
		std::optional<FString> aside;
		for (auto next = olderOf.find(start.first); next != olderOf.end() && !done.contains(next->first);
			next = olderOf.find(next->second))
		{
			if (std::find(chain.begin(), chain.end(), next->first) != chain.end())
			{
				// A swap, or a longer circle: one of its sub-assets steps aside, so that the last can take its id.
				if (next->first != next->second)
				{
					aside = next->first;
					ordered.emplace_back(next->first, FString::Format("{}{}", kAsideLabelStart, next->first));
				}
				break;
			}
			chain.push_back(next->first);
		}
		for (auto label = chain.rbegin(); label != chain.rend(); ++label)
		{
			FStringView key = *label;
			if (aside == *label)
			{
				(void)key.RemoveFromStart("row:");   // "row:<key>" finds only a row that has its key's own id
			}
			ordered.emplace_back(FString(key), olderOf.at(*label));
			done.insert(*label);
		}
	}
	return ordered;
}

void ApplySubAssetOverrides (
	SAnalyzeResult& Result,
	const SAnalyzeInput& In,
	const SAssetMeta& Meta,
	FStringView MetaFile,
	bool bLabelsUnknown)
{
	const reflect::HDataNode root = Meta.SubAssets.GetRoot();
	if (!root.IsMap())
	{
		return;
	}
	SAnalyzeInput metaInput = In;
	metaInput.SourceFile = FString(MetaFile);
	const auto warn = [&] (const reflect::SDataChild& Entry, FStringView Section, FString Message)
	{
		SDiagnostic diagnostic = importers::MakeFileDiagnostic(metaInput, ESeverity::Warning, std::move(Message));
		diagnostic.Line = Entry.KeyLine;
		diagnostic.Column = Entry.KeyColumn;
		diagnostic.FieldPath = FString::Format("SubAssets.{}.{}", Section, Entry.Key);
		Result.Diagnostics.push_back(std::move(diagnostic));
	};
	// M9c (decision 30; R's observation): a result whose labels this machine does not know yet (bLabelsUnknown, AreLabelsUnknown
	// before the Types filter) - LabelsPending, its export not made, or ImporterUnavailable, its tool missing (or its importer
	// not in this build: AnalyzeFile) - has no sub-entry for an entry to name, which says nothing of the file: the registry
	// keeps a pending record's parts with their remap edges, and the labels come with the export. Such an entry is no "the file
	// has no sub-asset"; a malformed one still warns, and an unavailable result that has labels (a label index hit) checks its
	// entries against them, also when the Types filter removed them all.
	// A sub-asset by its label; a table row also as "row:<key>" (§3.6: a CSV row renamed in its meta, "row:New": "row:Old",
	// keeps the id of row:Old, MakeSubId("row:Old")), when the row has its key's own id.
	const auto findSub = [&Result] (FStringView Label) -> SSubEntryDecl*
	{
		const auto found = std::find_if(
			Result.SubEntries.begin(), Result.SubEntries.end(),
			[Label] (const SSubEntryDecl& Sub) { return Sub.Label == Label; });
		if (found != Result.SubEntries.end())
		{
			return &*found;
		}
		FStringView key = Label;
		if (!key.RemoveFromStart("row:"))
		{
			return nullptr;
		}
		const uint64 rowId = MakeSubId(Label);
		const auto row = std::find_if(
			Result.SubEntries.begin(), Result.SubEntries.end(),
			[key, rowId] (const SSubEntryDecl& Sub) { return Sub.Label == key && Sub.SubId == rowId; });
		return row != Result.SubEntries.end() ? &*row : nullptr;
	};

	if (const reflect::HDataNode renamed = root.FindChild("Renamed"); renamed.IsMap())
	{
		std::vector<std::pair<FString, FString>> renames;
		std::map<FString, reflect::SDataChild> entries;
		for (const reflect::SDataChild& entry : renamed.GetChildren())
		{
			const std::optional<FStringView> oldLabel = entry.Value.AsText();
			if (!oldLabel.has_value() || oldLabel->IsEmpty())
			{
				warn(
					entry, "Renamed",
					FString::Format("SubAssets.Renamed: '{}' must name the label whose id it keeps", entry.Key));
				continue;
			}
			renames.emplace_back(FString(entry.Key), FString(*oldLabel));
			entries.emplace(FString(entry.Key), entry);
		}
		std::unordered_set<uint64> ids;
		for (const SSubEntryDecl& sub : Result.SubEntries)
		{
			ids.insert(sub.SubId != 0u ? sub.SubId : MakeSubId(sub.Label));
		}
		std::map<FString, FString> keptFrom;   // by the label of the file: the older label whose id it has
		for (const auto& [label, oldLabel] : OrderSubAssetRenames(std::move(renames)))
		{
			SSubEntryDecl* const sub = findSub(label);
			const bool bAside = oldLabel.StartsWith(kAsideLabelStart);   // the step after it speaks for the entry
			const auto named = entries.find(label);
			const reflect::SDataChild& entry =
				named != entries.end() ? named->second : entries.at(FString("row:") + label);
			if (sub == nullptr)
			{
				if (!bLabelsUnknown && !bAside)
				{
					warn(
						entry, "Renamed",
						FString::Format("SubAssets.Renamed: the file has no sub-asset '{}'", entry.Key));
				}
				continue;
			}
			const uint64 current = sub->SubId != 0u ? sub->SubId : MakeSubId(sub->Label);
			const uint64 kept = MakeSubId(oldLabel);
			if (kept == current)
			{
				continue;
			}
			if (ids.contains(kept))
			{
				warn(
					entry, "Renamed",
					FString::Format(
						"SubAssets.Renamed: '{}' cannot keep the id of '{}', which another sub-asset has", entry.Key,
						oldLabel));
				continue;
			}
			ids.erase(current);
			ids.insert(kept);
			for (SEdgeDecl& edge : Result.Edges)
			{
				edge.FromSub = edge.FromSub == current ? kept : edge.FromSub;
			}
			sub->SubId = kept;
			keptFrom.insert_or_assign(sub->Label, oldLabel);
		}
		// A path leads to the sub-asset that has the id of its label. Where a label gave its id to another sub-asset (a chain
		// of renames, a swap), the record's own use of it is spelled with the older label, whose id it has.
		std::vector<std::pair<SEdgeDecl*, FStringView>> respelled;
		for (const auto& [label, oldLabel] : keptFrom)
		{
			if (!ids.contains(MakeSubId(label)))
			{
				continue;
			}
			for (SEdgeDecl& edge : Result.Edges)
			{
				if (edge.FromSub == 0u && importers::NamesOwnSubAsset(edge, In.FileMountPath, label))
				{
					respelled.emplace_back(&edge, oldLabel);
				}
			}
		}
		for (const auto& [edge, oldLabel] : respelled)
		{
			edge->TargetPath = FString::Format("{}#{}", In.FileMountPath, oldLabel);
		}
	}

	if (const reflect::HDataNode remap = root.FindChild("Remap"); remap.IsMap())
	{
		// The references through the schema-free scan's reader of `$asset` maps (§4.4), over the meta's SubAssets.
		SAnalyzeResult references;
		GatherSchemaFree(Meta.SubAssets, metaInput, references);
		for (SDiagnostic& diagnostic : references.Diagnostics)
		{
			if (diagnostic.FieldPath.View().StartsWith("Remap"))
			{
				diagnostic.FieldPath = FString("SubAssets.") + diagnostic.FieldPath;
				Result.Diagnostics.push_back(std::move(diagnostic));
			}
		}
		for (const reflect::SDataChild& entry : remap.GetChildren())
		{
			const SSubEntryDecl* sub = findSub(entry.Key);
			if (sub == nullptr)
			{
				if (!bLabelsUnknown)
				{
					warn(entry, "Remap", FString::Format("SubAssets.Remap: the file has no sub-asset '{}'", entry.Key));
				}
				continue;
			}
			const FString fieldPath = FString("Remap.") + entry.Key;
			const uint64 subId = sub->SubId != 0u ? sub->SubId : MakeSubId(sub->Label);
			/**
			 * What a Remap replaces (M9a decisions 16, 21): the record's own use of a material it imports, the edge its importer
			 * declared to it (importers::AddOwnSubAssetEdge), which the Model builder resolves to the target instead. Only then is
			 * the target a hard dependency of the file, loaded in the material's place. A Remap of anything else replaces
			 * nothing that loads - a material the record does not import (NoBuild, decision 10), its mesh (the builder imports
			 * its own whatever a Remap says), an image, another importer's sub-asset - so its edge is declared without Hard: the
			 * record's own edge stays, nothing pins the target, and the edge still serves the build's GetSubAssetRemap, `refs`,
			 * a rename's rewrite and the cook's reference check.
			 */
			const FString label = sub->Label;
			const auto ownUse = [&] (const SEdgeDecl& Edge)
			{
				return Edge.FromSub == 0u && importers::NamesOwnSubAsset(Edge, In.FileMountPath, label);
			};
			const bool bReplacesUse = sub->Type == reflect::core_types::Get().Material
				&& std::any_of(Result.Edges.begin(), Result.Edges.end(), ownUse);
			bool bRemapped = false;
			for (const SEdgeDecl& reference : references.Edges)
			{
				if (reference.FieldPath != fieldPath.View())
				{
					continue;
				}
				SEdgeDecl& edge = Result.Edges.emplace_back(reference);
				edge.FromSub = subId;
				edge.Flags = (reference.Flags & ~EDepFlags::Schemaless) | EDepFlags::Declared
					| (bReplacesUse ? EDepFlags::Hard : EDepFlags {});
				edge.FieldPath = FString("SubAssets.") + reference.FieldPath;
				bRemapped = true;
			}
			if (bRemapped && bReplacesUse)
			{
				// The record uses the target where it used the material: its own edge goes, and the edge just added, which the
				// file's hard dependencies include, names what it uses now.
				std::erase_if(Result.Edges, ownUse);
			}
		}
	}

	if (const reflect::HDataNode overrides = root.FindChild("Overrides"); overrides.IsMap())
	{
		for (const reflect::SDataChild& entry : overrides.GetChildren())
		{
			if (findSub(entry.Key) == nullptr && !bLabelsUnknown)
			{
				warn(
					entry, "Overrides",
					FString::Format("SubAssets.Overrides: the file has no sub-asset '{}'", entry.Key));
			}
		}
	}
}

void AppendRecordUpsert (
	const SAnalyzeResult& Result,
	const SEffectiveFileSettings& Settings,
	FStringView FileMountPath,
	SRegistryDelta& Delta,
	const SGuid& Guid,
	const SAssetMeta* Meta)
{
	AppendRecordUpsertImpl(Result, Settings, FileMountPath, Delta, Guid, Meta);
}

void AppendRecordUpsert (
	SAnalyzeResult&& Result,
	const SEffectiveFileSettings& Settings,
	FStringView FileMountPath,
	SRegistryDelta& Delta,
	const SGuid& Guid,
	const SAssetMeta* Meta)
{
	AppendRecordUpsertImpl(std::move(Result), Settings, FileMountPath, Delta, Guid, Meta);
}
}
