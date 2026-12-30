#include "Commandlet.h"

#include <cstdio>
#include <iterator>

#include "Assets/AssetId.h"
#include "Assets/OwnerLock.h"
#include "Platform/Process.h"


namespace frt::assettool
{
namespace
{
// More than anyone pastes into code at once; a typo of 1000000 does not flood the console.
constexpr uint32 MaxNewGuids = 10'000u;

int32 RunHelp (CCommandletContext& Context);
int32 RunNewGuid (CCommandletContext& Context);
int32 RunLock (CCommandletContext& Context);

constexpr FStringLiteral DdcOptions[] = { "max-gb", "ddc" };
constexpr FStringLiteral QueryOptions[] = { "rows", "columns", "limit", "cooked", "cooked-registry" };
constexpr FStringLiteral ReferencersOptions[] = { "transitive" };
constexpr FStringLiteral DumpOptions[] = { "text", "mount", "target", "cooked" };
constexpr FStringLiteral ValidateOptions[] = { "staged", "quick", "fix" };
constexpr FStringLiteral kFixOptions[] = { "retry", "abandon" };
constexpr FStringLiteral MigrateOptions[] = { "all", "dry-run", "material-uses" };
// No --references (M7 decision 17): `migrate material-refs` converts legacy references, so it is an unknown option.
constexpr FStringLiteral ResaveOptions[] = { "metas", "redirected", "type", "drop-unknown" };
constexpr FStringLiteral TypesOptions[] = { "markdown" };
constexpr FStringLiteral SchemasOptions[] = { "check" };
constexpr FStringLiteral SchemaLockOptions[] = { "update" };
constexpr FStringLiteral BuildOptions[] = { "target", "determinism-check", "retry" };
constexpr FStringLiteral CookOptions[] = { "target", "loose", "development-content", "keep-going", "verify" };
constexpr FStringLiteral SizeOptions[] = { "target", "top", "ddc" };

// ---------------- Moving, copying and deleting assets ----------------

constexpr FStringLiteral kMoveOptions[] = { "together", "dry-run" };
constexpr FStringLiteral kDuplicateOptions[] = { "to", "together", "dry-run" };
constexpr FStringLiteral kDeleteOptions[] = { "dry-run" };

// ---------------- Changing references ----------------

constexpr FStringLiteral kReplaceOptions[] = { "skip-unwritable", "dry-run" };
constexpr FStringLiteral kReferenceOptions[] = { "dry-run" };

// ---------------- References in the source code ----------------

constexpr FStringLiteral kScanCodeOptions[] = { "fix", "dry-run" };

// ---------------- Rows and CSV files ----------------


/**
 * Every verb, in the order help lists them. A new verb is a function and a line here (§13.1: no
 * registration framework); a verb with a file of its own declares its Run function in Commandlet.h.
 */
constexpr SCommandlet Commandlets[] = {
	{ "help", &RunHelp, "help [verb]: lists the verbs, or says what one does", false },
	{
		"newguid", &RunNewGuid,
		"newguid [n]: n fresh GUIDs (default 1) for builder versions and built-in assets, each as meta "
		"text and as a C++ initializer",
		false
	},
	{
		"lock", &RunLock,
		"lock: takes the writer lock of the project (with --engine, of /Engine) and holds it until Enter or "
		"the end of input, so no other process that writes the mount can run meanwhile",
		true, {}, false, false, {}, {}, true
	},
	// The DDC is shared by every process on the machine and safe without locks (§7.4): no writer lock.
	{
		"ddc", &RunDdc,
		"ddc stats|gc [--max-gb=<n>]|verify [--ddc=<dir>]: the derived-data cache (default: FRT_DDC_DIR, "
		"[DerivedDataCache] Path, the user's own): stats counts its files and bytes; gc trims its content to n GiB "
		"([DerivedDataCache] MaxGB, default 20), least recently used first, keeping what the mount's BuildState names - "
		"with --ci a dry run that deletes nothing; verify re-checks every file and deletes the corrupt ones",
		false, DdcOptions
	},
	// The asset registry (M3, read-only; RegistryCommandlets.cpp). Only scan writes, and only under the mount's
	// writer lock (not with --ci), never a meta; the others read the snapshots and the disk and write nothing.
	{
		"scan", &RunScan,
		"scan: scans the project's mounts (with --engine, /Engine) into the asset registry and writes its snapshot "
		"(Local/Assets/AssetRegistry.snapshot; with --engine <engine>/Local/Registry/Engine.snapshot) - with --ci nothing, and never a meta; "
		"prints what it found and did",
		true
	},
	{
		"status", &RunStatus,
		"status: the registry's problems by code and source, each mount's VCS provider and files waiting for a meta, "
		"unclaimed files by folder and extension, the scan state and the derived-data cache's size",
		false
	},
	{
		"query", &RunQuery,
		"query \"<text>\" [--columns=a,b] [--limit=<n>] [--rows] [--cooked[=<target>]|--cooked-registry=<file>]: the registry records a query matches, in the search "
		"syntax (type:Texture Width>=1024 dir:/Project/Textures label:Hero -label:Debug ref:X is:broken-ref order:Width desc ...); --rows "
		"matches data-table rows instead (rows type:AmmoRow, table:Ammo), its default columns $Name, $Path and the rows' fields; --cooked "
		"answers as a package of the target would at run time, over what ships alone (COOK004: a key or a scope no package has), "
		"--cooked-registry as the package with that AssetRegistry.bin; a term "
		"may start with one dash, and every argument after -- is text",
		false, QueryOptions, true
	},
	{
		"refs", &RunRefs,
		"refs <asset>: the edges an asset declares (a mount path, #label for a sub-asset, or a unique name), with flags "
		"and field paths",
		false
	},
	{
		"referencers", &RunReferencers,
		"referencers <asset> [--transitive]: the edges that reach an asset, or with --transitive every record "
		"that reaches it",
		false, ReferencersOptions
	},
	{
		"explain", &RunExplain,
		"explain <file>: a file's effective importer, class, settings, cook rule, chunk and labels, each with the rule "
		"file and line or the meta that set it, its meta, aliases and former paths (a mount path, or a path on disk)",
		false
	},
	{
		"list-rules", &RunListRules,
		"list-rules: every rule file of the mounts with its entries (--json: the lines of Local/Assets/Rules.cache)",
		false
	},
	{
		"dump", &RunDump,
		"dump registry [--text|--json] [--mount=<name>,...]: the registry's deterministic dump, of every mount or of the "
		"ones named (the golden files); dump asset <asset> [--target=<T>]: an asset's built chunks, its cooked header and, for a data asset, "
		"its payload as a document, for a texture its format, size, colour space, mean colour and mip table (each mip's chunks, offset and "
		"bands), for a mesh its counts, layouts, bounds, section table and streams (each chunk's raw size and BLAKE3-160), for a model "
		"its imports in order (the mesh, then the materials); dump chunk <file>: a loose cook's chunk file, each chunk checked against "
		"the cooked registry beside it; dump cooked-registry <file>: a cooked registry's deterministic dump; dump bundles <asset>: a primary "
		"asset's bundles, their members and what a request for each loads; dump types [--cooked[=<target>]]: the types of the records with "
		"their keys, or what ships of them",
		false, DumpOptions
	},
	// The meta verbs (M4; MetaCommandlets.cpp), each with a lifecycle of its own over the run's mounts (/Project and its plugins,
	// or /Engine with --engine). They take the writer lock unless read-only; only validate runs as a read-only guest. In a
	// root behind the engine's migrations (MIG001, while the gate is on) migrate alone writes: every other run that writes,
	// validate --fix included (its WriteOption), exits with 1 (AssetTool.cpp).
	{
		"validate", &RunValidate,
		"validate [paths] [--staged] [--quick] [--fix] [--ci]: the rules of design §13.4 over the mounts (the registry's "
		"problems - documents' TYPE, DATA, ROW and REF codes included -, the lifecycle's META and VCS codes, non-canonical metas, metas of "
		"excluded files, CRLF in FRT text, VCS003, MIG001, META010, the project's schema lock, TYPE002); without the game module one TYPE001 info "
		"says what it could not check; "
		"--staged only what the VCS has staged, --quick hashes nothing for the lifecycle and reads no text source but the paths asked for "
		"(the scan still hashes new and changed files), --fix applies the safe repairs first (as fix); exit 1 on an error, "
		"with --ci also on a warning; an unfinished operation that waits for a person is an error (fix --retry, fix --abandon)",
		true, ValidateOptions, false, true, {}, "fix", false, true
	},
	{
		"fix", &RunFix,
		"fix [paths]: validate --fix: creates missing metas, restores verified copies, fixes a meta's case, re-GUIDs "
		"duplicates (with Safety.AutoResolveDuplicates; a .frt copy's references to the other copies follow), pins the row a REF002 names "
		"and appends the id ledger (Safety.IdLedger), then prints what remains; never relinks, aliases or rewrites a meta by hand; "
		"fix --retry: goes on with an operation that was interrupted, with the files that are there now, and does nothing else; "
		"fix --abandon: ends it where it stands and leaves every file as it is",
		true, kFixOptions, false, false, {}, {}, false, true
	},
	{
		"new-meta", &RunNewMeta,
		"new-meta <file...>: a meta now for each file named, with the derived GUID (not gated by "
		"Safety.AutoRepairMetas); a file that has a meta is an error, and then nothing is written",
		true, {}, false, false, {}, {}, false, true
	},
	{
		"migrate", &RunMigrate,
		"migrate <step>|--all [--dry-run]: content migrations (design §14.8), "
		"the steps metas, material-refs, documents, texture-colorspaces and model-materials, each recorded in Schemas/Migrations.yml once "
		"complete (documents by its parts: documents.material and documents.input); a step this engine cannot run yet names the milestone that "
		"brings it; "
		"metas: a meta for every included file without one, with reproducible GUIDs; --all runs every pending step in order; "
		"--material-uses=<file>[,<file>...] names the material-use recordings the material steps compare over and texture-colorspaces takes "
		"default-string uses from; --dry-run writes nothing, "
		"takes no lock and previews no step after one that would write",
		true, MigrateOptions, false, false, "dry-run", {}, true
	},
	{
		"resave", &RunResave,
		"resave --metas: rewrites every meta that is not canonical (META005); resave --type=<T>|--redirected "
		"[--drop-unknown=Type.Field]: rewrites the .frt documents of a reflected type, or those is:redirected lists, through their upgraders "
		"and former names, canonically, dropping the unknown keys named; each as its own commit, never a newer build's document (TYPE005); "
		"legacy material references are migrate material-refs'",
		true, ResaveOptions, false, false
	},
	// The reflected types' verbs (M5; TypeCommandlets.cpp). They read the type registry the host filled (Core's types, the
	// game module's when it loaded) and write no mount's files, so they take no writer lock; a read-only run writes nothing.
	{
		"types", &RunTypes,
		"types [--markdown]: every reflected type (Core's, and the game module's when it loads) with its kind, role, "
		"version, module, fields, enum entries and computed tags, then the asset types; --markdown writes them as a Markdown reference",
		false, TypesOptions
	},
	{
		"schemas", &RunSchemas,
		"schemas [--check]: writes the JSON Schema of .frt documents (with --engine Core's types into the committed "
		"Schemas/frt.schema.json, through the VCS; for a project Core's and the game module's into Local/Schemas/frt.schema.json); "
		"--check writes nothing and exits 1 when the file is missing or out of date",
		false, SchemasOptions
	},
	{
		"schema-lock", &RunSchemaLock,
		"schema-lock [--update]: checks the module's schema lock (with --engine Schemas/Core.types.lock.yml, "
		"for a project Schemas/<Module>.types.lock.yml) against the code and exits 1 on TYPE002; --update writes it from the code, "
		"through the VCS",
		false, SchemaLockOptions
	},
	// The build service (M6; BuildCommandlets.cpp). It appends the mount's BuildState.log, which only the writer lock's holder
	// does: read-only and guest runs build into the shared DDC and keep their BuildState in memory.
	{
		"build", &RunBuild,
		"build [--target=<T>] [--determinism-check] [--retry] [query]: builds the outputs of the assets a query "
		"matches (every record without one) into the derived-data cache, for this build's target or the one named (Win64-D3D12, "
		"Win64-Headless), and prints built, hit and failed counts; --retry clears crashed and failed steps first; "
		"--determinism-check builds each step twice without the DDC and compares the bytes (BUILD002), writing nothing",
		true, BuildOptions, true
	},
	// Cook v0 (M6, materials from M7, textures from M8, models and meshes from M9a, input maps and actions from M10;
	// CookCommandlets.cpp). It builds through the same service as build, so it takes the writer lock to append BuildState; a
	// read-only or guest run keeps it in memory. Its output, Local/Cooked/<Target>/, is the cook's own.
	{
		"cook", &RunCook,
		"cook [--target=<T>] [--loose] [--development-content] [--keep-going] [--verify]: cooks the mounts' data assets, "
		"tables, input maps and actions, materials, textures (with their variant: sub-assets; none for a target without a renderer), "
		"models (with their mesh:#flat and material: sub-assets; a target without a renderer cooks meshes without their RT stream) and raw files for each target (a "
		"target, or a platform: Win64 is every target of it; default this build's own) into Local/Cooked/<Target>/ (loose: Content/Chunks, "
		"Content/AssetRegistry.bin, Metadata/CookReport.json and CookedSources.txt), moved into place only when the whole cook succeeds; "
		"prints built, hit, translated and Assimp import counts and how many assets are left out; CookedSources.txt, the files a package "
		"does not copy, lists a cooked model's companions (its .bin buffers) and an input file of version 1 (migrate documents) too; "
		"--development-content cooks DevelopmentOnly assets, --keep-going lists every failure (COOK001, COOK002, errors, failed build "
		"steps as BUILD001) instead of the first, --verify cooks twice from empty DDCs, compares the bytes and checks every chunk of the "
		"first against its DDC value's raw hash",
		true, CookOptions
	},
	{
		"why", &RunWhy,
		"why <asset>: the build steps BuildState records for an asset (status, key, inputs, diagnostics) and, per target, "
		"its first instigator chain in the last cook, or why that cook left it out",
		false
	},
	{
		"size", &RunSize,
		"size [--target=<T>] [--top=N]: each cook's size from its CookReport.json: totals per asset type and per chunk, "
		"then the N largest assets (default 20); size --ddc: per asset type, the DDC values the mount's BuildState points at, each once by "
		"its raw hash (count, stored and raw bytes; a model's Translate step's intermediate under Intermediate)",
		false, SizeOptions
	},
	// The verbs below make an asset command (AssetCommands.h) and hand it to the runner, as the editor's menus do
	// (AssetCommandRunner.h); with --dry-run they print its plan and write nothing.

	// ---------------- Moving, copying and deleting assets (AssetCommandlets.cpp) ----------------
	{
		"move", &RunMove,
		"move <asset|folder>... <to> [--together] [--dry-run]: moves or renames files and folders (a mount path, a path on disk or "
		"an asset's GUID) with their metas, companions and rule files: into <to> where that is a folder or ends in '/', else to it "
		"as the new path; whoever names them by GUID goes on finding them; --together takes along what names one of them by "
		"its path, as a glTF does its images, and what they so name",
		true, kMoveOptions, false, false, {}, {}, false, true
	},
	{
		"duplicate", &RunDuplicate,
		"duplicate <asset|folder>... [--to=<path>] [--together] [--dry-run]: copies with GUIDs of their own, beside each "
		"original under the next free name or to <path>, read as move's <to>; what a copied folder's files say of one another "
		"they say of the copies; --together copies what they use by its path too, to another folder",
		true, kDuplicateOptions, false, false, {}, {}, false, true
	},
	{
		"delete", &RunDelete,
		"delete <asset|folder>... [--dry-run]: moves files and folders to the system's trash, through the version control system, "
		"with their metas, and names whoever refers to them, which keeps nothing from being deleted",
		true, kDeleteOptions, false, false, {}, {}, false, true
	},

	// ---------------- Changing references (ReferenceCommandlets.cpp) ----------------
	{
		"replace", &RunReplace,
		"replace <asset> <with> [--skip-unwritable] [--dry-run]: every reference to the first asset (a mount path, #label for a "
		"sub-asset or a row, or a GUID, also one that nothing has any more) becomes one to the second; refused, naming them, "
		"where a referrer cannot be rewritten (a CSV cell, a glTF, code), unless --skip-unwritable leaves those as they are",
		true, kReplaceOptions, false, false, {}, {}, false, true
	},
	{
		"consolidate", &RunConsolidate,
		"consolidate <asset> <into> [--dry-run]: the first asset goes to the trash, and the second takes over its GUID, path and "
		"name, so whatever referred to the first finds the second and no other file is written; refused for assets of two types, "
		"and where somebody refers to a part of the first that the second does not have",
		true, kReferenceOptions, false, false, {}, {}, false, true
	},
	{
		"fix-hints", &RunFixHints,
		"fix-hints [paths] [--dry-run]: writes today's path beside each GUID, in the files and folders named (default: all of "
		"the run's mounts) and in whatever refers to them",
		true, kReferenceOptions, false, false, {}, {}, false, true
	},
	{
		"fix-references", &RunFixReferences,
		"fix-references [paths] [--dry-run]: as fix-hints, and whoever refers to an asset by a former GUID, or to a row by a "
		"former key, refers to it by today's (REF006)",
		true, kReferenceOptions, false, false, {}, {}, false, true
	},
	{
		"prune-aliases", &RunPruneAliases,
		"prune-aliases [assets] [--dry-run]: takes the GUIDs that an asset took over out of its meta (default: every asset of the "
		"run's mounts), but none that a file or the source code still says; with Safety.IdLedger on, the id ledger gets them first",
		true, kReferenceOptions, false, false
	},

	// ---------------- References in the source code (CodeCommandlets.cpp) ----------------
	{
		"scan-code", &RunScanCode,
		"scan-code [--fix] [--dry-run]: every use of FRT_ASSET in the project's Source/ (with --engine, in Core/Source/) with "
		"what it names: REF008 for one that names nothing, REF010 for one that has a path alone, REF006 for a former GUID or "
		"path; --fix writes the right GUID and path into the last two, and no other byte of the file (undo it in your code "
		"editor), with --dry-run only says so; exit 1 on REF008, on a use that --fix could not write, on a file that could not "
		"be read, with --ci on any warning (the severities are the rule files', as for validate)",
		false, kScanCodeOptions
	},

	// ---------------- Rows and CSV files (TableCommandlets.cpp) ----------------
};

// What help says beyond the verbs: the options every verb takes (FindUnknownOption knows the same
// ones), and the exit codes. FRT.bat assets and AssetTool itself take every spelling of them.
constexpr FStringLiteral HelpHeader =
	"Usage: FRT.bat assets <verb> [arguments] [options], or AssetTool <verb> ... / AssetTool -Run=<verb> ...";
constexpr FStringLiteral HelpOptions[] = {
	"  --project=<file>    the project to act on, its .frtproject file or directory (default: the working directory's; "
	"-Project=<file> too)",
	"  --engine            act on /Engine as its owner, with no project",
	"  --help              with a verb: what it does, as help <verb>",
	"  --json              one JSON object per line on stdout instead of text",
	"  --ci                read-only: writes nothing the mount's owner writes, never takes the writer lock",
	"  -Assets:ReadOnly=1  read-only, as with --ci",
	"  -Section:Key=Value  a config override, as for every host",
	"  --                  ends the options: every argument after it is the verb's, whatever it starts with "
	"(refs -- -Odd, query -- -json)",
	"Exit codes: 0 success, 1 problems found, 2 usage error, 3 internal error or crash, 4 the mount is owned by "
	"another process",
};

void PrintUsage (const CCommandletContext& Context, const SCommandlet& Commandlet)
{
	Context.Print(FString::Format("  {}", Commandlet.Usage));
	Context.PrintJson(CJsonObject()
		.AddString("verb", Commandlet.Name)
		.AddString("usage", Commandlet.Usage)
		.AddBool("writes", Commandlet.bWritesProject));
}

// help [verb]
int32 RunHelp (CCommandletContext& Context)
{
	if (Context.Arguments.size() > 1u)
	{
		return Context.Fail(ExitUsage, "help: takes at most one argument, a verb (help [verb])");
	}
	if (!Context.Arguments.empty())
	{
		const SCommandlet* commandlet = FindCommandlet(Context.Arguments[0]);
		if (commandlet == nullptr)
		{
			return Context.Fail(
				ExitUsage,
				FString::Format("help: no verb '{}' (FRT.bat assets help lists them)", Context.Arguments[0]));
		}
		PrintUsage(Context, *commandlet);
		return ExitSuccess;
	}

	Context.Print(HelpHeader);
	Context.Print("Verbs:");
	for (const SCommandlet& commandlet : GetCommandlets())
	{
		PrintUsage(Context, commandlet);
	}
	Context.Print("Options:");
	for (const FStringLiteral line : HelpOptions)
	{
		Context.Print(line);
	}
	return ExitSuccess;
}

// SGuid's bytes as the aggregate initializer C++ code declares a constant with:
// "SGuid { { 0x9f, 0xc0, ... } }", in byte order, so it equals the meta text's GUID.
FString FormatGuidInitializer (const assets::SGuid& Guid)
{
	FString text("SGuid { { ");
	for (uint32 i = 0u; i < assets::SGuid::Size; ++i)
	{
		text.AppendFormat("{}0x{:02x}", i == 0u ? "" : ", ", Guid.Bytes[i]);
	}
	text.Append(" } }");
	return text;
}

// newguid [n]: version 4 GUIDs from the OS generator (SGuid::NewRandom, never all-digit text, so no
// YAML reader types one as a number), for the version GUIDs of builders (§7.3) and the metas of
// built-in assets. Nothing is written anywhere.
int32 RunNewGuid (CCommandletContext& Context)
{
	if (Context.Arguments.size() > 1u)
	{
		return Context.Fail(ExitUsage, "newguid: takes at most one argument, the number of GUIDs (newguid [n])");
	}
	uint32 count = 1u;
	if (!Context.Arguments.empty())
	{
		const std::optional<uint32> parsed = Context.Arguments[0].View().ToUInt32();
		if (!parsed.has_value() || *parsed == 0u || *parsed > MaxNewGuids)
		{
			return Context.Fail(
				ExitUsage,
				FString::Format("newguid: '{}' is not a number from 1 to {}", Context.Arguments[0], MaxNewGuids));
		}
		count = *parsed;
	}

	for (uint32 i = 0u; i < count; ++i)
	{
		const assets::SGuid guid = assets::SGuid::NewRandom();
		const FString text = guid.ToString();
		const FString initializer = FormatGuidInitializer(guid);
		Context.Print(FString::Format("{}  {}", text, initializer));
		Context.PrintJson(CJsonObject().AddString("guid", text).AddString("cpp", initializer));
	}
	return ExitSuccess;
}

// lock: the host took the writer lock before running it (bWritesProject); this holds it until the
// standard input ends - Enter in a console, the end of a pipe or a closed one - or the process is
// killed, which lets go of it as well (platform::TryLockFileExclusive). For editing a mount by hand
// while no tool may write it, and for testing tools against an owned project.
int32 RunLock (CCommandletContext& Context)
{
	if (!Context.Arguments.empty())
	{
		return Context.Fail(ExitUsage, "lock: takes no arguments");
	}
	if (Context.bReadOnly)
	{
		return Context.Fail(ExitUsage, "lock: a read-only run (--ci, -Assets:ReadOnly=1) takes no lock");
	}

	const FStringView mount = Context.GetMountName();
	const std::filesystem::path lockFile = assets::GetOwnerLockPath(Context.GetMountRoot());
	Context.Print(FString::Format(
		"{} is locked by this process (pid {}) until Enter or the end of input: {}", mount,
		platform::GetCurrentProcessId(), FString::FromPath(lockFile)));
	Context.PrintJson(CJsonObject()
		.AddString("locked", mount)
		.AddString("lockFile", FString::FromPath(lockFile))
		.AddUInt("pid", platform::GetCurrentProcessId()));

	for (int c = std::fgetc(stdin); c != EOF && c != '\n'; c = std::fgetc(stdin))
	{}
	Context.Print(FString::Format("{} is unlocked", mount));
	Context.PrintJson(CJsonObject().AddString("unlocked", mount));
	return ExitSuccess;
}
}


std::span<const SCommandlet> GetCommandlets ()
{
	return std::span<const SCommandlet>(Commandlets, std::size(Commandlets));
}

const SCommandlet* FindCommandlet (FStringView Name)
{
	for (const SCommandlet& commandlet : Commandlets)
	{
		if (Name.Equals<ESearchCase::IgnoreCaseAscii>(commandlet.Name))
		{
			return &commandlet;
		}
	}
	return nullptr;
}
}
