#include "Assets/Meta/MigrateInput.h"


/**
 * `migrate documents`' input part (MigrateInput.h). Dev only, as the migrate table names it (Migrations.cpp).
 *
 * One run over a root's own mounts:
 * 1. the legacy files of the registry, actions then maps, each kind in path order; per file its bytes from one unchanged
 *    version (the write's precondition), what LegacyInputReader makes of them, and its refusals;
 * 2. each map's entries settled against their actions: the ones this run moves, the documents an earlier run left, and the
 *    ones it makes. A map with an entry it cannot settle is refused whole, and makes no action;
 * 3. each document's text, parsed again and read as the runtime reads it, against what the reader gave for the old file;
 * 4. the op (PlanMoveAssets' Moves and meta rewrites, the documents over the moved files, the new actions with their metas,
 *    the hint refreshes), then a scan of what it touched, so the next part and the ledger's record see it.
 * What it says it did to a file is printed only once that is true: after the op, or when a dry run's plan is complete. What a
 * document leaves out of its old file is printed before the op: once the file is overwritten nobody can read that any more, and
 * a process that finishes an op left by a crash does not know it.
 */
#if FRT_WITH_DEV_TOOLS

#include <algorithm>
#include <bit>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Assets/AssetRegistry.h"
#include "Assets/Discovery/MountScanner.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/DocumentWriters.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/LegacyInputReader.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Containers/StringMap.h"
#include "Hash/StableHash.h"
#include "Input/InputActionData.h"
#include "Input/InputBindingText.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/DocumentIO.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"
#include "Text/JsonWriter.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
using importers::SLegacyInputAction;
using importers::SLegacyInputMap;
using input::EInputActionKind;
using input::SInputActionData;
using input::SInputActionMapData;
using reflect::EScalarStyle;
using unicode::ToDisplayText;

constexpr FStringLiteral Step = "documents.input";
constexpr FStringLiteral DocumentExtension = ".frt";

// "/Project/Input/X.frtinputaction" -> "/Project/Input/X.frt"; a name with another extension keeps it ("X.v2.frt").
[[nodiscard]] FString GetDocumentPath (FStringView LegacyPath)
{
	FStringView stem = LegacyPath;
	if (importers::IsLegacyInputActionPath(LegacyPath))
	{
		stem = LegacyPath.LeftChop(importers::LegacyInputActionExtension.Len());
	}
	else if (importers::IsLegacyInputMapPath(LegacyPath))
	{
		stem = LegacyPath.LeftChop(importers::LegacyInputMapExtension.Len());
	}
	FString path(stem);
	path += FStringView(DocumentExtension);
	return path;
}

// The name a document's file gives it.
[[nodiscard]] FStringView GetDocumentStem (FStringView DocumentPath) noexcept
{
	return GetMountPathLeaf(DocumentPath).LeftChop(DocumentExtension.Len());
}

/**
 * Why a file at DocumentPath would be no document of the registry: a built-in exclude or the project's rules leave it out, or
 * the rules give it to another importer. Empty when it would be one.
 */
[[nodiscard]] FString DescribeNoDocument (FStringView DocumentPath, const CRulesEngine& Rules)
{
	std::vector<SDiagnostic> ignored;   // the rule files' own problems, which their folders' scans report
	const std::shared_ptr<const SScanScope> scope = Rules.OpenFolderScope(GetMountPathParent(DocumentPath), ignored);
	const SRuleExplanation explanation = Rules.Explain(*scope, DocumentPath);
	if (!explanation.Verdict.has_value())
	{
		return FString::Format("'{}' would be no asset: {}", ToDisplayText(DocumentPath), explanation.ExcludedBy);
	}
	const SImporterDesc* const importer = explanation.Settings.Importer;
	if (importer != FindImporter("Document"))
	{
		return FString::Format(
			"'{}' would be no document: {}", ToDisplayText(DocumentPath),
			importer != nullptr ? FString::Format("the rules give it the importer {}", importer->Name)
				: explanation.Notes.empty() ? FString("no importer takes it")
				: explanation.Notes.front());
	}
	return FString();
}

/**
 * Why no file can be made at DocumentPath: a name on the way there that not every platform takes (PATH002), one too long for a
 * volume once ".meta" stands behind it, a folder of it that is a link, or a file, or has a document's name, which this run may
 * give to a file, or a whole path that the trash would never take the file's meta from again. Empty when one can. It is asked
 * before the op, so that one map is refused: the writer would refuse the whole op, or find out only when it writes the file,
 * with the others moved already, and no replay could finish that.
 *
 * DocumentPath gets each folder that is there as the disk spells it: a scan keys files by that spelling, and refuses a folder
 * under another one that NTFS would open all the same.
 */
[[nodiscard]] FString SettleDocumentPath (FString& DocumentPath, const CMountTable& Mounts)
{
	constexpr size_t maxNameUnits = 255u;   // NTFS counts UTF-16 units, the others bytes: what a native path holds
	FStringView mountName;
	FStringView relative;
	if (!SplitMountPath(DocumentPath, mountName, relative))
	{
		return FString("it names no file");
	}
	FString settled = JoinMountPath(mountName, FStringView());
	bool bOnDisk = true;   // settled is a folder that is there
	for (const FStringView name : relative.Split('/'))
	{
		if (const FStringView reason = GetNonPortableNameReason(name); !reason.IsEmpty())
		{
			return FString::Format("'{}' is not a portable name: it {}", ToDisplayText(name), reason);
		}
		if (GetMetaPath(name).ToPath().native().size() > maxNameUnits)
		{
			return FString::Format("'{}' is too long for a file and its meta", ToDisplayText(name));
		}
		if (name.GetData() + name.Len() == relative.GetData() + relative.Len())
		{
			settled = MakeChildMountPath(settled, name);   // the document itself
			break;
		}
		// The entry of that very name, else the first one that a volume or the registry takes for it.
		FString spelling;
		bool bFolder = false;
		bool bLink = false;
		if (bOnDisk)
		{
			const FString key = MakePathKey(name);
			FString error;
			const std::filesystem::path parent = Mounts.FromMountPath(settled).value_or(std::filesystem::path());
			const bool bListed = platform::EnumerateDirectory(parent, [&] (const platform::SDirectoryEntry& Entry)
			{
				const bool bSame = Entry.Name == name;
				if (bSame
					|| (spelling.IsEmpty()
						&& (Entry.Name.Equals<ESearchCase::IgnoreCase>(name) || MakePathKey(Entry.Name) == key)))
				{
					spelling = FString(Entry.Name);
					bFolder = Entry.Stat.bDirectory;
					bLink = Entry.bNameSurrogate;
				}
				return !bSame;
			}, &error);
			if (!bListed)
			{
				return FString::Format("{} cannot be listed: {}", ToDisplayText(settled), error);
			}
		}
		bOnDisk = !spelling.IsEmpty();
		if (bLink)
		{
			return FString::Format("'{}' is a link, which no scan follows", ToDisplayText(spelling));
		}
		if (bOnDisk && !bFolder)
		{
			return FString::Format("'{}' is a file, not a folder", ToDisplayText(spelling));
		}
		if (!bOnDisk && FString(name).FoldCase().View().EndsWith(DocumentExtension))
		{
			return FString::Format("'{}' is a document's name, not a folder's", ToDisplayText(name));
		}
		settled = MakeChildMountPath(settled, bOnDisk ? spelling.View() : name);
	}
	const size_t pathLimit = platform::GetTrashPathLimit();
	const std::optional<std::filesystem::path> meta = Mounts.FromMountPath(GetMetaPath(settled));
	if (meta.has_value() && meta->native().size() > pathLimit)
	{
		return FString::Format(
			"the full path of its meta would have {} characters, and one that can be deleted to the Recycle Bin has {} at most",
			meta->native().size(), pathLimit);
	}
	DocumentPath = std::move(settled);
	return FString();
}

[[nodiscard]] SAssetOpStep MakeWrite (
	FStringView MountPath,
	FStringView Text,
	const std::optional<hash::SContentHash>& Prior)
{
	SAssetOpStep step;
	step.Kind = EAssetOpStep::WriteFile;
	step.Path = FString(MountPath);
	step.Bytes.assign(Text.AsBytes().begin(), Text.AsBytes().end());
	step.Hash = hash::HashContent(Text.AsBytes());
	step.Prior = Prior.has_value() ? EAssetOpPrior::Holds : EAssetOpPrior::Absent;
	step.PriorHash = Prior.value_or(hash::SContentHash {});
	return step;
}


// A legacy file, or an action the run makes (bCreated), and the document it becomes.
struct SInputFile
{
	FString MountPath;   // empty for a created action
	std::filesystem::path File;
	SGuid Guid;   // its meta's; a created action's new one
	SRecordId Record;
	hash::SContentHash Hash;   // of the bytes read, the precondition of its write
	FString Text;              // those bytes, decoded
	FString NewPath;
	FString NewText;
	bool bRefused = false;
};


struct SActionFile : SInputFile
{
	EInputActionKind Kind = EInputActionKind::Button;
	SLegacyInputAction Read;
	bool bCreated = false;
	FString MadeFor;   // bCreated: the map that names it first
};


struct SMapEntry
{
	const SLegacyInputMap::SAction* Read = nullptr;
	SGuid Action;
	FString ActionPath;   // where it is after the run: the reference's hint
	EInputActionKind ActionKind = EInputActionKind::Button;
};


struct SMapFile : SInputFile
{
	SLegacyInputMap Read;
	std::vector<SMapEntry> Entries;   // by name
};


[[nodiscard]] bool IsSameBinding (const input::SInputBinding& A, const input::SInputBinding& B) noexcept
{
	return A.Type == B.Type && A.Key == B.Key && A.MouseButton == B.MouseButton && A.GamepadButton == B.GamepadButton
		&& A.GamepadAxis == B.GamepadAxis && A.GamepadIndex == B.GamepadIndex && A.Modifiers.Flags == B.Modifiers.Flags
		&& std::bit_cast<uint32>(A.Scale) == std::bit_cast<uint32>(B.Scale)
		&& std::bit_cast<uint32>(A.Deadzone) == std::bit_cast<uint32>(B.Deadzone);
}

void AddScalar (
	reflect::CDataTreeBuilder& Builder,
	FStringView Key,
	FStringView Value,
	EScalarStyle Style = EScalarStyle::Plain)
{
	Builder.Key(Key, 0u, 0u);
	Builder.Scalar(Value, Style, 0u, 0u);
}

template <typename T>
[[nodiscard]] reflect::TypeId GetTypeOf () noexcept
{
	return reflect::CTypeRegistry::Get().Find(reflect::TTypeTraits<T>::Name).Type;
}

// `$type` and `$version` of T's document.
template <typename T>
void AddHeader (reflect::CDataTreeBuilder& Builder)
{
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(GetTypeOf<T>());
	AddScalar(Builder, "$type", reflect::TTypeTraits<T>::Name);
	FString version;
	version.AppendNumber(info != nullptr ? info->Version : 1u);
	AddScalar(Builder, "$version", version);
}

// Builder's tree as T's canonical document. False with Error when the emitter refuses it.
template <typename T>
bool EmitBuilt (reflect::CDataTreeBuilder& Builder, FString& Out, FString& Error)
{
	reflect::CDataTree tree;
	SDiagnostic error;
	if (!Builder.Finish(tree, &error) || !reflect::EmitDocument(tree, GetTypeOf<T>(), Out, &error))
	{
		Error = error.Message;
		return false;
	}
	return true;
}

bool EmitAction (EInputActionKind Kind, FString& Out, FString& Error)
{
	reflect::CDataTreeBuilder builder;
	builder.BeginMap(0u, 0u);
	AddHeader<SInputActionData>(builder);
	AddScalar(builder, "Kind", enum_::ToString(Kind));
	builder.End();
	return EmitBuilt<SInputActionData>(builder, Out, Error);
}

bool EmitMap (std::span<const SMapEntry> Entries, FString& Out, FString& Error)
{
	reflect::CDataTreeBuilder builder;
	builder.BeginMap(0u, 0u);
	AddHeader<SInputActionMapData>(builder);
	builder.Key("Actions", 0u, 0u);
	builder.BeginMap(0u, 0u);
	for (const SMapEntry& entry : Entries)
	{
		builder.Key(entry.Read->Name, 0u, 0u);
		builder.BeginMap(0u, 0u);
		builder.Key("Action", 0u, 0u);
		builder.BeginMap(0u, 0u);
		AddScalar(builder, "$asset", entry.Action.ToString());
		AddScalar(builder, "path", entry.ActionPath, EScalarStyle::DoubleQuoted);
		builder.End();
		if (entry.Read->Kind != entry.ActionKind)
		{
			AddScalar(builder, "KindOverride", enum_::ToString(entry.Read->Kind));
		}
		if (!entry.Read->Bindings.empty())
		{
			builder.Key("Bindings", 0u, 0u);
			builder.BeginSequence(0u, 0u);
			for (const FString& binding : entry.Read->Bindings)
			{
				builder.Scalar(binding, EScalarStyle::DoubleQuoted, 0u, 0u);
			}
			builder.End();
		}
		builder.End();
	}
	builder.End();
	builder.End();
	return EmitBuilt<SInputActionMapData>(builder, Out, Error);
}


// The cooked import table of a document whose references may name nothing but Known; anything else is a null GUID in it.
struct SKnownImports final : reflect::SCookSink
{
	virtual uint32 ImportIndex (SAssetId64 Target, EDepFlags /*Flags*/) override
	{
		const auto known = std::find_if(
			Imports.begin(), Imports.end(), [Target] (const SAssetId& Id) { return MakeAssetId64(Id) == Target; });
		if (known != Imports.end())
		{
			return static_cast<uint32>(known - Imports.begin());
		}
		Imports.push_back(SAssetId {});
		return static_cast<uint32>(Imports.size() - 1u);
	}

	std::vector<SAssetId> Imports;
};


/**
 * Text, a document, as the runtime reads it: cooked as the builder cooks it and the stream read back as a full tree, which
 * makes no typed instance (AssetTool has no memory pool for one). False with Error.
 */
template <typename T>
bool ReadBack (FStringView Text, FStringView MountPath, SKnownImports& Imports, reflect::CDataTree& Out, FString& Error)
{
	reflect::CDataTree tree;
	SDiagnostic parseError;
	if (!reflect::ParseYaml(Text, tree, &parseError))
	{
		Error = parseError.Message;
		return false;
	}
	const reflect::HDataNode layers[] = { tree.GetRoot() };
	reflect::SWalkOptions options;
	options.Subject = MountPath;
	reflect::SWalkReport report;
	std::vector<uint8> cooked;
	if (!reflect::WriteCookedFromTree(
			GetTypeOf<T>(), layers, Imports, cooked, reflect::cooked::EVariant::Cook, options, &report)
		|| report.HasErrors())
	{
		Error = report.Diagnostics.empty()
			? FString::Format("it does not read as {}", reflect::TTypeTraits<T>::Name)
			: FString::Format("{}: {}", report.Diagnostics.front().FieldPath, report.Diagnostics.front().Message);
		return false;
	}
	if (reflect::ReadCookedTree(GetTypeOf<T>(), cooked, Imports.Imports, Out) != cooked.size())
	{
		Error = FString::Format("its cooked {} does not read back", reflect::TTypeTraits<T>::Name);
		return false;
	}
	return true;
}

// Where Map's document, read back, is not what the old file said: empty when it is.
[[nodiscard]] FString CompareMap (const SMapFile& Map)
{
	SKnownImports imports;
	for (const SMapEntry& entry : Map.Entries)
	{
		imports.Imports.push_back(SAssetId { entry.Action, 0u });
	}
	reflect::CDataTree tree;
	FString error;
	if (!ReadBack<SInputActionMapData>(Map.NewText, Map.NewPath, imports, tree, error))
	{
		return error;
	}
	const reflect::HDataNode actions = tree.GetRoot().FindChild("Actions");
	if (actions.GetCount() != Map.Entries.size())
	{
		return FString::Format("{} action(s) for {}", actions.GetCount(), Map.Entries.size());
	}
	for (uint32 i = 0u; i < actions.GetCount(); ++i)
	{
		const FStringView name = actions.GetKey(i);
		const reflect::HDataNode after = actions.GetValue(i);
		const SMapEntry& before = Map.Entries[i];
		if (name != before.Read->Name)
		{
			return FString::Format("the action '{}' for '{}'", name, before.Read->Name);
		}
		if (after.FindChild("Action").FindChild("$asset").GetText() != before.Action.ToString())
		{
			return FString::Format("another action asset for '{}'", name);
		}
		const reflect::HDataNode kindOverride = after.FindChild("KindOverride");
		EInputActionKind kind = before.ActionKind;
		if ((!kindOverride.IsNull() && kindOverride.IsValid()
				&& !input::ParseInputActionKind(kindOverride.GetText(), kind))
			|| kind != before.Read->Kind)
		{
			return FString::Format("another kind for '{}'", name);
		}
		const reflect::HDataNode bindings = after.FindChild("Bindings");
		if (bindings.GetCount() != before.Read->Bindings.size())
		{
			return FString::Format(
				"{} binding(s) for '{}' instead of {}", bindings.GetCount(), name, before.Read->Bindings.size());
		}
		for (uint32 k = 0u; k < bindings.GetCount(); ++k)
		{
			input::SInputBinding a;
			input::SInputBinding b;
			const FStringView text = bindings.GetValue(k).GetText();
			if (!input::ParseInputBinding(text, a) || !input::ParseInputBinding(before.Read->Bindings[k], b)
				|| !IsSameBinding(a, b))
			{
				return FString::Format("the binding '{}' of '{}' for '{}'", text, name, before.Read->Bindings[k]);
			}
		}
	}
	return FString();
}

[[nodiscard]] FString CompareAction (const SActionFile& Action)
{
	SKnownImports imports;
	reflect::CDataTree tree;
	FString error;
	if (!ReadBack<SInputActionData>(Action.NewText, Action.NewPath, imports, tree, error))
	{
		return error;
	}
	EInputActionKind kind {};
	const bool bRead = input::ParseInputActionKind(tree.GetRoot().FindChild("Kind").GetText(), kind);
	return bRead && kind == Action.Kind ? FString() : FString("another kind");
}


class CInputMigration
{
public:
	explicit CInputMigration (const SMigrateContext& InContext)
		: Context(InContext)
	{}

	SMigrateResult Run ()
	{
		if (Context.Registry == nullptr || Context.Mounts == nullptr)
		{
			return Fail(FString("it runs over a registry, and this run has none"));
		}
		FindGuids();
		FindFiles(&importers::IsLegacyInputActionPath, Actions);
		FindFiles(&importers::IsLegacyInputMapPath, Maps);
		for (SActionFile& action : Actions)
		{
			if (!Open(action))
			{
				continue;
			}
			action.Read = importers::ReadLegacyInputAction(action.Text);
			action.Kind = action.Read.Kind;
			RefuseUnreadable(action, action.Read.Notes);
		}
		for (SMapFile& map : Maps)
		{
			if (Open(map))
			{
				map.Read = importers::ReadLegacyInputMap(map.Text);
				RefuseUnreadable(map, map.Read.Notes);
				CheckNames(map);
			}
		}
		RefuseSharedNames();
		for (SMapFile& map : Maps)
		{
			if (!map.bRefused && !SettleEntries(map))
			{
				return Finish();
			}
		}
		if (!WriteTexts())
		{
			return Finish();
		}
		ReportPlan();
		if (!RunOp())
		{
			return Finish();
		}
		Print(Reports);
		return Finish();
	}

private:
	[[nodiscard]] const CRegistryView& View () const { return Context.Registry->Live(); }

	SMigrateResult Fail (FString Message)
	{
		Out.Error = std::move(Message);
		return Finish();
	}

	SMigrateResult Finish ()
	{
		Out.bComplete = Out.Refused.empty() && Out.Error.IsEmpty();
		return std::move(Out);
	}

	// ---- What the run reports ----


	struct SReport
	{
		FString Line;
		std::optional<json::CJsonObject> Json;
	};


	void Report (FString Line) { Reports.push_back({ std::move(Line), std::nullopt }); }
	void Report (json::CJsonObject Object) { Reports.push_back({ FString(), std::move(Object) }); }

	void Print (std::span<const SReport> Printed) const
	{
		for (const SReport& report : Printed)
		{
			if (Context.Output == nullptr)
			{
				return;
			}
			if (report.Json.has_value())
			{
				Context.Output->PrintJson(*report.Json);
			}
			else
			{
				Context.Output->Print(report.Line);
			}
		}
	}

	void Refuse (SInputFile& File, FString Message, uint32 Line = 0u)
	{
		SDiagnostic problem;
		problem.Severity = ESeverity::Error;
		problem.Subject = File.MountPath;
		problem.Message = FString::Format("{}: {}", ToDisplayText(File.MountPath), Message);
		problem.Line = Line;
		if (const SMount* mount = Context.Mounts->Find(GetMountNameOf(File.MountPath)); mount != nullptr)
		{
			problem.File = mount->GetSourceFile(File.MountPath.View().RightChop(mount->Name.Len() + 1u));
		}
		Out.Problems.push_back(std::move(problem));
		RefuseQuietly(File);
	}

	void RefuseQuietly (SInputFile& File)
	{
		File.bRefused = true;
		if (std::find(Out.Refused.begin(), Out.Refused.end(), File.MountPath) == Out.Refused.end())
		{
			Out.Refused.push_back(File.MountPath);
		}
	}

	// ---- The files ----

	void FindGuids ()
	{
		const CRegistryView& view = View();
		view.ForEachFile([&] (uint32 Row)
		{
			SFileData row;
			SAssetData data;
			if (view.GetFile(Row, row) && row.MetaState == EMetaState::Paired && row.Record.IsValid()
				&& view.GetRecord(row.Record, data))
			{
				Guids[data.Id.Guid].emplace_back(row.MountPath);
			}
		});
	}

	/**
	 * What keeps a reference from meaning the asset at MountPath alone: another one, in any mount, with its GUID (META003). The
	 * version 1 files name each other by path, so nothing of theirs showed it. Empty when there is none. While the root is
	 * behind the migration no verb but `migrate` writes in it, `fix` included, so the way out is a person's edit of a meta.
	 */
	[[nodiscard]] FString DescribeSharedGuid (const SGuid& Guid, FStringView MountPath) const
	{
		const auto found = Guids.find(Guid);
		if (found != Guids.end())
		{
			for (const FString& other : found->second)
			{
				if (other != MountPath)
				{
					return FString::Format(
						"{} has its GUID too (META003), so a reference may find either: give the one that is the copy a GUID of its own "
						"in its .meta (FRT.bat assets newguid makes one)",
						ToDisplayText(other));
				}
			}
		}
		return FString();
	}

	// Every legacy asset of the run's own mounts whose path IsKind takes, in path order.
	template <typename TFile>
	void FindFiles (bool (*IsKind)(FStringView) noexcept, std::vector<TFile>& Found) const
	{
		const CRegistryView& view = View();
		view.ForEachFile([&] (uint32 Row)
		{
			SFileData row;
			if (!view.GetFile(Row, row) || row.Class != EFileClass::Asset || !IsKind(row.MountPath)
				|| std::find(Context.OwnMounts.begin(), Context.OwnMounts.end(), row.Mount) == Context.OwnMounts.end())
			{
				return;
			}
			TFile& file = Found.emplace_back();
			file.MountPath = FString(row.MountPath);
			file.File = Context.Mounts->FromMountPath(row.MountPath).value_or(std::filesystem::path());
			file.NewPath = GetDocumentPath(row.MountPath);
			if (const std::optional<SStoredFile> stored = FindStoredFile(view, row.MountPath); stored.has_value())
			{
				file.Record = stored->Record;
				if (stored->MetaState == EMetaState::Paired)
				{
					file.Guid = stored->Guid;
				}
			}
		});
		std::sort(
			Found.begin(), Found.end(),
			[] (const TFile& A, const TFile& B) { return LessPortableThenBytes(A.MountPath, B.MountPath); });
	}

	// Reads File's text, once: its bytes are the precondition of its write. False, refused, when it cannot be migrated at all.
	bool Open (SInputFile& File)
	{
		if (!File.Guid.IsValid())
		{
			Refuse(File, FString("it has no meta: run FRT.bat assets migrate metas first"));
			return false;
		}
		if (FString shared = DescribeSharedGuid(File.Guid, File.MountPath); !shared.IsEmpty())
		{
			Refuse(File, std::move(shared));
			return false;
		}
		if (Exists(File.NewPath) || Exists(GetMetaPath(File.NewPath)))
		{
			Refuse(
				File,
				FString::Format(
					"it would become {}, which exists already (or its meta does): settle the two by hand",
					ToDisplayText(File.NewPath)));
			return false;
		}
		if (const FString outside = DescribeNoDocument(File.NewPath, Context.Registry->GetRules()); !outside.IsEmpty())
		{
			Refuse(File, FString::Format("it cannot become a document: {}", outside));
			return false;
		}
		FString bytes;
		const platform::EStableRead read = platform::ReadFileChunksStable(
			File.File, [&bytes] (std::span<const uint8> Chunk)
		{
			bytes += FStringView(reinterpret_cast<const char*>(Chunk.data()), static_cast<uint32>(Chunk.size()));
		});
		File.Hash = hash::HashContent(bytes.View().AsBytes());
		std::optional<FString> text =
			read == platform::EStableRead::Stable ? platform::DecodeTextFile(std::move(bytes)) : std::nullopt;
		if (!text.has_value() || !text->IsValidUtf8())
		{
			Refuse(File, FString("it cannot be read as text (gone, changing while read, or not UTF-8)"));
			return false;
		}
		File.Text = std::move(*text);
		return true;
	}

	[[nodiscard]] bool Exists (FStringView MountPath) const
	{
		const std::optional<std::filesystem::path> path = Context.Mounts->FromMountPath(MountPath);
		return path.has_value() && platform::Stat(*path).has_value();
	}

	void RefuseUnreadable (SInputFile& File, std::span<const importers::SLegacyInputNote> Notes)
	{
		for (const importers::SLegacyInputNote& note : Notes)
		{
			if (note.bUnreadable)
			{
				Refuse(File, FString::Format("line {}: {}: settle it by hand", note.Line, note.Text), note.Line);
			}
		}
	}

	// X.frtinputaction and X.frtinputmap would both become X.frt: neither is taken before the user names one otherwise.
	void RefuseSharedNames ()
	{
		const auto claim = [this] (SInputFile& File)
		{
			const auto [known, bNew] = Claimed.emplace(File.NewPath.FoldCase(), &File);
			if (!bNew)
			{
				for (const auto [one, other] : { std::pair(&File, known->second), std::pair(known->second, &File) })
				{
					Refuse(
						*one,
						FString::Format(
							"it would become {}, and so would {}: rename one of the two", ToDisplayText(one->NewPath),
							ToDisplayText(other->MountPath)));
				}
			}
		};
		std::for_each(Actions.begin(), Actions.end(), claim);
		std::for_each(Maps.begin(), Maps.end(), claim);
	}

	// A name is its entry's key in the document: there must be one, and only one entry with it.
	void CheckNames (SMapFile& Map)
	{
		std::map<FStringView, uint32> lines;
		uint32 emptyLine = 0u;
		for (const SLegacyInputMap::SAction& action : Map.Read.Actions)
		{
			if (action.Name.IsEmpty())
			{
				Refuse(
					Map,
					emptyLine == 0u
						? FString::Format(
							"line {} names no action, and an entry of the document is found by its name", action.Line)
						: FString::Format(
							"lines {} and {} name no action, and an entry of the document is found by its name",
							emptyLine, action.Line),
					action.Line);
				emptyLine = action.Line;
				continue;
			}
			if (action.Name.View().StartsWith('$'))
			{
				Refuse(
					Map,
					FString::Format(
						"line {}: the action name '{}' starts with '$', which a document keeps for keys of its own",
						action.Line, action.Name),
					action.Line);
				continue;
			}
			if (const auto [known, bNew] = lines.emplace(action.Name.View(), action.Line); !bNew)
			{
				Refuse(
					Map,
					FString::Format(
						"lines {} and {} both name the action '{}', and a document holds an entry once", known->second,
						action.Line, action.Name),
					action.Line);
			}
		}
	}

	// ---- The maps' actions ----

	/**
	 * Map's entries, by name, each with the action its name means. An action without a file is made only once the whole map is
	 * settled: a refused map makes none. False when the run must stop.
	 */
	bool SettleEntries (SMapFile& Map)
	{
		std::vector<std::pair<size_t, FString>> missing;   // an entry and the document its action becomes
		for (const SLegacyInputMap::SAction& action : Map.Read.Actions)
		{
			SMapEntry entry;
			entry.Read = &action;
			const auto refuse = [&] (FString Message)
			{
				Refuse(
					Map, FString::Format("line {}: the action '{}' {}", action.Line, action.Name, Message),
					action.Line);
			};
			importers::EReferenceProblem problem {};
			const std::optional<FString> path = importers::MakeActionMountPath(Map.MountPath, action.Name, problem);
			if (!path.has_value())
			{
				refuse(FString("names no file below the Input folder"));
				continue;
			}
			FString document = GetDocumentPath(*path);
			SDiagnostic ambiguous;
			std::optional<SRecordId> record = View().FindByPath(*path, &ambiguous);
			if (!record.has_value() && !ambiguous.Message.IsEmpty())
			{
				refuse(FString::Format("is ambiguous: {}", ambiguous.Message));
				continue;
			}
			if (!record.has_value())
			{
				if (Exists(*path))
				{
					refuse(FString::Format("is {}, a file that is no asset", ToDisplayText(*path)));
					continue;
				}
				record = View().FindByPath(document);
			}
			const auto claimed = Claimed.find(document.FoldCase());
			if (!record.has_value() && claimed != Claimed.end()
				&& importers::IsLegacyInputActionPath(claimed->second->MountPath))
			{
				// A name with a dot is no `.frtinputaction` path of its own (MakeActionMountPath), but a file of that name becomes
				// the document it means.
				record = claimed->second->Record;
			}
			if (record.has_value())
			{
				if (FString why; !UseAction(*record, entry, why))
				{
					refuse(std::move(why));
					continue;
				}
			}
			else if (const FString why = SettleDocumentPath(document, *Context.Mounts); !why.IsEmpty())
			{
				refuse(FString::Format("has no file, and none can be made for it: {}", why));
				continue;
			}
			else if (const FString outside = DescribeNoDocument(document, Context.Registry->GetRules());
				!outside.IsEmpty())
			{
				refuse(FString::Format("has no file, and none can be made for it: {}", outside));
				continue;
			}
			else if (claimed != Claimed.end() || Exists(document) || Exists(GetMetaPath(document)))
			{
				refuse(FString::Format(
					"has no file, and {}, where it would get one, is taken{}", ToDisplayText(document),
					claimed != Claimed.end()
						? FString::Format(" by {}", ToDisplayText(claimed->second->MountPath))
						: FString()));
				continue;
			}
			else
			{
				missing.emplace_back(Map.Entries.size(), document);
			}
			Map.Entries.push_back(std::move(entry));
		}
		if (Map.bRefused)
		{
			return true;
		}
		for (const auto& [index, document] : missing)
		{
			SMapEntry& entry = Map.Entries[index];
			const SActionFile* action = GetOrMakeAction(document, entry.Read->Kind, Map);
			if (action == nullptr)
			{
				return false;
			}
			entry.Action = action->Guid;
			entry.ActionPath = action->NewPath;
			entry.ActionKind = action->Kind;
		}
		std::sort(
			Map.Entries.begin(), Map.Entries.end(),
			[] (const SMapEntry& A, const SMapEntry& B) { return A.Read->Name.View() < B.Read->Name.View(); });
		return true;
	}

	// The action asset Record is, as Entry's. False with Why when it is none, or one this run leaves as it is.
	bool UseAction (SRecordId Record, SMapEntry& Entry, FString& Why) const
	{
		SAssetData data;
		if (!View().GetRecord(View().GetOwner(Record), data) || data.Type != GetTypeOf<SInputActionData>())
		{
			Why = FString::Format("is {}, which is no input action", ToDisplayText(data.MountPath));
			return false;
		}
		const auto moved = std::find_if(
			Actions.begin(), Actions.end(),
			[&] (const SActionFile& Action) { return Action.MountPath == data.MountPath; });
		if (moved != Actions.end())
		{
			if (moved->bRefused)
			{
				Why = FString::Format(
					"is {}, which this run leaves as it is: settle that file first", ToDisplayText(data.MountPath));
				return false;
			}
			Entry.Action = moved->Guid;
			Entry.ActionPath = moved->NewPath;
			Entry.ActionKind = moved->Kind;
			return true;
		}
		const std::optional<SStoredFile> stored = FindStoredFile(View(), data.MountPath);
		if (!stored.has_value() || stored->MetaState != EMetaState::Paired)
		{
			Why = FString::Format(
				"is {}, which has no meta: run FRT.bat assets migrate metas first", ToDisplayText(data.MountPath));
			return false;
		}
		if (const FString shared = DescribeSharedGuid(data.Id.Guid, data.MountPath); !shared.IsEmpty())
		{
			Why = FString::Format("is {}, and {}", ToDisplayText(data.MountPath), shared);
			return false;
		}
		Entry.Action = data.Id.Guid;
		Entry.ActionPath = data.MountPath;
		STagValue kind;
		Entry.ActionKind = View().GetTag(data.Record, "Kind", kind) && kind.Type == ETagType::Enum
			? static_cast<EInputActionKind>(kind.Bits)
			: EInputActionKind::Button;
		return true;
	}

	/**
	 * The action the run makes at Document for a map that names it, with that map's kind: the first map by path decides, and a
	 * later one that wants another kind gets an override. Its GUID is the one `migrate metas` would give the file. Null, with
	 * the run's error, when none can be made.
	 */
	const SActionFile* GetOrMakeAction (const FString& Document, EInputActionKind Kind, const SMapFile& Map)
	{
		const FString folded = Document.FoldCase();
		if (const auto known = Created.find(folded); known != Created.end())
		{
			const SActionFile& action = known->second;
			if (action.Kind != Kind)
			{
				Report(FString::Format(
					"  kind      {}: made {} as {} has it; {} has {}", ToDisplayText(action.NewPath),
					enum_::ToString(action.Kind), ToDisplayText(action.MadeFor), ToDisplayText(Map.MountPath),
					enum_::ToString(Kind)));
			}
			return &action;
		}
		const SMount* mount = Context.Mounts->Find(GetMountNameOf(Document));
		if (mount == nullptr || (mount->Kind != EMountKind::Engine && Context.ProjectSalt.IsEmpty()))
		{
			Out.Error = FString::Format(
				"no GUID can be made for {}: the run does not say what the project's are salted with",
				ToDisplayText(Document));
			return nullptr;
		}
		SActionFile action;
		action.bCreated = true;
		action.Kind = Kind;
		action.MadeFor = Map.MountPath;
		action.NewPath = UseMadeFolders(Document);
		FString error;
		if (!EmitAction(Kind, action.NewText, error))
		{
			Out.Error = FString::Format("{} cannot be written: {}", ToDisplayText(Document), error);
			return nullptr;
		}
		action.Guid = MakeCreateMetaGuid(
			GetMountAssetSalt(*mount, Context.ProjectSalt), action.NewPath,
			hash::HashContent(action.NewText.View().AsBytes()), [&] (const SGuid& Guid)
		{
			return View().Find(SAssetId { Guid, 0u }).has_value()
				|| std::any_of(
					Created.begin(), Created.end(), [&] (const auto& Other) { return Other.second.Guid == Guid; });
		});
		return &Created.emplace(folded, std::move(action)).first->second;
	}

	// Document with its folders as the first action made in each spells them: one that is not there yet is made once, under one
	// name, however the maps write it.
	[[nodiscard]] FString UseMadeFolders (FStringView Document)
	{
		FString path;
		for (const FStringView name : GetMountPathParent(Document).RightChop(1u).Split('/'))
		{
			path = MakeChildMountPath(path, name);
			path = Folders.emplace(path.FoldCase(), path).first->second;
		}
		return MakeChildMountPath(path, GetMountPathLeaf(Document));
	}

	// ---- The documents ----

	// Every document's text, compared with what the old file said. False, with the run's error, when one cannot be written or
	// reads back otherwise: nothing in the root is written then, since the fault is the migration's and not the file's.
	bool WriteTexts ()
	{
		const auto check = [this] (SInputFile& File, bool bEmitted, FString Problem, FString Difference)
		{
			if (bEmitted && Difference.IsEmpty())
			{
				return true;
			}
			Out.Error = bEmitted
				? FString::Format(
					"{}: its document reads back with {}; nothing in {} was written",
					ToDisplayText(File.NewPath), Difference, Context.RootMountPath)
				: FString::Format(
					"{} cannot be written: {}; nothing in {} was written",
					ToDisplayText(File.NewPath), Problem, Context.RootMountPath);
			return false;
		};
		for (SActionFile& action : Actions)
		{
			FString error;
			if (!action.bRefused)
			{
				const bool bEmitted = EmitAction(action.Kind, action.NewText, error);
				if (!check(action, bEmitted, error, bEmitted ? CompareAction(action) : FString()))
				{
					return false;
				}
			}
		}
		for (SMapFile& map : Maps)
		{
			FString error;
			if (map.bRefused)
			{
				continue;
			}
			const bool bEmitted = EmitMap(map.Entries, map.NewText, error);
			if (!check(map, bEmitted, error, bEmitted ? CompareMap(map) : FString()))
			{
				return false;
			}
			if (!FitsOpJournalFrame(MakeWrite(map.NewPath, map.NewText, map.Hash)))
			{
				Out.Error = FString::Format(
					"{} would be past what the operation journal holds in one step; nothing in {} was written",
					ToDisplayText(map.NewPath), Context.RootMountPath);
				return false;
			}
		}
		return true;
	}

	// What File's document leaves out: Said, a line of its own that is one of them (empty: none), and the notes of its reader.
	void ReportOmitted (const SInputFile& File, FString Said, std::span<const importers::SLegacyInputNote> Notes)
	{
		std::vector<FString> lines;
		if (!Said.IsEmpty())
		{
			lines.push_back(std::move(Said));
		}
		for (const importers::SLegacyInputNote& note : Notes)
		{
			lines.push_back(FString::Format("{}: {}", note.Line, note.Text));
		}
		if (lines.empty())
		{
			return;
		}
		for (const FString& line : lines)
		{
			Omitted.push_back(
				{ FString::Format("  omits     {}:{}", ToDisplayText(File.MountPath), line), std::nullopt });
		}
		Omitted.push_back({
			FString(),
			json::CJsonObject()
				.AddString("kind", "omits")
				.AddString("step", Step)
				.AddString("path", File.MountPath)
				.AddStringArray("lines", lines)
				.AddBool("dryRun", Context.bDryRun)
		});
	}

	[[nodiscard]] json::CJsonObject MakeJson (const SInputFile& File, FStringView Kind) const
	{
		json::CJsonObject object;
		object.AddString("kind", Kind)
			.AddString("step", Step)
			.AddString("path", File.MountPath)
			.AddString("to", File.NewPath)
			.AddString("guid", File.Guid.ToString());
		return object;
	}

	void ReportPlan ()
	{
		const FStringView renamed = Context.bDryRun ? FStringView("  would rename") : FStringView("  renamed  ");
		for (const SActionFile& action : Actions)
		{
			if (action.bRefused)
			{
				continue;
			}
			Report(FString::Format(
				"{} {} -> {} ({})", renamed, ToDisplayText(action.MountPath), ToDisplayText(action.NewPath),
				enum_::ToString(action.Kind)));
			const FStringView stem = GetDocumentStem(action.NewPath);
			const bool bNameIsStem = !action.Read.Name.has_value() || GetMountPathLeaf(*action.Read.Name) == stem;
			ReportOmitted(
				action,
				bNameIsStem
					? FString()
					: FString::Format(
						"{}: it says '{}', but an action is named by its file: '{}'", action.Read.NameLine,
						*action.Read.Name, stem),
				action.Read.Notes);
			Report(MakeJson(action, "action")
				.AddString("inputKind", enum_::ToString(action.Kind))
				.AddString("name", action.Read.Name.value_or(FString(stem)))
				.AddBool("nameIsStem", bNameIsStem)
				.AddBool("created", false)
				.AddBool("dryRun", Context.bDryRun));
		}
		for (const auto& [folded, action] : Created)
		{
			Report(FString::Format(
				"  {} {} ({}): {} names it, and it had no file",
				Context.bDryRun ? FStringView("would create") : FStringView("created  "), ToDisplayText(action.NewPath),
				enum_::ToString(action.Kind), ToDisplayText(action.MadeFor)));
			Report(MakeJson(action, "action")
				.AddString("inputKind", enum_::ToString(action.Kind))
				.AddString("name", GetDocumentStem(action.NewPath))
				.AddBool("nameIsStem", true)
				.AddBool("created", true)
				.AddBool("dryRun", Context.bDryRun));
		}
		for (const SMapFile& map : Maps)
		{
			if (map.bRefused)
			{
				continue;
			}
			Report(FString::Format(
				"{} {} -> {} ({} action(s))", renamed, ToDisplayText(map.MountPath), ToDisplayText(map.NewPath),
				map.Entries.size()));
			const bool bReordered = !std::is_sorted(
				map.Read.Actions.begin(), map.Read.Actions.end(),
				[] (const SLegacyInputMap::SAction& A, const SLegacyInputMap::SAction& B)
			{
				return A.Name.View() < B.Name.View();
			});
			if (bReordered)
			{
				Omitted.push_back({
					FString::Format(
						"  order     {}: its actions stood in another order; the document, and what reads it, has them by name",
						ToDisplayText(map.MountPath)),
					std::nullopt
				});
			}
			std::vector<FString> overrides;
			for (const SMapEntry& entry : map.Entries)
			{
				if (entry.Read->Kind != entry.ActionKind)
				{
					Report(FString::Format(
						"  override  {}: '{}' is {} here and its action {} is {}: KindOverride: {}",
						ToDisplayText(map.MountPath), entry.Read->Name, enum_::ToString(entry.Read->Kind),
						ToDisplayText(entry.ActionPath), enum_::ToString(entry.ActionKind),
						enum_::ToString(entry.Read->Kind)));
					overrides.push_back(entry.Read->Name);
				}
			}
			ReportOmitted(map, FString(), map.Read.Notes);
			Report(MakeJson(map, "map")
				.AddUInt("actions", map.Entries.size())
				.AddStringArray("overrides", overrides)
				.AddBool("reordered", bReordered)
				.AddBool("dryRun", Context.bDryRun));
		}
	}

	// ---- The op ----

	// Plans the root's op and, unless this is a dry run, runs it and scans what it touched. False when nothing was written.
	bool RunOp ()
	{
		std::vector<SInputFile*> planned;
		std::vector<SRecordId> records;
		std::map<SGuid, FString> newPaths;
		const auto add = [&] (SInputFile& File)
		{
			if (!File.bRefused)
			{
				planned.push_back(&File);
				records.push_back(File.Record);
				newPaths.emplace(File.Guid, File.NewPath);
			}
		};
		std::for_each(Actions.begin(), Actions.end(), add);
		std::for_each(Maps.begin(), Maps.end(), add);
		if (planned.empty())
		{
			return true;   // an action is made only for a map that moves
		}
		std::vector<SAssetOpStep> hints = PlanHintRefreshes(
			*Context.Mounts, View(), Context.OwnMounts, records, newPaths, "moved input files", Out.Problems);
		for (const SAssetOpStep& hint : hints)
		{
			Report(FString::Format(
				"  {} {} (references to moved input files name their new paths)",
				Context.bDryRun ? FStringView("would refresh") : FStringView("refreshed"), ToDisplayText(hint.Path)));
			Report(json::CJsonObject()
				.AddString("kind", "hints")
				.AddString("step", Step)
				.AddString("path", hint.Path)
				.AddBool("dryRun", Context.bDryRun));
		}
		const uint32 changed = static_cast<uint32>(planned.size() + Created.size() + hints.size());
		if (Context.bDryRun)
		{
			Print(Omitted);
			Out.Changed = changed;
			return true;
		}
		if (Context.Writer == nullptr)
		{
			Out.Error = FString::Format("no writer for {} (a read-only run cannot migrate)", Context.RootMountPath);
			return false;
		}
		const auto refuseAll = [&]
		{
			for (SInputFile* file : planned)
			{
				RefuseQuietly(*file);
			}
			return false;
		};
		std::vector<SAssetMove> moves;
		std::vector<FString> touched;
		for (const SInputFile* file : planned)
		{
			moves.push_back({ .From = file->MountPath, .To = file->NewPath });
			touched.insert(
				touched.end(),
				{ file->MountPath, file->NewPath, GetMetaPath(file->MountPath), GetMetaPath(file->NewPath) });
		}
		SAssetOp op;
		if (!PlanMoveAssets(*Context.Writer, moves, op, Out.Problems))
		{
			return refuseAll();
		}
		op.Verb = FString("migrate documents");
		// Each document where its Move puts the file, over the bytes the old file held.
		for (const SInputFile* file : planned)
		{
			op.Steps.push_back(MakeWrite(file->NewPath, file->NewText, file->Hash));
		}
		for (const auto& [folded, action] : Created)
		{
			SAssetMeta meta;
			meta.Guid = action.Guid;
			FString text;
			SDiagnostic error;
			// The writer makes no folder, and a map may name an action in one that is not there.
			const std::filesystem::path folder =
				Context.Mounts->FromMountPath(action.NewPath).value_or(std::filesystem::path()).parent_path();
			std::error_code ec;
			std::filesystem::create_directories(folder, ec);
			if (!EmitMeta(meta, text, &error) || ec)
			{
				Out.Error = FString::Format(
					"{} cannot be made: {}", ToDisplayText(action.NewPath),
					ec ? FString(ec.message().c_str()) : error.Message);
				return false;
			}
			op.Steps.push_back(MakeWrite(GetMetaPath(action.NewPath), text, std::nullopt));
			op.Steps.push_back(MakeWrite(action.NewPath, action.NewText, std::nullopt));
			op.PlannedGuids.push_back(action.Guid);
			touched.insert(touched.end(), { action.NewPath, GetMetaPath(action.NewPath) });
		}
		for (SAssetOpStep& hint : hints)
		{
			touched.push_back(hint.Path);
			op.Steps.push_back(std::move(hint));
		}
		Print(Omitted);
		const SAssetCommandResult result = RunAssetOp(*Context.Writer, std::move(op));
		Out.Problems.insert(Out.Problems.end(), result.Problems.begin(), result.Problems.end());
		if (result.IsOk() || result.Report.bChangedDisk)
		{
			(void)Context.Registry->ScanPathsSynchronous(touched);
		}
		if (!result.IsOk())
		{
			return refuseAll();
		}
		Out.Changed = changed;
		return true;
	}

	const SMigrateContext& Context;
	SMigrateResult Out;
	std::vector<SActionFile> Actions;
	std::vector<SMapFile> Maps;
	std::map<SGuid, std::vector<FString>> Guids;   // of every mount's assets with a meta, whatever their kind: the files that have each
	std::map<FString, SInputFile*> Claimed;        // the legacy files, by the folded path of the document each becomes
	std::map<FString, SActionFile> Created;        // by folded document path
	std::map<FString, FString> Folders;            // those of the actions made, as they are spelled, by folded path
	std::vector<SReport> Reports;                  // printed once they are true
	std::vector<SReport> Omitted;                  // printed before the op: what the documents do not keep of the old files
};
}


SMigrateResult MigrateDocumentsInput (const SMigrateContext& Context)
{
	return CInputMigration(Context).Run();
}
}

#endif
