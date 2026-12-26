#include "Assets/Registry/RegistryView.h"

#include <algorithm>
#include <tuple>

#include "Assets/AssetTypes.h"
#include "Text/JsonWriter.h"
#include "Unicode/DisplayText.h"


/**
 * The registry dumps (design §5.3): a golden-file form of a view that depends only on content. Everything is
 * sorted by mount path under the portable fold, then bytes; nothing machine-specific (times, identities, hashes
 * of file bytes, revisions, row numbers, the volume's case rule, absolute paths) is printed.
 *
 * One model per mount (SDumpMount, collected and sorted once) feeds both forms, so the text dump and the JSON
 * lines (`FRT.bat assets dump registry --text|--json`) can never disagree on content or order.
 *
 * Identity (M4): a file line carries `meta=<state>` and its record line `guid=<32 hex>` only when the file's meta
 * state is not PendingMeta, so a provisional id never reaches a golden and metaless content dumps as in M3. A meta's
 * own FILES row (EFileClass::Meta) has no line: an orphan shows through its problems.
 */
namespace frt::assets
{
using json::CJsonObject;


namespace
{
void AppendHex64 (FString& Out, uint64 Value)
{
	Out.AppendFormat("{:016x}", Value);
}

FString Hex64 (uint64 Value)
{
	return FString::Format("{:016x}", Value);
}

void AppendTagValue (FString& Out, const STagValue& Value)
{
	switch (Value.Type)
	{
		case ETagType::Int64: Out.AppendNumber(Value.AsInt64()); break;
		case ETagType::Double: Out.AppendNumber(Value.AsDouble()); break;
		case ETagType::Bool: Out += Value.AsBool() ? "true" : "false"; break;
		case ETagType::Name: Out += Value.Text; break;
		case ETagType::String:
			Out += '"';
			Out += FString::Escape(Value.Text);
			Out += '"';
			break;
		case ETagType::Enum: Out.AppendNumber(Value.Bits); break;
		case ETagType::AssetRef:
		case ETagType::RowRef: AppendHex64(Out, Value.Bits); break;
		case ETagType::None: Out += '-'; break;
	}
}

// A path or name as people read it: the on-disk spelling stays the key everywhere, but a WTF-8 surrogate (a Windows
// name's unpaired one) is no UTF-8, so the text dump shows it as U+FFFD (ToDisplayText) and stays valid UTF-8 text.
// The JSON form writes the spelling itself (the JSON writer escapes a surrogate), so it round-trips.
void AppendShown (FString& Out, FStringView Text)
{
	if (Text.IsValidUtf8())
	{
		Out += Text;
	}
	else
	{
		Out += unicode::ToDisplayText(Text);
	}
}

// ---- The model of one mount ----


struct SDumpTag
{
	FString Key;
	FString Value;   // the text form (AppendTagValue)
};


struct SDumpSub
{
	FStringView Label;
	FStringView Type;
	ERecordFlags Flags {};
	std::vector<SDumpTag> Tags;
};


struct SDumpEdge
{
	FString Target;
	uint64 TargetSub = 0u;
	EDepFlags Flags {};
	FString FieldPath;
	FString From;
	FStringLiteral State;
	bool bRedirected = false;           // through an alias, a former path, name or row key
	std::vector<FStringView> Bundles;   // the bundles its target is a member of (a primary record's)
};


struct SDumpLabel
{
	FStringView Label;
	bool bRule = false;
};


struct SDumpRecord
{
	SGuid Guid;
	bool bShowGuid = false;   // the GUID is no provisional id (it came from a meta): one never reaches a golden
	FStringView Type;
	FStringView AssetType;   // printed only when it is not Type (a data asset: frt.DataAsset beside Game.WeaponData)
	FStringView RowType;     // a table's, also when it has no rows; empty for any other record
	FStringView Importer;
	EImportStatus Status = EImportStatus::NotAnalyzed;
	uint64 Stamp = 0u;
	ECookRule Cook = ECookRule::Auto;
	uint16 Chunk = 0u;
	ERecordFlags Flags {};
	bool bPrimary = false;
	FStringView Primary;
	std::vector<SDumpLabel> Labels;
	std::vector<SDumpTag> Tags;
	std::vector<SDumpSub> Subs;
	std::vector<SDumpEdge> Edges;
	std::vector<FStringView> Companions;
	std::vector<FString> Aliases;           // "{guid}" or "{guid}#<sub id hex>", in stored order (M4)
	std::vector<FStringView> FormerPaths;   // as stored (M4)
	std::vector<FStringView> FormerNames;   // the meta's, as stored
};


struct SDumpFile
{
	FStringView Path;
	EFileClass Class = EFileClass::Unclaimed;
	EMetaState MetaState = EMetaState::PendingMeta;
	uint64 Size = 0u;
	bool bHasRecord = false;
	SDumpRecord Record;
};


struct SDumpProblem
{
	const SDiagnostic* Diagnostic = nullptr;
	FStringView Subject;
	EProblemSource Source = EProblemSource::Scan;
};


struct SDumpRuleFile
{
	FString File;   // "Config/Assets.yml", or "<folder mount path>/Assets.yml"
	FStringView Folder;
	uint64 RulesHash = 0u;
	bool bConfig = false;
};


struct SDumpMount
{
	FString Root;
	std::vector<SDumpRuleFile> RuleFiles;
	std::vector<FStringView> Folders;
	std::vector<SDumpFile> Files;
	std::vector<const SDumpProblem*> Problems;
};


// Tags sorted by key name (the values of a MultiValue key keep their order).
// Pending: the record's pending tags (SPendingTypeTags), which stand in for its type row's while its type is unknown.
std::vector<SDumpTag> CollectTags (const CRegistryView& View, SRecordId Record, const SPendingTypeTags::SEntry* Pending)
{
	std::vector<SDumpTag> tags;
	const auto add = [&] (FStringView Key, const STagValue& Value)
	{
		SDumpTag tag;
		tag.Key = FString(Key);
		AppendTagValue(tag.Value, Value);
		tags.push_back(std::move(tag));
	};
	if (Pending != nullptr)
	{
		for (const STagDecl& decl : Pending->Tags)
		{
			add(decl.Key, decl.Value);
		}
	}
	else
	{
		View.ForEachTag(Record, add);
	}
	std::stable_sort(
		tags.begin(), tags.end(),
		[] (const SDumpTag& A, const SDumpTag& B) { return LessPortableThenBytes(A.Key, B.Key); });
	return tags;
}

// Every problem of the view, sorted by (code, subject, message, then the rest).
std::vector<SDumpProblem> CollectProblems (const CRegistryView& View)
{
	std::vector<SDumpProblem> problems;
	View.ForEachProblem([&] (FStringView Subject, EProblemSource Source, const SDiagnostic& Diagnostic)
	{
		problems.push_back(SDumpProblem { &Diagnostic, Subject, Source });
	});
	std::sort(problems.begin(), problems.end(), [] (const SDumpProblem& A, const SDumpProblem& B)
	{
		const SDiagnostic& a = *A.Diagnostic;
		const SDiagnostic& b = *B.Diagnostic;
		if (a.Code != b.Code)
		{
			return a.Code < b.Code;
		}
		if (A.Subject != B.Subject)
		{
			return LessPortableThenBytes(A.Subject, B.Subject);
		}
		if (a.Message != b.Message)
		{
			return a.Message < b.Message;
		}
		return std::tie(a.File, a.Line, a.Column, a.Severity, A.Source, a.FieldPath)
			< std::tie(b.File, b.Line, b.Column, b.Severity, B.Source, b.FieldPath);
	});
	return problems;
}

bool IsAtOrBelowMountRoot (FStringView Subject, FStringView Root) noexcept
{
	return IsMountPathAtOrBelow(Subject, Root, true);
}

bool IsDumped (std::span<const MountId> Mounts, MountId Id) noexcept
{
	return Mounts.empty() || std::find(Mounts.begin(), Mounts.end(), Id) != Mounts.end();
}
}


/**
 * The model of one mount, in dump order. A member (a friend of the tables) so that it reads the view's columns
 * directly; Printed marks the problems it took (the rest are printed as unmounted).
 */
struct CRegistryView::SDumpBuilder
{
	static SDumpMount Build (
		const CRegistryView& View,
		const SMountRow& Mount,
		EDumpFlags Flags,
		std::span<const SDumpProblem> Problems,
		std::vector<uint8>& Printed)
	{
		const SRegistryTables& tables = View.Tables;
		SDumpMount out;
		out.Root = JoinMountPath(Mount.Name, FStringView());

		// Rule files: the mount's Config/Assets.yml first, then folder files by path.
		if (Mount.ConfigRuleFile != InvalidRow)
		{
			out.RuleFiles.push_back(SDumpRuleFile {
				FString("Config/Assets.yml"), FStringView(), tables.RuleFiles.RulesHash[Mount.ConfigRuleFile], true
			});
		}
		std::vector<SDumpRuleFile> folderRules;
		View.ForEachRuleFile([&] (uint32 Row)
		{
			if (tables.RuleFiles.Mount[Row] == Mount.Id && tables.RuleFiles.Folder[Row] != InvalidRow)
			{
				SDumpRuleFile rule;
				rule.Folder = tables.Paths.Get(tables.Folders.Path[tables.RuleFiles.Folder[Row]]);
				rule.RulesHash = tables.RuleFiles.RulesHash[Row];
				folderRules.push_back(std::move(rule));
			}
		});
		std::sort(
			folderRules.begin(), folderRules.end(),
			[] (const SDumpRuleFile& A, const SDumpRuleFile& B) { return LessPortableThenBytes(A.Folder, B.Folder); });
		for (SDumpRuleFile& rule : folderRules)
		{
			rule.File = FString(rule.Folder) + "/Assets.yml";
			out.RuleFiles.push_back(std::move(rule));
		}

		if (!HasDumpFlag(Flags, EDumpFlags::NoFolders))
		{
			View.ForEachFolder([&] (uint32 Row)
			{
				if (tables.Folders.Mount[Row] == Mount.Id && tables.Folders.Parent[Row] != InvalidRow)
				{
					out.Folders.push_back(tables.Paths.Get(tables.Folders.Path[Row]));
				}
			});
			std::sort(out.Folders.begin(), out.Folders.end(), LessPortableThenBytes);
		}

		std::vector<uint32> files;
		View.ForEachFile([&] (uint32 Row)
		{
			if (tables.Files.Mount[Row] == Mount.Id && tables.Files.BaseClass[Row] != EFileClass::Meta)
			{
				files.push_back(Row);
			}
		});
		std::sort(files.begin(), files.end(), [&] (uint32 A, uint32 B)
		{
			return LessPortableThenBytes(
				tables.Paths.Get(tables.Files.Path[A]), tables.Paths.Get(tables.Files.Path[B]));
		});
		out.Files.reserve(files.size());
		for (const uint32 file : files)
		{
			SDumpFile& entry = out.Files.emplace_back();
			entry.Path = tables.Paths.Get(tables.Files.Path[file]);
			entry.Class = tables.Files.Class[file];
			entry.MetaState = tables.Files.MetaState[file];
			entry.Size = tables.Files.Size[file];
			const uint32 row = tables.Files.Record[file];
			if (row != InvalidRow)
			{
				entry.bHasRecord = true;
				FillRecord(View, row, entry.Record);
				entry.Record.Guid = tables.Assets.Guid[row];
				// Not the meta state: a Broken meta with no GUID to salvage leaves the record its provisional id.
				entry.Record.bShowGuid = entry.Record.Guid != MakeProvisionalGuid(entry.Path);
			}
		}

		for (uint32 i = 0u; i < Problems.size(); ++i)
		{
			if (IsAtOrBelowMountRoot(Problems[i].Subject, out.Root))
			{
				out.Problems.push_back(&Problems[i]);
				Printed[i] = 1u;
			}
		}
		return out;
	}

	static void FillRecord (const CRegistryView& View, uint32 Row, SDumpRecord& Out)
	{
		const SRegistryTables& tables = View.Tables;
		const SRecordId record = View.MakeRecordId(Row);
		const SAssetsTable& assets = tables.Assets;
		const SPendingTypeTags::SEntry* pending = FindPendingTags(tables, assets.AssetId64[Row]);
		Out.Type =
			pending != nullptr ? tables.Pending->Types[pending->Type].Name.View() : GetTypeName(assets.Type[Row]);
		Out.AssetType = CAssetTypeRegistry::Get().Get(assets.AssetType[Row]).Name;
		const FStringView pendingRowType = FindPendingRowType(tables, assets.AssetId64[Row]);
		Out.RowType = !pendingRowType.IsEmpty() ? pendingRowType
			: assets.RowType[Row] != reflect::InvalidTypeId ? GetTypeName(assets.RowType[Row])
			: FStringView();
		Out.Importer = View.GetImporterName(record);
		Out.Status = assets.ImportStatus[Row];
		Out.Stamp = assets.AnalyzeStamp[Row];
		Out.Cook = assets.CookRule[Row];
		Out.Chunk = assets.Chunk[Row];
		Out.Flags = assets.Flags[Row];
		if (assets.PrimaryName[Row] != InvalidRow)
		{
			Out.bPrimary = true;
			Out.Primary = tables.Names.Get(assets.PrimaryName[Row]);
		}
		View.ForEachLabel(
			record, [&] (FStringView Label, bool bRule) { Out.Labels.push_back(SDumpLabel { Label, bRule }); });
		Out.Tags = CollectTags(View, record, pending);

		std::vector<uint32> subs;
		View.ForEachSubEntry(record, [&] (SRecordId Sub) { subs.push_back(Sub.Value & ~SubEntryBit); });
		std::sort(subs.begin(), subs.end(), [&] (uint32 A, uint32 B)
		{
			return LessPortableThenBytes(
				tables.Names.Get(tables.SubEntries.Key[A]), tables.Names.Get(tables.SubEntries.Key[B]));
		});
		for (const uint32 sub : subs)
		{
			SDumpSub& entry = Out.Subs.emplace_back();
			entry.Label = tables.Names.Get(tables.SubEntries.Key[sub]);
			const SPendingTypeTags::SEntry* subPending = FindPendingTags(tables, tables.SubEntries.AssetId64[sub]);
			entry.Type = subPending != nullptr
				? tables.Pending->Types[subPending->Type].Name.View()
				: GetTypeName(tables.SubEntries.Type[sub]);
			entry.Flags = tables.SubEntries.Flags[sub];
			entry.Tags = CollectTags(View, View.MakeRecordId(SubEntryBit | sub), subPending);
		}

		const uint32 redirect = assets.Redirect[Row];
		const SPoolRange bundles = GetBundleRows(tables, Row);
		ForEachLiveEdge(tables, Row, [&] (uint32 EdgeRef)
		{
			const SEdgeRow& edgeRow = GetEdgeRow(tables, EdgeRef);
			const STargetRow& target = tables.Graph.Targets[edgeRow.Target];
			SDumpEdge edge;
			if (target.Kind == ETargetKind::Path)
			{
				edge.Target = FString(tables.Paths.Get(target.Text));
			}
			else if (target.Kind == ETargetKind::Name)
			{
				edge.Target = "name:" + FString(tables.Paths.Get(target.Text));
			}
			else
			{
				edge.Target = "{" + target.Guid.ToString() + "}";
				if (target.Text != InvalidRow)
				{
					edge.Target += ' ';
					edge.Target += tables.Paths.Get(target.Text);
				}
			}
			edge.TargetSub = target.TargetSub;
			edge.Flags = edgeRow.Flags;
			edge.FieldPath = edgeRow.FieldPath != InvalidRow ? FString(tables.Names.Get(edgeRow.FieldPath)) : FString();
			if (edgeRow.FromSub != 0u)
			{
				const uint32 fromSub = GetEdgeSourceSub(tables, Row, edgeRow);
				edge.From = fromSub < tables.SubEntries.Owner.Size() && tables.SubEntries.Owner[fromSub] == Row
					? FString(tables.Names.Get(tables.SubEntries.Key[fromSub]))
					: FString("?");
			}
			edge.State = enum_::ToString(target.State);
			edge.bRedirected = target.State == ETargetState::Resolved && target.bRedirected;
			if (HasAnyFlags(edgeRow.Flags, EDepFlags::Bundle))
			{
				// One row per (bundle, target), so each name comes once.
				for (uint32 i = bundles.Begin; i < bundles.Begin + bundles.Count; ++i)
				{
					if (tables.Bundles[i].Target == edgeRow.Target)
					{
						edge.Bundles.push_back(tables.Names.Get(tables.Bundles[i].Bundle));
					}
				}
			}
			Out.Edges.push_back(std::move(edge));
		});
		std::sort(Out.Edges.begin(), Out.Edges.end(), [] (const SDumpEdge& A, const SDumpEdge& B)
		{
			if (A.Target != B.Target)
			{
				return LessPortableThenBytes(A.Target, B.Target);
			}
			return std::tie(A.TargetSub, A.Flags, A.FieldPath, A.From)
				< std::tie(B.TargetSub, B.Flags, B.FieldPath, B.From);
		});

		View.ForEachCompanion(record, [&] (FStringView Companion) { Out.Companions.push_back(Companion); });
		std::sort(Out.Companions.begin(), Out.Companions.end(), LessPortableThenBytes);
		View.ForEachAlias(record, [&] (const SAssetId& Alias)
		{
			FString text = "{" + Alias.Guid.ToString() + "}";
			if (Alias.SubId != 0u)
			{
				text += '#';
				AppendHex64(text, Alias.SubId);
			}
			Out.Aliases.push_back(std::move(text));
		});
		View.ForEachFormerPath(record, [&] (FStringView FormerPath) { Out.FormerPaths.push_back(FormerPath); });
		if (redirect != InvalidRow)
		{
			const SPoolRange former = tables.Redirects.FormerNames[redirect];
			for (uint32 i = former.Begin; i < former.Begin + former.Count; ++i)
			{
				Out.FormerNames.push_back(tables.Names.Get(tables.FormerNames[i]));
			}
		}
	}

	// Calls Visit(SDumpMount&&) per dumped mount, by MountId, then Unmounted(problems no mount took) when every
	// mount is dumped.
	template <typename TVisit, typename TUnmounted>
	static void ForEachMount (
		const CRegistryView& View,
		EDumpFlags Flags,
		std::span<const MountId> Mounts,
		TVisit&& Visit,
		TUnmounted&& Unmounted)
	{
		std::vector<SDumpProblem> problems;
		if (!HasDumpFlag(Flags, EDumpFlags::NoProblems))
		{
			problems = CollectProblems(View);
		}
		std::vector<uint8> printed(problems.size(), 0u);
		for (const SMountRow& mount : *View.Tables.Mounts)
		{
			if (mount.Name.IsEmpty() || !IsDumped(Mounts, mount.Id))
			{
				continue;
			}
			Visit(Build(View, mount, Flags, problems, printed));
		}
		if (Mounts.empty())
		{
			std::vector<const SDumpProblem*> rest;
			for (uint32 i = 0u; i < problems.size(); ++i)
			{
				if (printed[i] == 0u)
				{
					rest.push_back(&problems[i]);
				}
			}
			if (!rest.empty())
			{
				Unmounted(rest);
			}
		}
	}
};


namespace
{
// ---- The text form ----

void AppendTagLines (FString& Out, const std::vector<SDumpTag>& Tags, FStringView Indent)
{
	for (const SDumpTag& tag : Tags)
	{
		Out += Indent;
		Out += "tag ";
		Out += tag.Key;
		Out += " = ";
		Out += tag.Value;
		Out += '\n';
	}
}

void AppendDiagnostic (FString& Out, const SDumpProblem& Problem)
{
	const SDiagnostic& diagnostic = *Problem.Diagnostic;
	Out += "  problem ";
	if (diagnostic.Code != 0u)
	{
		AppendDiagnosticCode(Out, diagnostic.Code);
	}
	else
	{
		Out += '-';
	}
	Out += ' ';
	Out += GetSeverityName(diagnostic.Severity);
	Out += ' ';
	Out += enum_::ToString(Problem.Source);
	Out += ' ';
	AppendShown(Out, Problem.Subject);
	if (!diagnostic.File.IsEmpty())
	{
		Out += " at ";
		AppendShown(Out, diagnostic.File);
		Out.AppendFormat(":{}:{}", diagnostic.Line, diagnostic.Column);
	}
	if (!diagnostic.FieldPath.IsEmpty())
	{
		Out += " field ";
		Out += diagnostic.FieldPath;
	}
	Out += ": ";
	Out += diagnostic.Code != 0u ? diagnostic.Message.View() : FStringView("(message omitted)");
	Out += '\n';
}

void AppendMountText (FString& Out, const SDumpMount& Mount)
{
	Out += "mount ";
	Out += Mount.Root;
	Out += '\n';
	for (const SDumpRuleFile& rule : Mount.RuleFiles)
	{
		Out += "  rules ";
		AppendShown(Out, rule.File);
		Out += ' ';
		AppendHex64(Out, rule.RulesHash);
		Out += '\n';
	}
	for (const FStringView folder : Mount.Folders)
	{
		Out += "  folder ";
		AppendShown(Out, folder);
		Out += '\n';
	}
	for (const SDumpFile& file : Mount.Files)
	{
		Out += "  file ";
		AppendShown(Out, file.Path);
		Out += ' ';
		Out += enum_::ToString(file.Class);
		Out += " size=";
		Out.AppendNumber(file.Size);
		if (file.MetaState != EMetaState::PendingMeta)
		{
			Out += " meta=";
			Out += enum_::ToString(file.MetaState);
		}
		Out += '\n';
		if (!file.bHasRecord)
		{
			continue;
		}
		const SDumpRecord& record = file.Record;
		Out += "    record";
		if (record.bShowGuid)
		{
			Out += " guid=";
			Out += record.Guid.ToString();
		}
		Out += " type=";
		Out += record.Type;
		if (record.AssetType != record.Type)
		{
			Out += " assetType=";
			Out += record.AssetType;
		}
		if (!record.RowType.IsEmpty())
		{
			Out += " rowtype=";
			Out += record.RowType;
		}
		Out += " importer=";
		Out += record.Importer.IsEmpty() ? FStringView("-") : record.Importer;
		Out += " status=";
		Out += enum_::ToString(record.Status);
		Out += " stamp=";
		AppendHex64(Out, record.Stamp);
		Out += " cook=";
		Out += enum_::ToString(record.Cook);
		Out += " chunk=";
		Out.AppendNumber(record.Chunk);
		Out += " flags=";
		Out += enum_::FormatFlags(record.Flags);
		if (record.bPrimary)
		{
			Out += " primary=";
			Out += record.Primary;
		}
		Out += '\n';

		for (size_t i = 0u; i < record.Labels.size(); ++i)
		{
			Out += i != 0u ? ", " : "    labels ";
			Out += record.Labels[i].bRule ? "rule:" : "authored:";
			Out += record.Labels[i].Label;
		}
		if (!record.Labels.empty())
		{
			Out += '\n';
		}

		AppendTagLines(Out, record.Tags, "    ");
		for (const SDumpSub& sub : record.Subs)
		{
			Out += "    sub ";
			Out += sub.Label;
			Out += " type=";
			Out += sub.Type;
			Out += " flags=";
			Out += enum_::FormatFlags(sub.Flags);
			Out += '\n';
			AppendTagLines(Out, sub.Tags, "      ");
		}
		for (const SDumpEdge& edge : record.Edges)
		{
			Out += "    edge ";
			AppendShown(Out, edge.Target);
			Out += " sub=";
			AppendHex64(Out, edge.TargetSub);
			Out += " flags=";
			Out += enum_::FormatFlags(edge.Flags);
			if (!edge.FieldPath.IsEmpty())
			{
				Out += " field=";
				Out += edge.FieldPath;
			}
			if (!edge.From.IsEmpty())
			{
				Out += " from=";
				Out += edge.From;
			}
			for (size_t i = 0u; i < edge.Bundles.size(); ++i)
			{
				Out += i == 0u ? " bundle=" : ",";
				Out += edge.Bundles[i];
			}
			Out += ' ';
			Out += edge.State;
			if (edge.bRedirected)
			{
				Out += " redirected";
			}
			Out += '\n';
		}
		for (const FString& alias : record.Aliases)
		{
			Out += "    alias ";
			Out += alias;
			Out += '\n';
		}
		for (const FStringView formerPath : record.FormerPaths)
		{
			Out += "    formerpath ";
			AppendShown(Out, formerPath);
			Out += '\n';
		}
		for (const FStringView formerName : record.FormerNames)
		{
			Out += "    formername ";
			Out += formerName;
			Out += '\n';
		}
		for (const FStringView companion : record.Companions)
		{
			Out += "    companion ";
			AppendShown(Out, companion);
			Out += '\n';
		}
	}
	for (const SDumpProblem* problem : Mount.Problems)
	{
		AppendDiagnostic(Out, *problem);
	}
}

// ---- The JSON form ----

std::vector<CJsonObject> TagObjects (const std::vector<SDumpTag>& Tags)
{
	std::vector<CJsonObject> objects;
	objects.reserve(Tags.size());
	for (const SDumpTag& tag : Tags)
	{
		objects.push_back(CJsonObject().AddString("key", tag.Key).AddString("value", tag.Value));
	}
	return objects;
}

CJsonObject ProblemObject (FStringView Mount, const SDumpProblem& Problem)
{
	const SDiagnostic& diagnostic = *Problem.Diagnostic;
	CJsonObject object;
	object.AddString("kind", "problem")
		.AddString("mount", Mount)
		.AddString("code", diagnostic.Code != 0u ? FormatDiagnosticCode(diagnostic.Code) : FString())
		.AddString("severity", GetSeverityName(diagnostic.Severity))
		.AddString("source", enum_::ToString(Problem.Source))
		.AddString("subject", Problem.Subject)
		.AddString("file", diagnostic.File)
		.AddUInt("line", diagnostic.Line)
		.AddUInt("column", diagnostic.Column)
		.AddString("field", diagnostic.FieldPath)
		.AddString("message", diagnostic.Code != 0u ? diagnostic.Message.View() : FStringView());
	return object;
}

template <typename TEmit>
void EmitMountJson (const SDumpMount& Mount, TEmit&& Emit)
{
	const FStringView mount = Mount.Root;
	Emit(CJsonObject().AddString("kind", "mount").AddString("mount", mount));
	// A rule file by its folder and level, as Rules.cache and `list-rules --json` name it (a mount's Config/Assets.yml by
	// the mount root, level Mount): the view knows no disk layout, so it never writes a file name that could differ
	// from theirs, which are relative to the mount's owner root (Core/Config/Assets.yml for /Engine).
	for (const SDumpRuleFile& rule : Mount.RuleFiles)
	{
		Emit(CJsonObject()
			.AddString("kind", "rules")
			.AddString("mount", mount)
			.AddString("folder", rule.bConfig ? mount : rule.Folder)
			.AddString("level", rule.bConfig ? "Mount" : "Folder")
			.AddString("hash", Hex64(rule.RulesHash)));
	}
	for (const FStringView folder : Mount.Folders)
	{
		Emit(CJsonObject().AddString("kind", "folder").AddString("mount", mount).AddString("path", folder));
	}
	for (const SDumpFile& file : Mount.Files)
	{
		CJsonObject fileObject;
		fileObject.AddString("kind", "file")
			.AddString("mount", mount)
			.AddString("path", file.Path)
			.AddString("class", enum_::ToString(file.Class))
			.AddUInt("size", file.Size);
		if (file.MetaState != EMetaState::PendingMeta)
		{
			fileObject.AddString("meta", enum_::ToString(file.MetaState));
		}
		Emit(fileObject);
		if (!file.bHasRecord)
		{
			continue;
		}
		const SDumpRecord& record = file.Record;
		std::vector<FString> labels;
		for (const SDumpLabel& label : record.Labels)
		{
			labels.push_back(FString(label.bRule ? "rule:" : "authored:") + label.Label);
		}
		std::vector<CJsonObject> subs;
		for (const SDumpSub& sub : record.Subs)
		{
			const std::vector<FString> flags = enum_::GetFlagNames(sub.Flags);
			const std::vector<CJsonObject> tags = TagObjects(sub.Tags);
			subs.push_back(CJsonObject()
				.AddString("label", sub.Label)
				.AddString("type", sub.Type)
				.AddStringArray("flags", flags)
				.AddObjectArray("tags", tags));
		}
		std::vector<CJsonObject> edges;
		for (const SDumpEdge& edge : record.Edges)
		{
			const std::vector<FString> flags = enum_::GetFlagNames(edge.Flags);
			CJsonObject edgeObject;
			edgeObject.AddString("target", edge.Target)
				.AddString("sub", Hex64(edge.TargetSub))
				.AddStringArray("flags", flags)
				.AddString("field", edge.FieldPath)
				.AddString("from", edge.From)
				.AddString("state", edge.State);
			if (edge.bRedirected)
			{
				edgeObject.AddBool("redirected", true);
			}
			if (!edge.Bundles.empty())
			{
				const std::vector<FString> bundles(edge.Bundles.begin(), edge.Bundles.end());
				edgeObject.AddStringArray("bundles", bundles);
			}
			edges.push_back(std::move(edgeObject));
		}
		std::vector<FString> companions(record.Companions.begin(), record.Companions.end());
		const std::vector<FString> flags = enum_::GetFlagNames(record.Flags);
		const std::vector<CJsonObject> tags = TagObjects(record.Tags);
		CJsonObject recordObject;
		recordObject.AddString("kind", "record").AddString("mount", mount).AddString("path", file.Path);
		if (record.bShowGuid)
		{
			recordObject.AddString("guid", record.Guid.ToString());
		}
		recordObject.AddString("type", record.Type);
		if (record.AssetType != record.Type)
		{
			recordObject.AddString("assetType", record.AssetType);
		}
		if (!record.RowType.IsEmpty())
		{
			recordObject.AddString("rowType", record.RowType);
		}
		Emit(recordObject.AddString("importer", record.Importer)
			.AddString("status", enum_::ToString(record.Status))
			.AddString("stamp", Hex64(record.Stamp))
			.AddString("cook", enum_::ToString(record.Cook))
			.AddUInt("chunk", record.Chunk)
			.AddStringArray("flags", flags)
			.AddString("primary", record.Primary)
			.AddStringArray("labels", labels)
			.AddObjectArray("tags", tags)
			.AddObjectArray("subEntries", subs)
			.AddObjectArray("edges", edges)
			.AddStringArray("companions", companions));
		if (!record.Aliases.empty() || !record.FormerPaths.empty() || !record.FormerNames.empty())
		{
			// A record's redirects only when it has any, so metaless content dumps as it did before M4.
			const std::vector<FString> formerPaths(record.FormerPaths.begin(), record.FormerPaths.end());
			const std::vector<FString> formerNames(record.FormerNames.begin(), record.FormerNames.end());
			Emit(CJsonObject()
				.AddString("kind", "redirects")
				.AddString("mount", mount)
				.AddString("path", file.Path)
				.AddStringArray("aliases", record.Aliases)
				.AddStringArray("formerPaths", formerPaths)
				.AddStringArray("formerNames", formerNames));
		}
	}
	for (const SDumpProblem* problem : Mount.Problems)
	{
		Emit(ProblemObject(mount, *problem));
	}
}
}


void CRegistryView::DumpText (FString& Out, EDumpFlags Flags, std::span<const MountId> Mounts) const
{
	SDumpBuilder::ForEachMount(
		*this, Flags, Mounts, [&] (const SDumpMount& Mount) { AppendMountText(Out, Mount); },
		[&] (const std::vector<const SDumpProblem*>& Rest)
	{
		Out += "unmounted\n";
		for (const SDumpProblem* problem : Rest)
		{
			AppendDiagnostic(Out, *problem);
		}
	});
}

void CRegistryView::DumpJson (
	TFunctionRef<void(FStringView Line)> Emit,
	EDumpFlags Flags,
	std::span<const MountId> Mounts) const
{
	const auto emit = [&] (const CJsonObject& Object) { Emit(Object.ToString()); };
	SDumpBuilder::ForEachMount(
		*this, Flags, Mounts, [&] (const SDumpMount& Mount) { EmitMountJson(Mount, emit); },
		[&] (const std::vector<const SDumpProblem*>& Rest)
	{
		for (const SDumpProblem* problem : Rest)
		{
			emit(ProblemObject(FStringView(), *problem));
		}
	});
}
}
