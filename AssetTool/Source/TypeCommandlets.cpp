/**
 * The reflected types' verbs (design §13.2, §6.6, §6.8; M5): types, schemas and schema-lock. They read the process-wide
 * type registry the host filled at start-up - Core's types (RegisterCoreTypes), and the project's game module's when it
 * loaded (CCommandletContext::GameModule) - and open no asset registry, so they scan nothing.
 *
 *   types [--markdown]       every named reflected type (structs, enums, flag enums, custom value types) with its kind,
 *                            role, version, module, base, former names, fields, enum entries and computed tags, then
 *                            every asset type; --markdown writes the same as a Markdown reference.
 *   schemas [--check]        the one JSON Schema of the `.frt` documents (Reflect/JsonSchemaWriter.h): with --engine
 *                            Core's types into the committed <engine>/Schemas/frt.schema.json (through the VCS
 *                            provider: CheckOut, then WriteFileAtomic); for a project Core's and the game module's into
 *                            <project>/Local/Schemas/frt.schema.json (a local file). --check writes nothing and fails
 *                            when the file differs from what the code gives (CRLF in the working copy is no difference).
 *   schema-lock [--update]   the module's schema lock (Reflect/SchemaLock.h): with --engine Core's
 *                            <engine>/Schemas/Core.types.lock.yml, for a project the game module's
 *                            <project>/Schemas/<Module>.types.lock.yml. Without --update it checks the committed file
 *                            against the code (TYPE002); with --update it writes the code's lock through the provider.
 *
 * Who runs. None of them writes what a mount's owner writes (metas, snapshots, Content/), so none takes the writer lock
 * (SCommandlet::bWritesProject false): the lock and the schemas are code artifacts a person writes with a command, and
 * every one of these verbs runs beside an open editor. A read-only run (--ci, -Assets:ReadOnly=1) writes nothing, so
 * `schemas` without --check and `schema-lock --update` refuse it as a usage error. `schemas` and `schema-lock` need a
 * project or --engine; `types` lists Core's types with neither.
 *
 * Without the game module (not built, or a build that does not load): `types` lists Core's types and says so; `schemas`
 * writes a project schema of Core's types and says so, and `schemas --check` and `schema-lock` say on stderr what they
 * could not check and exit 0 (as validate does without the module); `schema-lock --update` refuses, since it would write
 * a lock without the module's types. A module whose types the registry refused (at registration or at finalize) cannot be
 * locked either, nor code that breaks a lock rule by itself (a former type name that a live type has, or that two types
 * share): --update exits with 1 and writes nothing, naming the refusal or the TYPE002 problems.
 *
 * The schema needs editor data (Tooltip, Range, keyed arrays): a build without it refuses to write one (WriteJsonSchema
 * says so), so the committed schema and `--check` always come from a tool build.
 *
 * Exit codes: 0 done (a check that holds); 1 a check that fails (TYPE002, a schema out of date or missing), or nothing
 * could be written (the provider refused, a refused type, a TYPE002 problem of the code itself, no game module for
 * --update); 2 usage (a writing mode in a read-only run included).
 */
#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

#include "Enum.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Meta/Safety.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Engine/GameModule.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/JsonSchemaWriter.h"
#include "Reflect/SchemaLock.h"
#include "Reflect/TypeRegistry.h"
#include "Unicode/DisplayText.h"

#include "Commandlet.h"
#include "TypeCommandlets.h"


namespace frt::assettool
{
namespace
{
using reflect::CTypeRegistry;
using reflect::EKind;
using reflect::STypeInfo;
using reflect::TypeId;

// The engine's file name of the generated schema, in <engine>/Schemas/ (committed) and <project>/Local/Schemas/ (local).
constexpr FStringLiteral SchemaFileName = "frt.schema.json";
constexpr FStringLiteral CoreModule = "Core";

FString DisplayPath (const std::filesystem::path& Path)
{
	return unicode::ToDisplayText(FString::FromPath(Path));
}

// A diagnostic as the meta verbs print it (MetaCommandlets.cpp): the text line, and {"kind":"problem",...} with --json.
void PrintProblem (const CCommandletContext& Context, const SDiagnostic& Problem)
{
	const FString code = Problem.Code != 0u ? FormatDiagnosticCode(Problem.Code) : FString("-");
	FString where;
	if (!Problem.File.IsEmpty())
	{
		where = Problem.Line > 0u ? FString::Format(" ({}:{})", Problem.File, Problem.Line) : FString::Format(" ({})", Problem.File);
	}
	const FString field = Problem.FieldPath.IsEmpty() ? FString() : FString::Format(" {}", Problem.FieldPath);
	Context.Print(FString::Format("  {:<8} {:<8} {}{}{}: {}", code, GetSeverityName(Problem.Severity), unicode::ToDisplayText(Problem.Subject),
		field, where, Problem.Message));
	Context.PrintJson(CJsonObject().AddString("kind", "problem").AddString("code", Problem.Code != 0u ? code.View() : FStringView())
		.AddString("severity", GetSeverityName(Problem.Severity)).AddString("subject", Problem.Subject).AddString("file", Problem.File)
		.AddUInt("line", Problem.Line).AddUInt("column", Problem.Column).AddString("field", Problem.FieldPath).AddString("message", Problem.Message));
}

// The game module of a project run that loaded (its name is the module its types were registered under, the name of its
// lock file); nullptr with --engine, without a project, or when it did not load.
const CGameModule* GetLoadedGameModule (const CCommandletContext& Context)
{
	return Context.GameModule != nullptr && Context.GameModule->IsLoaded() ? Context.GameModule : nullptr;
}

using type_verbs::CheckLiveLock;
using type_verbs::DescribeMissingGameModule;
using type_verbs::FindRefusedLockTypes;

// File's text with every CR dropped, so a working copy git checked out with CRLF compares equal to the LF the writers
// write; nullopt when it cannot be read (missing included).
std::optional<FString> ReadWithoutCarriageReturns (const std::filesystem::path& File)
{
	std::optional<FString> text = platform::ReadFileText(File, ETextFileEncoding::Raw);
	if (!text.has_value())
	{
		return std::nullopt;
	}
	if (text->Contains('\r'))
	{
		*text = text->Replace("\r", "");
	}
	return text;
}

[[nodiscard]] bool Exists (const std::filesystem::path& File)
{
	return platform::Stat(File).has_value();
}

/**
 * Writes Text to File (creating its folder): a committed file (bVcs) through the root's VCS provider first - CheckOut of
 * a file that exists, as Perforce wants it, nothing for a new one (FRT never stages: the person adds it) - then
 * platform::WriteFileAtomic. False with OutError set when either refused; nothing was written then.
 */
bool WriteGeneratedFile (const CCommandletContext& Context, const std::filesystem::path& Root, const std::filesystem::path& File, FStringView Text,
	bool bVcs, FString& OutError)
{
	if (bVcs && Exists(File))
	{
		const FString setting = assets::SAssetEditorSettings::FromConfig(Context.GetConfig()).VcsProvider;
		if (const std::unique_ptr<assets::IVcsProvider> provider = assets::MakeVcsProvider(setting, FString::FromPath(Root)); provider != nullptr)
		{
			const FString files[] = { FString::FromPath(File) };
			if (const assets::SVcsResult result = provider->CheckOut(files); result.Error != assets::EVcsError::None)
			{
				OutError = FString::Format("VCS002 the VCS refused to open {} for edit: {}", DisplayPath(File), result.Message);
				return false;
			}
		}
	}
	FString error;
	if (!platform::WriteFileAtomic(File, Text, true, &error))
	{
		OutError = FString::Format("cannot write {}: {}", DisplayPath(File), error);
		return false;
	}
	return true;
}

// A verb that writes refuses a read-only run: --ci and -Assets:ReadOnly=1 ask for nothing to be written.
int32 RefuseReadOnly (const CCommandletContext& Context, FStringView What)
{
	return Context.Fail(ExitUsage, FString::Format("{}: a read-only run (--ci, -Assets:ReadOnly=1) writes nothing", What));
}

int32 RequireMount (const CCommandletContext& Context, FStringView Verb)
{
	return Context.Fail(ExitUsage, FString::Format("{}: no project to act on. Run it in a project's directory, with --project=<file>, "
		"or with --engine for the engine's own types", Verb));
}


// ---- types ----

// A named type of the registry: what has an entry of its own in `types`, the lock and the schema's $defs. Scalars,
// containers and references are named after what they hold; "$opaque" stands for FRT_TRANSIENT members.
[[nodiscard]] bool IsListedType (const STypeInfo& Info) noexcept
{
	const bool bNamedKind = Info.Kind == EKind::Struct || Info.Kind == EKind::Enum || Info.Kind == EKind::Flags || Info.Kind == EKind::Custom;
	return bNamedKind && Info.bBound && !Info.bRefused && !Info.Name.IsEmpty() && !Info.Name.StartsWith('$');
}

// The listed types, sorted by name (ordinal), as `types` prints them: Core's, and the game module's when it loaded.
std::vector<const STypeInfo*> CollectTypes (const CTypeRegistry& Registry)
{
	std::vector<const STypeInfo*> types;
	for (uint32 i = 0u, count = Registry.GetCount(); i < count; ++i)
	{
		const STypeInfo* info = Registry.Get(static_cast<TypeId>(i));
		if (info != nullptr && IsListedType(*info))
		{
			types.push_back(info);
		}
	}
	std::sort(types.begin(), types.end(), [] (const STypeInfo* A, const STypeInfo* B) { return A->Name < B->Name; });
	return types;
}

FStringView GetTypeName (const CTypeRegistry& Registry, TypeId Type)
{
	const STypeInfo* info = Registry.Get(Type);
	return info != nullptr ? info->Name : FStringView();
}

template <typename TNames>
std::vector<FString> ToStrings (const TNames& Names)
{
	std::vector<FString> strings;
	for (const FStringView name : Names)
	{
		strings.emplace_back(name);
	}
	return strings;
}

FString JoinNames (const std::vector<FString>& Names, FStringView Quote = {})
{
	FString text;
	for (const FString& name : Names)
	{
		text += text.IsEmpty() ? "" : ", ";
		text += Quote;
		text += name;
		text += Quote;
	}
	return text;
}

std::vector<FString> GetEntryNames (const STypeInfo& Info)
{
	std::vector<FString> names;
	for (const reflect::SEnumEntryInfo& entry : Info.EnumEntries)
	{
		names.emplace_back(entry.Name);
	}
	return names;
}

// The fields a type's documents hold: FRT_TRANSIENT members are no part of them.
template <typename TFunction>
void ForEachSerializedField (const STypeInfo& Info, TFunction&& Function)
{
	for (const reflect::SFieldInfo& field : Info.Fields)
	{
		if (!reflect::HasAnyFlags(field.Flags, reflect::EFieldFlags::Transient))
		{
			Function(field);
		}
	}
}

// The tooltip the descriptor's editor data gives a field or (Field null) the type: read while bound, on the main thread,
// as the JSON Schema writer does. Empty without editor data.
FStringView GetTooltip (const STypeInfo& Info, const reflect::SFieldInfo* Field)
{
#if FRT_WITH_EDITOR_DATA
	if (Info.bBound && Info.Desc != nullptr)
	{
		if (Field == nullptr)
		{
			return Info.Desc->Meta != nullptr ? FStringView(Info.Desc->Meta->Tooltip) : FStringView();
		}
		const size_t index = static_cast<size_t>(Field - Info.Fields.data());
		if (index < Info.Desc->Fields.size() && Info.Desc->Fields[index].Meta != nullptr)
		{
			return Info.Desc->Fields[index].Meta->Tooltip;
		}
	}
#else
	(void)Info;
	(void)Field;
#endif
	return {};
}

// Text in a Markdown table cell: its own lines joined and its pipes escaped.
FString MarkdownCell (FStringView Text)
{
	FString cell(Text);
	cell = cell.Replace("\r", "").Replace("\n", " ").Replace("|", "\\|");
	return cell;
}

FString DescribeTypeLine (const STypeInfo& Info, const CTypeRegistry& Registry)
{
	FString line = FString::Format("{}  {} {} v{} {}", Info.Name, enum_::ToString(Info.Kind), enum_::ToString(Info.Role), Info.Version, Info.Module);
	if (Info.Base != reflect::InvalidTypeId)
	{
		line.AppendFormat(", base {}", GetTypeName(Registry, Info.Base));
	}
	if (!Info.FormerTypeNames.empty())
	{
		line.AppendFormat(", formerly {}", JoinNames(ToStrings(Info.FormerTypeNames)));
	}
	return line;
}

void PrintTypesText (const CCommandletContext& Context, const CTypeRegistry& Registry, const std::vector<const STypeInfo*>& Types)
{
	Context.Print(FString::Format("Reflected types ({}):", Types.size()));
	for (const STypeInfo* info : Types)
	{
		Context.Print("  " + DescribeTypeLine(*info, Registry));
		ForEachSerializedField(*info, [&] (const reflect::SFieldInfo& Field)
		{
			FString line = FString::Format("    {}: {}", Field.Name, GetTypeName(Registry, Field.Type));
			if (Field.Flags != reflect::EFieldFlags::None)
			{
				line.AppendFormat("  {}", enum_::FormatFlags(Field.Flags));
			}
			if (!Field.FormerNames.empty())
			{
				line.AppendFormat("  (formerly {})", JoinNames(ToStrings(Field.FormerNames)));
			}
			Context.Print(line);
		});
		if (!info->EnumEntries.empty())
		{
			Context.Print(FString::Format("    entries: {}", JoinNames(GetEntryNames(*info))));
		}
		for (const reflect::SComputedTagInfo& tag : info->ComputedTags)
		{
			Context.Print(FString::Format("    computed {}: {}", tag.Key, GetTypeName(Registry, tag.Result)));
		}
	}
}

void PrintTypesMarkdown (const CCommandletContext& Context, const CTypeRegistry& Registry, const std::vector<const STypeInfo*>& Types)
{
	Context.Print("# Reflected types");
	Context.Print("");
	Context.Print("Written by `FRT.bat assets types --markdown` from the type registry of this build (design §6.3).");
	Context.Print("");
	Context.Print("| Type | Kind | Role | Version | Module |");
	Context.Print("|---|---|---|---|---|");
	for (const STypeInfo* info : Types)
	{
		Context.Print(FString::Format("| `{}` | {} | {} | {} | {} |", info->Name, enum_::ToString(info->Kind), enum_::ToString(info->Role),
			info->Version, info->Module));
	}
	for (const STypeInfo* info : Types)
	{
		Context.Print("");
		Context.Print(FString::Format("## `{}`", info->Name));
		Context.Print("");
		FString about = FString::Format("{}, role {}, version {}, module {}", enum_::ToString(info->Kind), enum_::ToString(info->Role),
			info->Version, info->Module);
		if (info->Base != reflect::InvalidTypeId)
		{
			about.AppendFormat("; base `{}`", GetTypeName(Registry, info->Base));
		}
		if (!info->FormerTypeNames.empty())
		{
			about.AppendFormat("; formerly {}", JoinNames(ToStrings(info->FormerTypeNames), "`"));
		}
		about += '.';
		if (const FStringView tooltip = GetTooltip(*info, nullptr); !tooltip.IsEmpty())
		{
			about.AppendFormat(" {}", MarkdownCell(tooltip));
		}
		Context.Print(about);

		bool bTable = false;
		ForEachSerializedField(*info, [&] (const reflect::SFieldInfo& Field)
		{
			if (!bTable)
			{
				Context.Print("");
				Context.Print("| Field | Type | Flags | Former names | Description |");
				Context.Print("|---|---|---|---|---|");
				bTable = true;
			}
			Context.Print(FString::Format("| `{}` | `{}` | {} | {} | {} |", Field.Name, GetTypeName(Registry, Field.Type),
				Field.Flags != reflect::EFieldFlags::None ? enum_::FormatFlags(Field.Flags, ' ') : FString(),
				JoinNames(ToStrings(Field.FormerNames), "`"), MarkdownCell(GetTooltip(*info, &Field))));
		});
		if (!info->EnumEntries.empty())
		{
			Context.Print("");
			Context.Print(FString::Format("Entries: {}.", JoinNames(GetEntryNames(*info), "`")));
		}
		if (!info->ComputedTags.empty())
		{
			std::vector<FString> tags;
			for (const reflect::SComputedTagInfo& tag : info->ComputedTags)
			{
				tags.push_back(FString::Format("`{}` (`{}`)", tag.Key, GetTypeName(Registry, tag.Result)));
			}
			Context.Print("");
			Context.Print(FString::Format("Computed tags: {}.", JoinNames(tags)));
		}
	}
}

void PrintTypesJson (const CCommandletContext& Context, const CTypeRegistry& Registry, const std::vector<const STypeInfo*>& Types)
{
	for (const STypeInfo* info : Types)
	{
		std::vector<CJsonObject> fields;
		ForEachSerializedField(*info, [&] (const reflect::SFieldInfo& Field)
		{
			const std::vector<FString> flags = enum_::GetFlagNames(Field.Flags);
			const std::vector<FString> formerNames = ToStrings(Field.FormerNames);
			fields.push_back(CJsonObject().AddString("name", Field.Name).AddString("type", GetTypeName(Registry, Field.Type))
				.AddStringArray("flags", flags).AddStringArray("formerNames", formerNames));
		});
		std::vector<CJsonObject> tags;
		for (const reflect::SComputedTagInfo& tag : info->ComputedTags)
		{
			tags.push_back(CJsonObject().AddString("key", tag.Key).AddString("type", GetTypeName(Registry, tag.Result)));
		}
		const std::vector<FString> formerNames = ToStrings(info->FormerTypeNames);
		const std::vector<FString> entries = GetEntryNames(*info);
		Context.PrintJson(CJsonObject().AddString("kind", "type").AddString("name", info->Name).AddString("typeKind", enum_::ToString(info->Kind))
			.AddString("role", enum_::ToString(info->Role)).AddUInt("version", info->Version).AddString("module", info->Module)
			.AddString("base", info->Base != reflect::InvalidTypeId ? GetTypeName(Registry, info->Base) : FStringView())
			.AddStringArray("formerNames", formerNames).AddObjectArray("fields", fields).AddStringArray("entries", entries)
			.AddObjectArray("computedTags", tags));
	}
}

// The asset types (§6.2): what `type:` also resolves (`type:frt.DataAsset`), after the reflected types.
void PrintAssetTypes (const CCommandletContext& Context, bool bMarkdown)
{
	const assets::CAssetTypeRegistry& registry = assets::CAssetTypeRegistry::Get();
	const uint32 count = registry.GetCount();
	if (bMarkdown)
	{
		Context.Print("");
		Context.Print("# Asset types");
		Context.Print("");
		Context.Print("| Asset type | Role | Primary alias | Document type |");
		Context.Print("|---|---|---|---|");
	}
	else
	{
		Context.Print(FString::Format("Asset types ({}):", count));
	}
	for (uint32 i = 0u; i < count; ++i)
	{
		const assets::SAssetTypeEntry& entry = registry.Get(static_cast<assets::EAssetTypeIndex>(i));
		if (bMarkdown)
		{
			Context.Print(FString::Format("| `{}` | {} | {} | {} |", entry.Name, enum_::ToString(entry.Role),
				entry.PrimaryAlias.IsEmpty() ? FString() : FString::Format("`{}`", entry.PrimaryAlias),
				entry.DocumentType.IsEmpty() ? FString() : FString::Format("`{}`", entry.DocumentType)));
		}
		else
		{
			FString line = FString::Format("  {}  {}", entry.Name, enum_::ToString(entry.Role));
			if (!entry.PrimaryAlias.IsEmpty())
			{
				line.AppendFormat(", alias {}", entry.PrimaryAlias);
			}
			if (!entry.DocumentType.IsEmpty())
			{
				line.AppendFormat(", documents {}", entry.DocumentType);
			}
			Context.Print(line);
		}
		Context.PrintJson(CJsonObject().AddString("kind", "assetType").AddString("name", entry.Name).AddString("role", enum_::ToString(entry.Role))
			.AddString("primaryAlias", entry.PrimaryAlias).AddString("documentType", entry.DocumentType).AddString("parent", entry.Parent)
			.AddUInt("index", i));
	}
}
}


// types [--markdown]
int32 RunTypes (CCommandletContext& Context)
{
	if (!Context.Arguments.empty())
	{
		return Context.Fail(ExitUsage, "types: takes no arguments (types [--markdown])");
	}
	const bool bMarkdown = Context.HasOption("markdown");
	if (bMarkdown && Context.bJson)
	{
		return Context.Fail(ExitUsage, "types: --markdown and --json are two outputs: give one of them");
	}
	const CTypeRegistry& registry = CTypeRegistry::Get();
	const std::vector<const STypeInfo*> types = CollectTypes(registry);
	if (!Context.bEngineOwner && !Context.ProjectRoot.empty() && GetLoadedGameModule(Context) == nullptr)
	{
		Context.PrintError(FString::Format("warning: {}: only Core's types are listed", DescribeMissingGameModule(Context)));
	}

	if (bMarkdown)
	{
		PrintTypesMarkdown(Context, registry, types);
	}
	else
	{
		PrintTypesText(Context, registry, types);
		PrintTypesJson(Context, registry, types);
	}
	PrintAssetTypes(Context, bMarkdown);

	const CGameModule* game = GetLoadedGameModule(Context);
	Context.PrintJson(CJsonObject().AddString("kind", "summary").AddString("verb", "types").AddUInt("types", types.size())
		.AddUInt("assetTypes", assets::CAssetTypeRegistry::Get().GetCount()).AddString("gameModule", game != nullptr ? game->GetName().View() : FStringView()));
	return ExitSuccess;
}


// schemas [--check]
int32 RunSchemas (CCommandletContext& Context)
{
	if (!Context.Arguments.empty())
	{
		return Context.Fail(ExitUsage, "schemas: takes no arguments (schemas [--check])");
	}
	if (Context.GetMountRoot().empty())
	{
		return RequireMount(Context, "schemas");
	}
	const bool bCheck = Context.HasOption("check");
	if (!bCheck && Context.bReadOnly)
	{
		return RefuseReadOnly(Context, "schemas");
	}

	// The engine's committed file covers Core's types; a project's local one Core's and its game module's.
	const bool bEngine = Context.bEngineOwner;
	const std::filesystem::path file = bEngine
		? Context.EngineRoot / "Schemas" / SchemaFileName.ToPath()
		: Context.ProjectRoot / "Local" / "Schemas" / SchemaFileName.ToPath();
	const CGameModule* game = bEngine ? nullptr : GetLoadedGameModule(Context);
	std::vector<FStringView> modules { CoreModule };
	if (game != nullptr)
	{
		modules.push_back(game->GetName());
	}
	std::vector<FString> moduleNames;
	for (const FStringView module : modules)
	{
		moduleNames.emplace_back(module);
	}
	const auto report = [&] (FStringView State, FStringView Line)
	{
		Context.Print(Line);
		Context.PrintJson(CJsonObject().AddString("kind", "schema").AddString("verb", "schemas").AddString("file", FString::FromPath(file))
			.AddStringArray("modules", moduleNames).AddString("state", State).AddBool("check", bCheck));
	};

	if (!bEngine && game == nullptr)
	{
		const FString why = DescribeMissingGameModule(Context);
		if (bCheck)
		{
			// As validate does without the module: what could not be checked is said, and is no failure.
			Context.PrintError(FString::Format("warning: {}: {} is not checked", why, DisplayPath(file)));
			report("skipped", FString::Format("{}: not checked ({})", DisplayPath(file), why));
			return ExitSuccess;
		}
		Context.PrintError(FString::Format("warning: {}: the schema covers Core's types only (run schemas again once it loads)", why));
	}

	FString schema;
	SDiagnostic error;
	reflect::SJsonSchemaOptions options;
	options.Modules = modules;
	if (!reflect::WriteJsonSchema(CTypeRegistry::Get(), options, schema, &error))
	{
		return Context.Fail(ExitProblems, FString::Format("schemas: the schema cannot be written: {}", error.Message));
	}

	const std::optional<FString> current = ReadWithoutCarriageReturns(file);
	const bool bUpToDate = current.has_value() && *current == schema;
	const FStringView rewrite = bEngine ? FStringView("FRT.bat assets schemas --engine") : FStringView("FRT.bat assets schemas");
	if (bCheck)
	{
		if (bUpToDate)
		{
			report("upToDate", FString::Format("{} is up to date", DisplayPath(file)));
			return ExitSuccess;
		}
		const FStringView state = current.has_value() ? FStringView("outOfDate") : FStringView("missing");
		report(state, FString::Format("{} is {}: {} writes it", DisplayPath(file), current.has_value() ? "out of date" : "missing", rewrite));
		Context.PrintError(FString::Format("schemas --check: {} is {} (run {})", DisplayPath(file),
			current.has_value() ? "out of date" : "missing", rewrite));
		return ExitProblems;
	}
	if (bUpToDate)
	{
		report("unchanged", FString::Format("{} is up to date: nothing written", DisplayPath(file)));
		return ExitSuccess;
	}
	FString writeError;
	if (!WriteGeneratedFile(Context, Context.GetMountRoot(), file, schema, bEngine, writeError))
	{
		return Context.Fail(ExitProblems, "schemas: " + writeError);
	}
	report("written", FString::Format("{} written ({} module{}: {})", DisplayPath(file), moduleNames.size(), moduleNames.size() == 1u ? "" : "s",
		JoinNames(moduleNames)));
	return ExitSuccess;
}


// schema-lock [--update]
int32 RunSchemaLock (CCommandletContext& Context)
{
	if (!Context.Arguments.empty())
	{
		return Context.Fail(ExitUsage, "schema-lock: takes no arguments (schema-lock [--update])");
	}
	if (Context.GetMountRoot().empty())
	{
		return RequireMount(Context, "schema-lock");
	}
	const bool bUpdate = Context.HasOption("update");
	if (bUpdate && Context.bReadOnly)
	{
		return RefuseReadOnly(Context, "schema-lock --update");
	}

	const bool bEngine = Context.bEngineOwner;
	const CGameModule* game = bEngine ? nullptr : GetLoadedGameModule(Context);
	const FString module = bEngine ? FString(CoreModule)
		: (Context.GameModule != nullptr ? Context.GameModule->GetName() : FString());
	// The file a diagnostic names, relative to its root, as MIG001 names Schemas/Migrations.yml.
	const FString relative = module.IsEmpty() ? FString() : reflect::GetSchemaLockPath(module);
	const std::filesystem::path file = (Context.GetMountRoot() / relative.ToPath()).make_preferred();
	const auto report = [&] (FStringView State, FStringView Line, uint32 Types, uint32 Problems)
	{
		Context.Print(Line);
		Context.PrintJson(CJsonObject().AddString("kind", "lock").AddString("verb", "schema-lock").AddString("module", module)
			.AddString("file", relative.IsEmpty() ? FString() : FString::FromPath(file)).AddString("state", State).AddUInt("types", Types)
			.AddUInt("problems", Problems).AddBool("update", bUpdate));
	};

	if (!bEngine && game == nullptr)
	{
		const FString why = DescribeMissingGameModule(Context);
		if (bUpdate)
		{
			return Context.Fail(ExitProblems, FString::Format("schema-lock --update: {}; a lock written now would hold none of its types, "
				"so nothing is written", why));
		}
		Context.PrintError(FString::Format("warning: {}: the project's schema lock is not checked (TYPE002)", why));
		report("skipped", FString::Format("{}: the schema lock is not checked", why), 0u, 0u);
		return ExitSuccess;
	}

	// A type the registry refused is missing from the live lock: writing it would drop that type's entry. The registry
	// knows every refusal of the module's types, at registration, at finalize and those refused with a type they use; the
	// counts of the module's registrar (refused at registration) and Core's errors cover a refused entry it holds no name of.
	const CTypeRegistry& registry = CTypeRegistry::Get();
	const std::vector<FString> refusedNames = FindRefusedLockTypes(registry, module);
	const uint32 refused = std::max(static_cast<uint32>(refusedNames.size()), bEngine ? registry.GetErrorCount() : game->GetRefusedTypeCount());
	if (refused != 0u)
	{
		const FString message = FString::Format("{} of {}'s types {} refused by the type registry ({}the last error: {})", refused, module,
			refused == 1u ? "was" : "were", refusedNames.empty() ? FString() : FString::Format("{}; ", JoinNames(refusedNames)),
			registry.GetLastErrorText());
		if (bUpdate)
		{
			return Context.Fail(ExitProblems, FString::Format("schema-lock --update: {}; fix them first: nothing is written", message));
		}
		Context.PrintError("warning: " + message + ": their entries in the lock are checked as gone");
	}

	const reflect::SSchemaLock live = reflect::BuildSchemaLock(registry, module);
	const uint32 typeCount = static_cast<uint32>(live.Types.size());
	const FStringView subject = Context.GetMountName();
	const std::optional<FString> current = ReadWithoutCarriageReturns(file);
	FString text;
	if (typeCount != 0u)
	{
		SDiagnostic error;
		if (!reflect::EmitSchemaLock(live, text, &error))
		{
			return Context.Fail(ExitProblems, FString::Format("schema-lock: {}'s lock cannot be written: {}", module, error.Message));
		}
	}

	// What the committed lock says against the code: TYPE002 each.
	std::vector<SDiagnostic> problems;
	bool bReadable = true;
	if (current.has_value())
	{
		reflect::SSchemaLock locked;
		SDiagnostic error;
		if (!reflect::ParseSchemaLock(*current, locked, &error))
		{
			error.Subject = FString(subject);
			problems.push_back(std::move(error));
			bReadable = false;
		}
		else
		{
			if (locked.Module != module)
			{
				SDiagnostic wrong;
				wrong.Severity = ESeverity::Error;
				wrong.Code = assets::Type002;
				wrong.Subject = FString(subject);
				wrong.Message = FString::Format("the lock is {}'s, not {}'s: run FRT.bat assets schema-lock --update{}", locked.Module, module,
					bEngine ? " --engine" : "");
				problems.push_back(std::move(wrong));
			}
			reflect::CheckSchemaLock(locked, live, subject, problems);
		}
	}
	else if (typeCount != 0u)
	{
		SDiagnostic missing;
		missing.Severity = ESeverity::Error;
		missing.Code = assets::Type002;
		missing.Subject = FString(subject);
		missing.Message = FString::Format("{} registers {} reflected type{} and has no schema lock: FRT.bat assets schema-lock --update{} writes it",
			module, typeCount, typeCount == 1u ? "" : "s", bEngine ? " --engine" : "");
		problems.push_back(std::move(missing));
	}
	// What the code breaks by itself (a former name that is a live type's name, or two types' former name): the check
	// against a lock reports it too, but no lock fixes it, so --update writes nothing while there is one.
	std::vector<SDiagnostic> selfProblems = CheckLiveLock(live, subject);
	if (!current.has_value() && !bUpdate)
	{
		problems.insert(problems.end(), selfProblems.begin(), selfProblems.end());
	}
	for (SDiagnostic& problem : problems)
	{
		problem.File = relative;
	}

	if (bUpdate)
	{
		if (!selfProblems.empty())
		{
			for (SDiagnostic& problem : selfProblems)
			{
				problem.File = relative;
				PrintProblem(Context, problem);
			}
			return Context.Fail(ExitProblems, FString::Format("schema-lock --update: {} problem{} (TYPE002) of the code itself, which no lock "
				"can fix: fix the code first (meta::FormerTypeNames, meta::FormerNames); nothing is written", selfProblems.size(),
				selfProblems.size() == 1u ? "" : "s"));
		}
		// The person accepts what the old lock held and the code no longer has (or a lock that did not parse): each said, then
		// written over. A lock that was not there is no news.
		if (current.has_value())
		{
			for (const SDiagnostic& problem : problems)
			{
				Context.PrintError(FString::Format("note: written over: {}{}", problem.FieldPath.IsEmpty() ? FString()
					: FString::Format("{}: ", problem.FieldPath), problem.Message));
			}
		}
		if (typeCount == 0u)
		{
			if (!current.has_value() && !Exists(file))
			{
				report("none", FString::Format("{} registers no named reflected type: it has no schema lock", module), 0u, 0u);
				return ExitSuccess;
			}
			// A module with no named type has no lock file (§6.6): the old one goes, through the provider.
			const FString setting = assets::SAssetEditorSettings::FromConfig(Context.GetConfig()).VcsProvider;
			const std::unique_ptr<assets::IVcsProvider> provider = assets::MakeVcsProvider(setting, FString::FromPath(Context.GetMountRoot()));
			const FString files[] = { FString::FromPath(file) };
			if (provider == nullptr)
			{
				return Context.Fail(ExitProblems, FString::Format("schema-lock --update: no VCS provider to remove {}", DisplayPath(file)));
			}
			if (const assets::SVcsResult result = provider->Delete(files); result.Error != assets::EVcsError::None)
			{
				return Context.Fail(ExitProblems, FString::Format("schema-lock --update: VCS002 the VCS refused to remove {}: {}", DisplayPath(file),
					result.Message));
			}
			report("removed", FString::Format("{} registers no named reflected type: {} removed", module, DisplayPath(file)), 0u, 0u);
			return ExitSuccess;
		}
		if (current.has_value() && *current == text)
		{
			report("unchanged", FString::Format("{} is up to date ({} type{}): nothing written", DisplayPath(file), typeCount, typeCount == 1u ? "" : "s"),
				typeCount, 0u);
			return ExitSuccess;
		}
		FString writeError;
		if (!WriteGeneratedFile(Context, Context.GetMountRoot(), file, text, true, writeError))
		{
			return Context.Fail(ExitProblems, "schema-lock --update: " + writeError);
		}
		report("written", FString::Format("{} written ({} type{} of {})", DisplayPath(file), typeCount, typeCount == 1u ? "" : "s", module),
			typeCount, 0u);
		return ExitSuccess;
	}

	for (const SDiagnostic& problem : problems)
	{
		PrintProblem(Context, problem);
	}
	if (!problems.empty())
	{
		report(bReadable ? "broken" : "unreadable", FString::Format("{}: {} problem{} (TYPE002): the code no longer matches the lock", DisplayPath(file),
			problems.size(), problems.size() == 1u ? "" : "s"), typeCount, static_cast<uint32>(problems.size()));
		return ExitProblems;
	}
	if (typeCount == 0u)
	{
		// A lock left from types no file names any more (no TYPE002 above): no failure, but it should go.
		report(current.has_value() ? FStringView("stale") : FStringView("none"), current.has_value()
			? FString::Format("{} registers no named reflected type: {} is left over (schema-lock --update{} removes it)", module,
				DisplayPath(file), bEngine ? " --engine" : "")
			: FString::Format("{} registers no named reflected type: it has no schema lock", module), 0u, 0u);
		return ExitSuccess;
	}
	// The lock holds. Types, fields and entries added since are no violation; --update records them.
	const bool bCurrent = current.has_value() && *current == text;
	report(bCurrent ? "upToDate" : "holds", bCurrent ? FString::Format("{} holds ({} type{})", DisplayPath(file), typeCount, typeCount == 1u ? "" : "s")
		: FString::Format("{} holds ({} type{}); it does not list what was added since: schema-lock --update{} records it", DisplayPath(file),
			typeCount, typeCount == 1u ? "" : "s", bEngine ? " --engine" : ""), typeCount, 0u);
	return ExitSuccess;
}
}
