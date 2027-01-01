#include "Assets/Meta/Validation.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Discovery/BuiltinExcludes.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/DocumentWriters.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Meta/Lifecycle.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/MigrateTextures.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/Meta/ValidationImpl.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Pipeline/Importers/LegacyInputReader.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/TextAssetIO.h"
#include "Assets/Validation/DataValidator.h"
#include "Assets/Validation/InputActionKinds.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Containers/StringMap.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/DataTreeYaml.h"
#include "Text/Uri.h"


namespace frt::assets
{
namespace
{
// The hashed FRT text formats a source can be (§13.3), besides metas (the lifecycle's) and rule files (read apart).
constexpr FStringLiteral HashedTextExtensions[] = { ".yml", ".frt", ".csv", ".ini", ".frtinputmap", ".frtinputaction" };

// MIG002 (M7 decision 20): a root whose Schemas/Migrations.yml records this part has no legacy material left.
constexpr FStringLiteral DocumentsMaterialStep = "documents.material";
constexpr FStringLiteral LegacyMaterialExtension = ".frtmat.yml";
// MIG002's input pattern: a root whose Schemas/Migrations.yml records this part has no version 1 input file left.
constexpr FStringLiteral DocumentsInputStep = "documents.input";
// The legacy header's `version:` over a canonical body, which `migrate material-refs` leaves and `migrate documents` takes
// (decision 16); `documents` refuses every other version.
constexpr int32 LegacyMaterialHeaderVersion = 4;
// MIG002's colour-space pattern (M8 decision 28): a root whose Schemas/Migrations.yml records this step has every material
// document's texture fields claiming an asset built in their slots' spaces.
constexpr FStringLiteral TextureColorSpacesStep = "texture-colorspaces";
constexpr FStringLiteral ModelMaterialsStep = "model-materials";

[[nodiscard]] bool IsHashedText (FStringView MountPath) noexcept
{
	const FStringView leaf = GetMountPathLeaf(MountPath);
	return std::any_of(std::begin(HashedTextExtensions), std::end(HashedTextExtensions), [&] (FStringLiteral Extension)
	{
		return leaf.Len() > Extension.Len() && leaf.EndsWith<ESearchCase::IgnoreCase>(Extension);
	});
}

[[nodiscard]] bool HasCrLf (FStringView Bytes) noexcept
{
	return Bytes.Find("\r\n") != FStringView::NotFound;
}

// A file's bytes from one unchanged version of it; nullopt when it cannot be read or changed meanwhile (the next run sees it).
[[nodiscard]] std::optional<FString> ReadStable (const std::filesystem::path& Path)
{
	FString bytes;
	const platform::EStableRead read = platform::ReadFileChunksStable(Path, [&bytes] (std::span<const uint8> Chunk)
	{
		bytes += FStringView(reinterpret_cast<const char*>(Chunk.data()), static_cast<uint32>(Chunk.size()));
	});
	return read == platform::EStableRead::Stable ? std::optional<FString>(std::move(bytes)) : std::nullopt;
}

// The meta at MountPath as its file says; nullopt when it cannot be read or is broken.
[[nodiscard]] std::optional<SAssetMeta> ReadMetaAt (const CMountTable& Mounts, FStringView MountPath)
{
	const std::optional<std::filesystem::path> path = Mounts.FromMountPath(MountPath);
	const std::optional<FString> bytes = path.has_value() ? ReadStable(*path) : std::nullopt;
	if (!bytes.has_value())
	{
		return std::nullopt;
	}
	SMetaParseResult parsed;
	ParseMeta(*bytes, parsed);
	return parsed.State == EMetaParseState::Ok ? std::optional(std::move(parsed.Meta)) : std::nullopt;
}

// What the message of a missing companion says before the file's path and behind it.
constexpr FStringLiteral kNeeds = "it needs ";
constexpr FStringLiteral kWhichIsGone = ", which is not there";

// What a sentence of DescribeUnreadDocuments has behind its number.
constexpr FStringLiteral kUnreadDocument = " document cannot be read, so what ";
constexpr FStringLiteral kUnreadDocuments = " documents cannot be read, so what ";
constexpr size_t kMaxUnreadNamed = 3u;   // before "and 5 more"

// A meta's source, any other path itself: a meta and its asset are one subject for the paths a run is limited to.
[[nodiscard]] FStringView GetAssetOf (FStringView Path) noexcept
{
	return GetMetaSource(Path).value_or(Path);
}


class CValidation : private ValidationRun_T
{
public:
	using ValidationRun_T::ValidationRun_T;

	void Run (std::vector<SDiagnostic>& Out)
	{
		std::vector<SDiagnostic> found;
		FStringSet unchecked;   // documents waiting for the missing game module's types (their TYPE001 left out)
		View.ForEachProblem([&] (FStringView Subject, EProblemSource Source, const SDiagnostic& Diagnostic)
		{
			const FStringView subject = Diagnostic.Subject.IsEmpty() ? Subject : Diagnostic.Subject.View();
			// A mount's own rule file is named by the mount root, which no staged content path is at or below.
			const bool bStagedRules =
				Source == EProblemSource::Rules && IsInMountScope(subject) && IsStagedRuleMount(subject);
			if (!IsInScope(subject) && !bStagedRules)
			{
				return;
			}
			// What the lifecycle found when it made a meta is old once somebody added that, and the status table knows it.
			if (Source == EProblemSource::Lifecycle && Diagnostic.Code == Vcs003 && Options.PairProblems != nullptr)
			{
				return;
			}
			if (Source == EProblemSource::Analyze && Diagnostic.Code == Type001 && !Options.MissingGameModule.IsEmpty()
				&& IsWaitingForTypes(subject))
			{
				unchecked.insert(FString(subject));
				return;
			}
			found.push_back(Diagnostic);
			found.back().Subject = FString(subject);
			if (Source == EProblemSource::Lifecycle && Diagnostic.Code == Meta002)
			{
				if (const std::optional<MovedOrphan_D> orphan = FindMovedOrphan(View, Mounts, subject);
					orphan.has_value())
				{
					found.back().Message =
						DescribeMovedOrphan(GetAssetOf(subject), orphan->Path, orphan->bSameSettings);
				}
			}
		});
		if (!Options.MissingGameModule.IsEmpty())
		{
			Own.push_back(MakeMissingGameModuleInfo(
				GetScopeRoot(), Options.MissingGameModule, static_cast<uint32>(unchecked.size())));
		}

		std::vector<SPair> pairs;
		View.ForEachFile([&] (uint32 Row)
		{
			SFileData file;
			if (!View.GetFile(Row, file) || !IsInScope(file.MountPath))
			{
				return;
			}
			if (file.Class == EFileClass::Meta)
			{
				CheckMeta(file);
			}
			else
			{
				if (IsHashedText(file.MountPath) && (!Options.bQuick || Options.Paths.has_value()))
				{
					CheckText(file.MountPath, file.MountPath);
				}
				CheckLegacyMaterial(file);
				CheckLegacyInput(file);
				CheckPrimaryDirectory(file);
				if (!Options.bQuick || Options.Paths.has_value())
				{
					CheckTextureSpaces(file);
					CheckModelMaterial(file);
				}
				if (GetsMeta(file.Class)
					&& (file.MetaState == EMetaState::Paired || file.MetaState == EMetaState::Broken))
				{
					AddPair(file, pairs);
				}
			}
		});
		CheckRuleFiles();
		CheckTracking(pairs);
		const std::vector<const SMount*> roots = GetRoots();
		CheckCompanions();
		CheckMigrations(roots);
		CheckIdLedgers(roots);
		CheckFormerNames();
		CheckNames();
		CheckCode();
		CheckDataValidators();
		CheckInputActionKinds();
		ApplyValidation();

		// The registry's first: a V-only rule's finding of what the lifecycle already reported (VCS001 of a meta, VCS003 of a
		// meta it created) is the same problem.
		found.insert(found.end(), std::make_move_iterator(Own.begin()), std::make_move_iterator(Own.end()));
		FStringSet seen;
		for (SDiagnostic& problem : found)
		{
			FString key = FString::Format("{:08x}\x1F{}\x1F{}", problem.Code, problem.Subject, problem.FieldPath);
			// No code, or DATA010: what tells two problems apart is their message (two validators, or one reporting two things
			// about one field, report on one subject). So it is with the files that one asset misses, which no field names.
			if (problem.Code == 0u || problem.Code == Data010
				|| (problem.Code == kRef001 && problem.FieldPath.IsEmpty()))
			{
				key += '\x1F';
				key += problem.Message;
			}
			if (seen.insert(std::move(key)).second)
			{
				Out.push_back(std::move(problem));
			}
		}
		std::stable_sort(Out.begin(), Out.end(), [] (const SDiagnostic& A, const SDiagnostic& B)
		{
			if (A.Subject != B.Subject)
			{
				return LessPortableThenBytes(A.Subject, B.Subject);
			}
			if (A.Code != B.Code)
			{
				return A.Code < B.Code;
			}
			return A.FieldPath.View() < B.FieldPath.View();
		});
	}

private:
	// MIG002's `_mat<N>` pattern, per model (GetModelMaterials): the documents its meta's SubAssets.Remap names, and the label
	// of each Assimp material index (GltfLabels' order and labels; empty for an undeclared one), the appended default last.
	// Both empty when the meta has no Remap block: such a model's `_mat<N>` documents are standalone by evidence.
	struct SModelMaterials
	{
		std::set<SGuid> RemappedDocuments;
		std::vector<FString> Labels;
	};


	std::vector<std::pair<std::filesystem::path, std::vector<FString>>> RootLedgers;   // MIG002: each owner root's recorded steps
	std::map<SGuid, std::optional<ETextureColorSpace>> TextureSpaces;                  // MIG002: a texture's main space, once
	TStringMap<SModelMaterials> ModelMaterials;                                        // MIG002: each model's Remap and labels, once

	// RootMountPath is one of Options.StagedRuleMounts (ASCII and Unicode case folded, as mount names are).
	[[nodiscard]] bool IsStagedRuleMount (FStringView RootMountPath) const
	{
		const FString folded = FString(RootMountPath).FoldCase();
		return std::any_of(
			Options.StagedRuleMounts.begin(), Options.StagedRuleMounts.end(),
			[&] (const FString& Staged) { return FString(Staged).FoldCase() == folded; });
	}

	// A document (or CSV table) whose type is not registered, so it waits for a module (the importers flag it Schemaless |
	// StaleTags); a wrong role is Schemaless only, and an error whatever is loaded.
	[[nodiscard]] bool IsWaitingForTypes (FStringView Subject) const
	{
		const std::optional<uint32> row = View.FindFile(Subject);
		SFileData file;
		SAssetData data;
		if (!row.has_value() || !View.GetFile(*row, file) || !file.Record.IsValid()
			|| !View.GetRecord(file.Record, data))
		{
			return false;
		}
		const ERecordFlags waiting = ERecordFlags::Schemaless | ERecordFlags::StaleTags;
		return (data.Flags & waiting) == waiting;
	}

	// The root mount path the run's own summary problems name: its first mount in scope ("/Project").
	[[nodiscard]] FString GetScopeRoot () const
	{
		for (const SMount& mount : Mounts.GetMounts())
		{
			if (mount.Id < InScopeMount.size() && InScopeMount[mount.Id] != 0u)
			{
				return mount.GetRootMountPath();
			}
		}
		return FString("/Project");
	}

	// ---- Metas ----

	void CheckMeta (const SFileData& Meta)
	{
		const std::optional<FStringView> source = GetMetaSource(Meta.MountPath);
		if (!source.has_value())
		{
			return;
		}
		std::optional<SFileData> sourceFile;
		if (const std::optional<uint32> row = View.FindSourceOfMeta(Meta.MountPath); row.has_value())
		{
			SFileData data;
			if (View.GetFile(*row, data) && data.Class != EFileClass::Meta)
			{
				sourceFile = data;
			}
		}
		if (sourceFile.has_value() && !GetsMeta(sourceFile->Class))
		{
			Add(ESeverity::Warning, Meta007, Meta.MountPath,
				FString::Format(
					"'{}' is the meta of a {} file, which takes no meta: delete the meta, "
					"or claim the file in a rule",
					ToDisplayText(Meta.MountPath), enum_::ToString(sourceFile->Class)));
		}
		else if (!sourceFile.has_value())
		{
			const std::optional<std::filesystem::path> path = Mounts.FromMountPath(*source);
			const std::optional<platform::SFileStat> stat = path.has_value() ? platform::Stat(*path) : std::nullopt;
			if (stat.has_value() && !stat->bDirectory && IsExcluded(*source))
			{
				Add(ESeverity::Warning, Meta007, Meta.MountPath,
					FString::Format(
						"'{}' is the meta of a file the rules exclude: delete the meta, "
						"or include the file",
						ToDisplayText(Meta.MountPath)));
			}
			return;   // an orphan otherwise: META002 is the lifecycle's
		}

		const std::optional<std::filesystem::path> path = Mounts.FromMountPath(Meta.MountPath);
		const std::optional<FString> bytes = path.has_value() ? ReadStable(*path) : std::nullopt;
		if (!bytes.has_value())
		{
			return;
		}
		SMetaParseResult parsed;
		ParseMeta(*bytes, parsed);
		if (parsed.State != EMetaParseState::Ok)
		{
			return;   // META004, the lifecycle's
		}
		if (!parsed.bCanonical)
		{
			Add(ESeverity::Warning, Meta005, Meta.MountPath,
				FString::Format("'{}' is not canonical: `resave --metas` rewrites it", ToDisplayText(Meta.MountPath)));
		}
		for (const SDiagnostic& diagnostic : parsed.Diagnostics)
		{
			if (diagnostic.Code == 0u)
			{
				SDiagnostic& problem =
					Add(ESeverity::Warning, 0u, Meta.MountPath, diagnostic.Message, diagnostic.FieldPath);
				problem.Line = diagnostic.Line;
				problem.Column = diagnostic.Column;
			}
		}
		if (sourceFile.has_value())
		{
			CheckSettings(Meta.MountPath, *sourceFile, parsed.Meta);
			CheckRenamedRows(Meta.MountPath, *sourceFile, parsed.Meta);
		}
	}

	// A table's SubAssets.Renamed names rows as "row:<key>" (§3.6): written without the prefix, the old label's id is not the
	// old row's (MakeSubId("GoldPile") is no MakeSubId("row:GoldPile")), so the row would keep the wrong id silently.
	void CheckRenamedRows (FStringView MetaPath, const SFileData& Source, const SAssetMeta& Meta)
	{
		SAssetData data;
		const reflect::HDataNode renamed =
			Meta.SubAssets.IsEmpty() ? reflect::HDataNode() : Meta.SubAssets.GetRoot().FindChild("Renamed");
		if (!renamed.IsMap() || !Source.Record.IsValid() || !View.GetRecord(Source.Record, data)
			|| data.AssetType != EAssetTypeIndex::DataTable)
		{
			return;
		}
		const auto bare = [] (FStringView Label) { return Label.StartsWith("row:") ? Label.RightChop(4u) : Label; };
		for (const reflect::SDataChild& entry : renamed.GetChildren())
		{
			const std::optional<FStringView> old = entry.Value.AsText();
			if (entry.Key.StartsWith("row:") && old.has_value() && old->StartsWith("row:"))
			{
				continue;
			}
			const FStringView oldText = old.value_or(FStringView());
			SDiagnostic& problem = Add(
				ESeverity::Warning, 0u, MetaPath,
				FString::Format(
					"SubAssets.Renamed: a table's rows are named "
					"\"row:<key>\": write \"row:{}\": \"row:{}\", or the row keeps the id of the label '{}', not of the row",
					bare(entry.Key), bare(oldText), oldText),
				FString::Format("SubAssets.Renamed.{}", entry.Key));
			problem.Line = entry.KeyLine;
			problem.Column = entry.KeyColumn;
		}
	}

	// What ResolveFile leaves out of a meta: settings the effective importer has no field for or that are no value of
	// theirs, and a pin this build does not know.
	void CheckSettings (FStringView MetaPath, const SFileData& Source, const SAssetMeta& Meta)
	{
		if (!Meta.Importer.IsEmpty() && FindImporter(Meta.Importer) == nullptr)
		{
			Add(ESeverity::Warning, 0u, MetaPath,
				FString::Format("Importer: {} is no importer this build knows: the rules decide", Meta.Importer),
				"Importer");
		}
		const SImporterDesc* importer =
			Source.Record.IsValid() ? FindImporter(View.GetImporterName(Source.Record)) : nullptr;
		if (importer == nullptr)
		{
			return;
		}
		const auto check = [&] (reflect::HDataNode Map, FStringView Prefix)
		{
			if (!Map.IsMap())
			{
				return;
			}
			for (const reflect::SDataChild& child : Map.GetChildren())
			{
				const FString fieldPath = FString::Format("{}.{}", Prefix, child.Key);
				const int32 field =
					importer->GetSettings() != nullptr ? FindSettingsField(*importer->GetSettings(), child.Key) : -1;
				if (field < 0)
				{
					SDiagnostic& problem = Add(ESeverity::Warning, 0u, MetaPath,
						FString::Format(
							"{} is no setting of the importer {}: it is ignored", fieldPath, importer->Name),
						fieldPath);
					problem.Line = child.KeyLine;
					continue;
				}
				const SSettingsField& definition = importer->GetSettings()->Fields[static_cast<uint32>(field)];
				if (!NormalizeMetaSettingValue(child.Value, definition).has_value())
				{
					SDiagnostic& problem = Add(ESeverity::Warning, 0u, MetaPath,
						FString::Format(
							"{}: '{}' is no value of {}'s {}: the rules' value "
							"stands",
							fieldPath, child.Value.GetText(), importer->Name, definition.Name),
						fieldPath);
					problem.Line = child.KeyLine;
				}
			}
		};
		if (!Meta.Settings.IsEmpty())
		{
			check(Meta.Settings.GetRoot(), "Settings");
		}
		if (!Meta.Targets.IsEmpty() && Meta.Targets.GetRoot().IsMap())
		{
			for (const reflect::SDataChild& target : Meta.Targets.GetRoot().GetChildren())
			{
				check(target.Value, FString::Format("Targets.{}", target.Key));
			}
		}
	}

	// ---- Text: CRLF in what the lifecycle does not read ----

	void CheckText (FStringView Subject, FStringView MountPath)
	{
		const std::optional<std::filesystem::path> path = Mounts.FromMountPath(MountPath);
		const std::optional<FString> bytes = path.has_value() ? ReadStable(*path) : std::nullopt;
		if (bytes.has_value() && HasCrLf(*bytes))
		{
			Add(ESeverity::Error, Vcs001, Subject,
				FString::Format(
					"'{}' has CRLF line endings: its content hash would differ between checkouts. "
					"Give it LF (FRT.bat setup normalises a Git checkout)",
					ToDisplayText(MountPath)));
		}
	}

	void CheckRuleFiles ()
	{
		View.ForEachRuleFile([&] (uint32 Row)
		{
			SRuleFileData rule;
			if (!View.GetRuleFile(Row, rule))
			{
				return;
			}
			const SMount* mount = Mounts.Find(rule.Mount);
			if (mount == nullptr || rule.Mount >= InScopeMount.size() || InScopeMount[rule.Mount] == 0u)
			{
				return;
			}
			if (rule.Folder == InvalidRow)
			{
				// The mount's Config/Assets.yml lies outside its content: named by the mount root, read when not limited to paths
				// or when it is staged itself.
				if (Options.Paths.has_value() && !IsStagedRuleMount(mount->GetRootMountPath()))
				{
					return;
				}
				const std::optional<FString> bytes = ReadStable(mount->RulesFile);
				if (bytes.has_value() && HasCrLf(*bytes))
				{
					SDiagnostic& problem = Add(ESeverity::Error, Vcs001, mount->GetRootMountPath(),
						FString::Format(
							"'{}' has CRLF line endings: "
							"rule files are hashed. Give it LF (FRT.bat setup normalises a Git checkout)",
							ToDisplayText(FString::FromPath(mount->RulesFile))));
					problem.File = platform::GetRelativePath(mount->RulesFile, mount->OwnerRoot)
						.value_or(FString::FromPath(mount->RulesFile));
				}
				return;
			}
			const FString subject = MakeChildMountPath(rule.FolderMountPath, RuleFileName);
			if (IsInPaths(subject))
			{
				CheckText(subject, subject);
			}
		});
	}

	// ---- The rules of a folder ----

	TStringMap<std::shared_ptr<const SScanScope>> FolderScopes;

	[[nodiscard]] const SScanScope* FindScope (FStringView Folder)
	{
		if (Options.Rules == nullptr)
		{
			return nullptr;
		}
		const FString folder(Folder);
		auto found = FolderScopes.find(folder);
		if (found == FolderScopes.end())
		{
			std::vector<SDiagnostic> ignored;
			found = FolderScopes.emplace(folder, Options.Rules->OpenFolderScope(folder, ignored)).first;
		}
		return found->second.get();
	}

	// Whether no scan records the file. One that is not recorded yet has come since the last one.
	[[nodiscard]] bool IsExcluded (FStringView File)
	{
		const SScanScope* const scope = FindScope(GetMountPathParent(File));
		return IsRuleFileName(GetMountPathLeaf(File))
			|| (scope != nullptr && !Options.Rules->Classify(*scope, File).has_value());
	}

	// ---- RULE003: primary directories ----

	// A primary asset outside every directory that PrimaryAssetTypes gives its type.
	void CheckPrimaryDirectory (const SFileData& File)
	{
		SAssetData asset;
		if (!File.Record.IsValid() || !View.GetRecord(File.Record, asset)
			|| GetPrimaryAlias(asset.AssetType, asset.Type).IsEmpty())
		{
			return;
		}
		const SScanScope* const scope = FindScope(GetMountPathParent(File.MountPath));
		const std::optional<SPrimaryDirectories> missed = scope != nullptr
			? Options.Rules->FindMissedPrimaryDirectories(*scope, File.MountPath, asset.Type)
			: std::nullopt;
		if (missed)
		{
			Add(ESeverity::Warning, Rule003, File.MountPath,
				FString::Format(
					"a {} is expected in {} (PrimaryAssetTypes, {}): move the file there, or "
					"add its folder to Directories",
					GetTypeName(asset.Type), missed->Directories, missed->Source));
		}
	}

	// ---- REF001: what an asset needs beside its own file ----

	// In a run limited to paths also where the missing file is one of them: whoever deletes it names it, not the model.
	void CheckCompanions ()
	{
		if (!Options.bScanComplete)
		{
			return;
		}
		std::vector<SDiagnostic> missing;
		FindMissingCompanions(View, Mounts, missing);
		for (SDiagnostic& problem : missing)
		{
			if (IsInMountScope(problem.Subject)
				&& (IsInPaths(problem.Subject) || IsInPaths(GetMissingCompanion(problem))))
			{
				Add(problem.Severity, problem.Code, problem.Subject, std::move(problem.Message), problem.FieldPath);
			}
		}
	}

	// ---- MIG001: each repository root of the scope ----

	// The first mount of each owner root in scope, /Project before its plugins; limited to the roots the paths ask about
	// (MIG001's and META010's rule).
	[[nodiscard]] std::vector<const SMount*> GetRoots () const
	{
		std::vector<const SMount*> roots;   // the first mount of each owner root, /Project before its plugins
		for (const SMount& mount : Mounts.GetMounts())
		{
			if (InScopeMount[mount.Id] == 0u)
			{
				continue;
			}
			const bool bKnown = std::any_of(
				roots.begin(), roots.end(), [&] (const SMount* Root) { return Root->OwnerRoot == mount.OwnerRoot; });
			if (!bKnown)
			{
				roots.push_back(&mount);
			}
		}
		if (Options.Paths.has_value())
		{
			// Limited (--staged, or paths named): a root is behind for a run that asks for something of its own mounts. A commit
			// of code alone stages no content, so the hook's check 6 lets it through; content into a root behind is refused, and
			// so is a commit that stages the root's Schemas/Migrations.yml itself (a deletion, a file that does not parse).
			const auto isOfRoot = [&] (const SMount* Root, const FString& Path)
			{
				const SMount* mount = MountOf(Path);
				return mount != nullptr && mount->OwnerRoot == Root->OwnerRoot && IsInMountScope(Path);
			};
			std::erase_if(roots, [&] (const SMount* Root)
			{
				const auto ofRoot = [&] (const FString& Path) { return isOfRoot(Root, Path); };
				return std::none_of(Options.Paths->begin(), Options.Paths->end(), ofRoot)
					&& std::none_of(Options.StagedMigrationRoots.begin(), Options.StagedMigrationRoots.end(), ofRoot);
			});
		}
		return roots;
	}

	void CheckMigrations (std::span<const SMount* const> Roots)
	{
		for (const SMount* mount : Roots)
		{
			// The hosts' gate reads the same (Migrations.h), so `validate` and a refused run say one thing.
			std::optional<SDiagnostic> gap =
				FindMigrationGap(mount->OwnerRoot, mount->GetRootMountPath(), mount->Kind == EMountKind::Engine);
			if (!gap.has_value())
			{
				continue;
			}
			SDiagnostic& problem = Add(gap->Severity, gap->Code, gap->Subject, std::move(gap->Message));
			problem.File = std::move(gap->File);
			problem.Line = gap->Line;
			problem.Column = gap->Column;
		}
	}

	// ---- MIG002: a legacy material left in a root that migrated its documents (M7 decision 20) ----

	// Whether Mount's repository root records Step (MIG002's patterns: documents.material, documents.input,
	// texture-colorspaces, model-materials); each root's file is read once per run, and one that cannot be read records
	// nothing (its MIG001 says why).
	[[nodiscard]] bool RecordsStep (const SMount& Mount, FStringView Step)
	{
		auto known = std::find_if(
			RootLedgers.begin(), RootLedgers.end(), [&] (const auto& Root) { return Root.first == Mount.OwnerRoot; });
		if (known == RootLedgers.end())
		{
			SMigrationsFile ledger;
			if (!ReadMigrations(Mount.OwnerRoot, ledger))
			{
				ledger.Applied.clear();
			}
			RootLedgers.emplace_back(Mount.OwnerRoot, std::move(ledger.Applied));
			known = RootLedgers.end() - 1;
		}
		return std::any_of(
			known->second.begin(), known->second.end(),
			[&] (const FString& Name) { return Name.View().Equals<ESearchCase::IgnoreCaseAscii>(Step); });
	}

	[[nodiscard]] bool HasMigratedMaterials (const SMount& Mount) { return RecordsStep(Mount, DocumentsMaterialStep); }

	// A .frtmat.yml asset (Material.Legacy's) in such a root. The message names the steps that make it a .frt: `migrate
	// documents` alone for one at the legacy header's version 4 (what `migrate material-refs` leaves), and `migrate
	// material-refs` first for any other version, which documents refuses. A file whose bytes cannot be read now, or whose
	// version has no legacy reader (outside 1-3), gets the two steps too: material-refs refuses it and names why.
	void CheckLegacyMaterial (const SFileData& File)
	{
		const FStringView leaf = GetMountPathLeaf(File.MountPath);
		if (File.Class != EFileClass::Asset || leaf.Len() <= LegacyMaterialExtension.Len()
			|| !leaf.EndsWith<ESearchCase::IgnoreCase>(LegacyMaterialExtension))
		{
			return;
		}
		const SMount* mount = MountOf(File.MountPath);
		if (mount == nullptr || !HasMigratedMaterials(*mount))
		{
			return;
		}
		// Decoded as Material.Legacy decodes it (a byte order mark would otherwise be part of the first key).
		const std::optional<std::filesystem::path> path = Mounts.FromMountPath(File.MountPath);
		std::optional<FString> decoded = path.has_value() ? ReadStable(*path) : std::nullopt;
		decoded = decoded.has_value() ? platform::DecodeTextFile(std::move(*decoded)) : std::nullopt;
		const bool bHeader =
			decoded.has_value() && text::GetTextAssetVersionFromText(*decoded) == LegacyMaterialHeaderVersion;
		const FStringView engine = mount->Kind == EMountKind::Engine ? FStringView(" --engine") : FStringView();
		Add(ESeverity::Warning, Mig002, File.MountPath,
			bHeader
				? FString::Format(
					"'{}' is a legacy material document, and {} records {}: run FRT.bat assets migrate documents{} to make it "
					"a .frt (it refuses one with a .frt beside it)",
					ToDisplayText(File.MountPath), MigrationsFile, DocumentsMaterialStep, engine)
				: FString::Format(
					"'{}' is a legacy material document, and {} records {}: run FRT.bat assets migrate material-refs{}, then "
					"FRT.bat assets migrate documents{}, to make it a .frt (documents refuses one with a .frt beside it)",
					ToDisplayText(File.MountPath), MigrationsFile, DocumentsMaterialStep, engine, engine));
	}

	// ---- The input files: MIG002's pattern for version 1 ones, and the documents' kind overrides ----

	// A .frtinputmap or .frtinputaction asset (Input.Legacy's) in a root that migrated its input files. Beside the document it
	// became - a branch made before the migration brings the old file back - the part would refuse it, so the message says to
	// delete it: nothing reads it, and an old map has its document's primary name besides (NAME001, an error of both).
	void CheckLegacyInput (const SFileData& File)
	{
		const bool bMap = importers::IsLegacyInputMapPath(File.MountPath);
		if (File.Class != EFileClass::Asset || (!bMap && !importers::IsLegacyInputActionPath(File.MountPath)))
		{
			return;
		}
		const SMount* mount = MountOf(File.MountPath);
		if (mount == nullptr || !RecordsStep(*mount, DocumentsInputStep))
		{
			return;
		}
		const FStringView extension = bMap ? importers::LegacyInputMapExtension : importers::LegacyInputActionExtension;
		const FString document = FString::Format("{}.frt", File.MountPath.LeftChop(extension.Len()));
		SAssetData beside;
		// A former path may resolve to a document elsewhere, so verify that its file is the one beside this one.
		if (const std::optional<SRecordId> record = View.FindByPath(document);
			record.has_value() && View.GetRecord(*record, beside)
			&& beside.MountPath.View().Equals<ESearchCase::IgnoreCase>(document)
			&& beside.AssetType == (bMap ? EAssetTypeIndex::InputActionMap : EAssetTypeIndex::InputAction))
		{
			Add(ESeverity::Warning, Mig002, File.MountPath,
				FString::Format(
					"'{}' is a legacy input file, and {} records {}: {} beside it took its "
					"place, so nothing reads it: carry over what a branch changed in it, if anything, and delete it with its .meta",
					ToDisplayText(File.MountPath), MigrationsFile, DocumentsInputStep,
					ToDisplayText(beside.MountPath)));
			return;
		}
		Add(ESeverity::Warning, Mig002, File.MountPath,
			FString::Format(
				"'{}' is a legacy input file, and {} records {}: run FRT.bat assets migrate "
				"documents{} to make it a .frt (it refuses one with a .frt beside it)",
				ToDisplayText(File.MountPath), MigrationsFile, DocumentsInputStep,
				mount->Kind == EMountKind::Engine ? FStringView(" --engine") : FStringView()));
	}

	/**
	 * Input.ActionKinds (Validation/InputActionKinds.h) over every input map document of the scope. Its results are about a
	 * map and an action of it, so a run limited to paths takes them as the cross-asset validators' (IsCrossAssetInScope): a
	 * commit of the action alone sees the override it made superfluous. Reads the documents: not with bQuick, except for a
	 * run limited to paths.
	 */
	void CheckInputActionKinds ()
	{
		if ((Options.bQuick && !Options.Paths.has_value()) || (Options.Paths.has_value() && Options.Paths->empty()))
		{
			return;
		}
		View.ForEachRecord([&] (SRecordId Record)
		{
			SAssetData map;
			if (!View.GetRecord(Record, map) || map.AssetType != EAssetTypeIndex::InputActionMap
				|| !IsDocumentPath(map.MountPath) || !IsCrossAssetInScope(map.MountPath))
			{
				return;
			}
			const std::optional<std::filesystem::path> path = Mounts.FromMountPath(map.MountPath);
			std::optional<FString> text = path.has_value() ? ReadStable(*path) : std::nullopt;
			text = text.has_value() ? platform::DecodeTextFile(std::move(*text)) : std::nullopt;
			reflect::CDataTree tree;
			if (!text.has_value() || !reflect::ParseYaml(*text, tree))
			{
				return;   // the importer's problem
			}
			ValidateInputActionKinds(View, Record, tree, [&] (const SDiagnostic& Result)
			{
				SDiagnostic& problem =
					Add(Result.Severity, Result.Code, Result.Subject, Result.Message, Result.FieldPath);
				problem.File = GetSourceFileOf(Result.Subject);
				problem.Line = Result.Line;
				problem.Column = Result.Column;
			});
		});
	}

	// ---- MIG002's colour-space pattern (M8 decision 28) ----

	/**
	 * The space the main asset of the texture Texture (a record copied out) is built in: its effective ColorSpace, the rules
	 * plus its meta, as the migration resolves it (ResolveTextureSpaces). nullopt without the rules engine, or when the
	 * rules give the file no texture settings. Once per texture and run.
	 */
	[[nodiscard]] std::optional<ETextureColorSpace> GetMainSpace (const SAssetData& Texture)
	{
		if (const auto known = TextureSpaces.find(Texture.Id.Guid); known != TextureSpaces.end())
		{
			return known->second;
		}
		std::optional<ETextureColorSpace> space;
		if (Options.Rules != nullptr)
		{
			SMetaParseResult meta;
			const std::optional<std::filesystem::path> metaPath = Mounts.FromMountPath(GetMetaPath(Texture.MountPath));
			if (const std::optional<FString> bytes = metaPath.has_value() ? ReadStable(*metaPath) : std::nullopt;
				bytes.has_value())
			{
				ParseMeta(*bytes, meta);
			}
			const SAssetMeta* facts = meta.State == EMetaParseState::Ok ? &meta.Meta : nullptr;
			if (const std::optional<STextureSpaces> spaces =
				ResolveTextureSpaces(*Options.Rules, Texture.MountPath, Texture.Type, facts))
			{
				space = spaces->Main;
			}
		}
		TextureSpaces.emplace(Texture.Id.Guid, space);
		return space;
	}

	/**
	 * A material document in a root whose ledger records texture-colorspaces: each texture field (a slot of the GPU scene's,
	 * MaterialTextureSlots) whose reference names a texture built in another space than the slot's - the main asset's
	 * effective ColorSpace, or the variant's space for `sub: "variant:<Space>"` - is MIG002 on the document, FieldPath the
	 * field, the fix-it the step that settles it; for a texture of another repository root, which this root's step does not
	 * migrate, the variant to list in its meta and claim, or a texture of this root. A null field, a reference that does not
	 * read (the importer's DATA009), one to no texture or to another sub-asset than a variant decide nothing here. Reads the
	 * document: not with bQuick, except for the paths asked for (VCS001's rule for text sources).
	 */
	void CheckTextureSpaces (const SFileData& File)
	{
		SAssetData material;
		if (File.Class != EFileClass::Asset || !File.Record.IsValid() || !View.GetRecord(File.Record, material)
			|| (material.AssetType != EAssetTypeIndex::Material && !View.IsOfType(File.Record, "frt.Material")))
		{
			return;
		}
		const SMount* mount = MountOf(File.MountPath);
		if (mount == nullptr || !RecordsStep(*mount, TextureColorSpacesStep))
		{
			return;
		}
		const std::optional<std::filesystem::path> path = Mounts.FromMountPath(File.MountPath);
		std::optional<FString> text = path.has_value() ? ReadStable(*path) : std::nullopt;
		text = text.has_value() ? platform::DecodeTextFile(std::move(*text)) : std::nullopt;
		reflect::CDataTree tree;
		if (!text.has_value() || !reflect::ParseYaml(*text, tree))
		{
			return;   // the importer's problem
		}
		const FStringView engine = mount->Kind == EMountKind::Engine ? FStringView(" --engine") : FStringView();
		for (const SMaterialTextureSlot& slot : MaterialTextureSlots)
		{
			const reflect::HDataNode field = tree.GetRoot().Find(slot.Path);
			SArchiveRef reference;
			if (!field.IsValid() || field.IsNull() || !reflect::ReadAssetRefNode(field, reference) || reference.IsNull()
				|| reference.IsRow())
			{
				continue;
			}
			const std::optional<SRecordId> record = View.Find(SAssetId { reference.Id.Guid, 0u });
			SAssetData texture;
			if (!record.has_value() || !View.GetRecord(View.GetOwner(*record), texture)
				|| texture.AssetType != EAssetTypeIndex::Texture)
			{
				continue;
			}
			const std::optional<ETextureColorSpace> built =
				reference.Id.SubId == 0u ? GetMainSpace(texture) : FindTextureVariantOfSubId(reference.Id.SubId);
			if (!built.has_value() || *built == slot.Space)
			{
				continue;
			}
			const FString used = FString::Format(
				"'{}': {}, a {} slot, uses '{}'{}, which is built as {}", ToDisplayText(File.MountPath), slot.Path,
				GetTextureColorSpaceName(slot.Space), ToDisplayText(texture.MountPath),
				reference.Id.SubId == 0u ? FString() : FString::Format(" ({})", TextureVariantLabel(*built)),
				GetTextureColorSpaceName(*built));
			// A texture of another repository root takes its space from that root's own uses (each root migrates with its own
			// documents and recordings), so this root's step cannot settle it: the fix-it is a person's.
			const SMount* textureMount = MountOf(texture.MountPath);
			const bool bForeign = textureMount != nullptr && textureMount->OwnerRoot != mount->OwnerRoot;
			SDiagnostic& problem = Add(
				ESeverity::Warning, Mig002, File.MountPath,
				bForeign
					? FString::Format(
						"{}, and that texture is of another repository root ({}), whose migrate {} counts that root's uses alone: list {} in "
						"its meta's Settings.Variants and claim it here with sub: \"{}\", or use a texture of this root",
						used, textureMount->GetRootMountPath(), TextureColorSpacesStep,
						GetTextureColorSpaceName(slot.Space), TextureVariantLabel(slot.Space))
					: FString::Format(
						"{}, and {} records {}: run FRT.bat assets migrate {}{} to give it the space its uses need",
						used, MigrationsFile, TextureColorSpacesStep, TextureColorSpacesStep, engine),
				slot.Path);
			problem.Line = field.GetLine();
			problem.Column = field.GetColumn();
		}
	}

	// Cache each model's override GUIDs and material labels, including empty results for unreadable models.
	[[nodiscard]] const SModelMaterials& GetModelMaterials (const SAssetData& Model)
	{
		auto [known, bInserted] = ModelMaterials.try_emplace(Model.MountPath);
		SModelMaterials& materials = known->second;
		if (!bInserted)
		{
			return materials;
		}

		const std::optional<std::filesystem::path> metaPath = Mounts.FromMountPath(GetMetaPath(Model.MountPath));
		const std::optional<FString> metaText = metaPath.has_value() ? ReadStable(*metaPath) : std::nullopt;
		SMetaParseResult parsed;
		if (metaText.has_value())
		{
			ParseMeta(*metaText, parsed);
		}
		const reflect::HDataNode subAssets = parsed.Meta.SubAssets.GetRoot();
		const reflect::HDataNode remap = subAssets.IsMap() ? subAssets.FindChild("Remap") : reflect::HDataNode();
		if (parsed.State != EMetaParseState::Ok || !remap.IsMap())
		{
			return materials;
		}
		for (const reflect::SDataChild& entry : remap.GetChildren())
		{
			SArchiveRef reference;
			if (reflect::ReadAssetRefNode(entry.Value, reference))
			{
				materials.RemappedDocuments.insert(reference.Id.Guid);
			}
		}

		const std::optional<std::filesystem::path> path = Mounts.FromMountPath(Model.MountPath);
		if (!path.has_value())
		{
			return materials;
		}
		const bool bGlb = Model.MountPath.View().EndsWith<ESearchCase::IgnoreCaseAscii>(".glb");
		const std::optional<std::vector<uint8>> chunk = bGlb ? ReadGlbJsonChunk(*path) : std::nullopt;
		const std::optional<FString> text = bGlb ? std::nullopt : ReadStable(*path);
		const std::span<const uint8> json = bGlb
			? (chunk.has_value() ? std::span<const uint8>(*chunk) : std::span<const uint8>())
			: (text.has_value() ? text->View().AsBytes() : std::span<const uint8>());
		const TGltfDataPtr data = json.empty() ? TGltfDataPtr() : ParseGltfJson(json);
		if (data != nullptr)
		{
			const std::vector<uint32> order = GltfAssimpMaterialOrder(*data);
			// Resolve declarations once, then arrange them in the old runtime's material order.
			std::vector<SGltfMaterialLabel> labels = GltfMaterialLabels(*data);
			materials.Labels.reserve(order.size() + 1u);
			for (const uint32 index : order)
			{
				materials.Labels.push_back(labels[index].bDeclared ? std::move(labels[index].Label) : FString());
			}
			materials.Labels.push_back(GltfMaterialLabelOfAssimpIndex(*data, order, static_cast<uint32>(order.size())));
		}
		return materials;
	}

	// The old runtime's spelling can indicate a missed override when the migrated model has a Remap block.
	void CheckModelMaterial (const SFileData& File)
	{
		if (!IsDocumentPath(File.MountPath))
		{
			return;
		}
		const FStringView leaf = GetMountPathLeaf(File.MountPath);
		const FStringView name = leaf.Left(leaf.Len() - 4u);
		const uint32 marker = name.FindLast("_mat");
		if (marker == 0u || marker == FStringView::NotFound)
		{
			return;
		}
		const FStringView digits = name.RightChop(marker + 4u);
		if (digits.IsEmpty() || (digits.Len() > 1u && digits[0] == '0'))
		{
			return;
		}
		uint32 index = 0u;
		const auto [end, error] = std::from_chars(digits.GetData(), digits.GetData() + digits.Len(), index);
		if (error != std::errc() || end != digits.GetData() + digits.Len())
		{
			return;
		}
		SAssetData material;
		if (File.Class != EFileClass::Asset || !File.Record.IsValid() || !View.GetRecord(File.Record, material)
			|| (material.AssetType != EAssetTypeIndex::Material && !View.IsOfType(File.Record, "frt.Material")))
		{
			return;
		}
		const SMount* mount = MountOf(File.MountPath);
		if (mount == nullptr || !RecordsStep(*mount, ModelMaterialsStep))
		{
			return;
		}

		const FString stem = FString::Format("{}/{}", GetMountPathParent(File.MountPath), name.Left(marker));
		constexpr std::array<FStringView, 2u> extensions = { ".gltf", ".glb" };
		std::array<SAssetData, extensions.size()> models;
		uint32 siblingCount = 0u;
		for (const FStringView extension : extensions)
		{
			const FString path = FString::Format("{}{}", stem, extension);
			const std::optional<SRecordId> record = View.FindByPath(path);
			if (!record.has_value())
			{
				continue;
			}
			const SRecordId owner = View.GetOwner(*record);
			SAssetData model;
			// A former path may resolve to a model elsewhere, so verify that its source is beside the document.
			if (!View.GetImporterName(owner).Equals<ESearchCase::IgnoreCaseAscii>("Model.Gltf")
				|| !View.GetRecord(owner, model) || !model.MountPath.View().Equals<ESearchCase::IgnoreCase>(path))
			{
				continue;
			}
			models[siblingCount++] = std::move(model);
		}

		const std::span<const SAssetData> siblings(models.data(), siblingCount);
		const SAssetData* reportModel = nullptr;
		FStringView label;
		for (const SAssetData& model : siblings)
		{
			const SModelMaterials& materials = GetModelMaterials(model);
			if (materials.RemappedDocuments.contains(material.Id.Guid))
			{
				return;
			}
			if (reportModel == nullptr && index < materials.Labels.size() && !materials.Labels[index].IsEmpty())
			{
				reportModel = &model;
				label = materials.Labels[index].View();
			}
		}
		if (reportModel == nullptr)
		{
			return;
		}

		const std::optional<std::filesystem::path> path = Mounts.FromMountPath(File.MountPath);
		std::optional<FString> text = path.has_value() ? ReadStable(*path) : std::nullopt;
		text = text.has_value() ? platform::DecodeTextFile(std::move(*text)) : std::nullopt;
		reflect::CDataTree tree;
		if (!text.has_value() || !reflect::ParseYaml(*text, tree))
		{
			return;   // The document importer reports malformed text.
		}
		SArchiveRef base;
		const reflect::HDataNode field = tree.GetRoot().FindChild("base");
		if (field.IsValid() && reflect::ReadAssetRefNode(field, base) && base.Id.SubId != 0u
			&& std::ranges::any_of(siblings, [&] (const SAssetData& Model) { return Model.Id.Guid == base.Id.Guid; }))
		{
			return;
		}

		const FStringView engine = mount->Kind == EMountKind::Engine ? FStringView(" --engine") : FStringView();
		Add(ESeverity::Warning, Mig002, File.MountPath,
			FString::Format(
				"'{}' is named as material {} of '{}' ({}), and neither the model's "
				"SubAssets.Remap nor the document's base: links them, while {} records {}: run FRT.bat assets migrate {} --material-uses=<file>{} "
				"to make it that material's override, or rename it if it is standalone",
				ToDisplayText(File.MountPath), index, ToDisplayText(reportModel->MountPath), label, MigrationsFile,
				ModelMaterialsStep, ModelMaterialsStep, engine));
	}

	// ---- META010: each root's id ledger, where Safety.IdLedger is on (decision 16) ----

	void CheckIdLedgers (std::span<const SMount* const> Roots)
	{
		if (Options.Rules == nullptr)
		{
			return;
		}
		for (const SMount* root : Roots)
		{
			std::vector<MountId> ledgerMounts;
			for (const SMount& mount : Mounts.GetMounts())
			{
				if (mount.OwnerRoot == root->OwnerRoot && InScopeMount[mount.Id] != 0u
					&& Options.Rules->GetSafety(mount.Name).bIdLedger)
				{
					ledgerMounts.push_back(mount.Id);
				}
			}
			if (ledgerMounts.empty())
			{
				continue;
			}
			const bool bEngine = root->Kind == EMountKind::Engine;
			SIdLedger ledger;
			SDiagnostic error;
			std::optional<SDiagnostic> gap;
			if (!ReadIdLedger(root->OwnerRoot, ledger, &error))
			{
				gap = MakeIdLedgerGap({}, root->GetRootMountPath(), bEngine, error.Message.View());
			}
			else
			{
				gap = FindIdLedgerGap(View, ledgerMounts, ledger, root->GetRootMountPath(), bEngine);
			}
			if (gap.has_value())
			{
				SDiagnostic& problem =
					Add(gap->Severity, gap->Code, gap->Subject, std::move(gap->Message), gap->FieldPath);
				problem.File = std::move(gap->File);
				problem.Line = gap->Line;
				problem.Column = gap->Column;
			}
		}
	}

	// ---- NAME003 as information: the former names nothing uses (§10.2) ----

	/**
	 * A former name of a meta that works - no live asset hides it, no other claims it: the registry reports those - and that
	 * no reference of the data goes through: the meta may drop it once no code and no save names the asset by it. Not in a
	 * quick run: it asks for nothing.
	 */
	void CheckFormerNames ()
	{
		if (Options.bQuick || GetTables(View).FormerPrimaries.Live == 0u)
		{
			return;
		}
		View.ForEachRecord([&] (SRecordId Record)
		{
			SAssetData data;
			View.ForEachFormerName(Record, [&] (FStringView Former, EFormerNameSource Source, bool bResolves)
			{
				if (Source != EFormerNameSource::Meta || !bResolves
					|| (data.MountPath.IsEmpty() && !View.GetRecord(Record, data)) || !IsInScope(data.MountPath))
				{
					return;
				}
				const FStringView alias = GetPrimaryAlias(data.AssetType, data.Type);
				bool bUsed = false;
				View.ForEachReferencer(Record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
				{
					FStringView edgeAlias;
					FStringView name;
					FStringView row;
					bUsed = bUsed
						|| (Edge.bNameTarget && SplitPrimaryText(Edge.TargetPath, edgeAlias, name, row)
							&& EqualPortable(edgeAlias, alias) && EqualPortable(name, Former));
				});
				if (!bUsed)
				{
					Add(ESeverity::Info, Name003, data.MountPath,
						FString::Format(
							"no reference in the data uses the former name '{}:{}': FormerNames may drop "
							"it once no code and no save uses it either",
							alias, Former),
						FString::Format("FormerNames[{}]", Former));
				}
			});
		});
	}

	// ---- DATA010: the cross-asset validators (§6.8 layer 3, M6 decision 30) ----

	/**
	 * A cross-asset result is about a set of records and is reported once, on one of them (Core-TestGame's validator: the
	 * first of the records sharing a name). A whole run takes it when its subject's mount is in scope. A run limited to paths
	 * (--staged, paths named) takes it when one of the paths lies in a mount of the subject's repository root, MIG001's rule:
	 * the commit that brings the second of two records sharing a name sees the problem its validator reported on the first.
	 */
	[[nodiscard]] bool IsCrossAssetInScope (FStringView Subject) const
	{
		const SMount* mount = MountOf(Subject);
		if (mount == nullptr || !IsInMountScope(Subject))
		{
			return false;
		}
		if (!Options.Paths.has_value())
		{
			return true;
		}
		return std::any_of(Options.Paths->begin(), Options.Paths->end(), [&] (const FString& Path)
		{
			const SMount* other = MountOf(Path);
			return other != nullptr && other->OwnerRoot == mount->OwnerRoot && IsInMountScope(Path);
		});
	}

	/**
	 * Where a result about an id the view does not hold is shown, having no record: the root of the scope's /Project
	 * (the Asset problems panel's scope is every mount, /Engine first, and a game's validator is no engine matter), else
	 * the scope's root.
	 */
	[[nodiscard]] FString GetUnheldResultRoot () const
	{
		for (const SMount& mount : Mounts.GetMounts())
		{
			if (mount.Kind == EMountKind::Project && mount.Id < InScopeMount.size() && InScopeMount[mount.Id] != 0u)
			{
				return mount.GetRootMountPath();
			}
		}
		return GetScopeRoot();
	}

	/**
	 * The file a record's mount path lies in: a row's ("<file>#<label>") is its table's, the part before a '#' that is a
	 * file of the view (a label, like a file name, may hold a '#' of its own); any other path is its own.
	 */
	[[nodiscard]] FStringView GetRecordFile (FStringView MountPath) const
	{
		if (View.FindFile(MountPath).has_value())
		{
			return MountPath;
		}
		for (uint32 hash = MountPath.FindLast('#'); hash != FStringView::NotFound && hash > 0u;
			hash = MountPath.FindLast('#', hash))
		{
			if (View.FindFile(MountPath.Left(hash)).has_value())
			{
				return MountPath.Left(hash);
			}
		}
		return MountPath;
	}

	void CheckDataValidators ()
	{
		if (Options.Paths.has_value() && Options.Paths->empty())
		{
			return;   // a limited run that names nothing (a commit of code alone): no root asks
		}
		const FString unheldRoot = GetUnheldResultRoot();
		(void)RunDataValidators(View, [&] (const SDiagnostic& Result)
		{
			// A report about an id the view does not hold names it in its message: shown on a root, not lost.
			const FString subject = Result.Subject.IsEmpty() ? unheldRoot : Result.Subject;
			if (IsCrossAssetInScope(subject))
			{
				SDiagnostic& problem = Add(Result.Severity, Result.Code, subject, Result.Message, Result.FieldPath);
				// A row is no file: File names its table's, while the Subject keeps the row.
				problem.File = GetSourceFileOf(GetRecordFile(subject));
			}
		});
	}

	// ---- The rule files' Validation: severities, per folder ----

	void ApplyValidation ()
	{
		if (Options.Rules == nullptr)
		{
			return;
		}
		TStringMap<std::shared_ptr<const SScanScope>> scopes;
		for (SDiagnostic& problem : Own)
		{
			if (problem.Code == 0u)
			{
				continue;
			}
			const FStringView asset = GetAssetOf(problem.Subject);
			const FStringView parent = GetMountPathParent(asset);
			const FString folder(parent.IsEmpty() ? asset : parent);
			auto found = scopes.find(folder);
			if (found == scopes.end())
			{
				std::vector<SDiagnostic> ignored;
				found = scopes.emplace(folder, Options.Rules->OpenFolderScope(folder, ignored)).first;
			}
			if (found->second != nullptr)
			{
				Options.Rules->ApplyValidation(*found->second, problem);
			}
		}
	}
};
}


ValidationRun_T::ValidationRun_T (const CRegistryView& InView, const SValidateOptions& InOptions)
	: View(InView)
	, Options(InOptions)
	, Mounts(*InOptions.Mounts)
{
	const std::span<const SMount> mounts = Mounts.GetMounts();
	InScopeMount.assign(mounts.size(), Options.Scope.empty() ? 1u : 0u);
	for (const MountId mount : Options.Scope)
	{
		if (mount < InScopeMount.size())
		{
			InScopeMount[mount] = 1u;
		}
	}
	Providers.assign(mounts.size(), nullptr);
	for (const auto& [mount, provider] : Options.Providers)
	{
		if (mount < Providers.size() && provider != nullptr && provider->GetName() != "None")
		{
			Providers[mount] = provider;
		}
	}
	if (Options.Paths.has_value())
	{
		for (const FString& path : *Options.Paths)
		{
			FoldedPaths.push_back(FString(GetAssetOf(path)).FoldCase());
		}
	}
}

const SMount* ValidationRun_T::MountOf (FStringView Subject) const noexcept
{
	return Mounts.Find(GetMountNameOf(Subject));
}

bool ValidationRun_T::IsInMountScope (FStringView Subject) const noexcept
{
	const SMount* mount = MountOf(Subject);
	return mount != nullptr && mount->Id < InScopeMount.size() && InScopeMount[mount->Id] != 0u;
}

bool ValidationRun_T::IsInPaths (FStringView Subject) const
{
	if (!Options.Paths.has_value())
	{
		return true;
	}
	const FString folded = FString(GetAssetOf(Subject)).FoldCase();
	return std::any_of(
		FoldedPaths.begin(), FoldedPaths.end(),
		[&] (const FString& Path) { return IsMountPathAtOrBelow(folded, Path, true); });
}

FString ValidationRun_T::GetSourceFileOf (FStringView MountPath) const
{
	FStringView mountName;
	FStringView relative;
	if (const SMount* mount = MountOf(MountPath);
		mount != nullptr && SplitMountPath(MountPath, mountName, relative) && !relative.IsEmpty())
	{
		return mount->GetSourceFile(relative);
	}
	return FString();
}

SDiagnostic& ValidationRun_T::Add (
	ESeverity Severity,
	uint32 Code,
	FStringView Subject,
	FString Message,
	FStringView FieldPath)
{
	SDiagnostic& problem = Own.emplace_back();
	problem.Severity = Severity;
	problem.Code = Code;
	problem.Subject = FString(Subject);
	problem.FieldPath = FString(FieldPath);
	problem.Message = std::move(Message);
	problem.File = GetSourceFileOf(Subject);
	return problem;
}


SDiagnostic MakeMissingGameModuleInfo (FStringView RootMountPath, FStringView Why, uint32 Documents)
{
	SDiagnostic info;
	info.Severity = ESeverity::Info;
	info.Code = Type001;
	info.Subject = FString(RootMountPath);
	info.Message = FString::Format(
		"game module not loaded ({}): {} document{} not checked, nor the project's schema lock (TYPE002); build the "
		"module and validate again",
		Why, Documents, Documents == 1u ? "" : "s");
	return info;
}

void RunValidation (const CRegistryView& View, const SValidateOptions& Options, std::vector<SDiagnostic>& Out)
{
	if (Options.Mounts == nullptr)
	{
		return;
	}
	CValidation(View, Options).Run(Out);
}

std::optional<MovedOrphan_D> FindMovedOrphan (
	const CRegistryView& View,
	const CMountTable& Mounts,
	FStringView MetaPath)
{
	const std::optional<SAssetMeta> orphan = ReadMetaAt(Mounts, MetaPath);
	bool bRedirected = false;
	const std::optional<SRecordId> record =
		orphan.has_value() ? View.Find(SAssetId { orphan->Guid, 0u }, &bRedirected) : std::nullopt;
	SAssetData data;
	if (!record.has_value() || bRedirected || !View.GetRecord(*record, data) || GetAssetOf(MetaPath) == data.MountPath)
	{
		return std::nullopt;
	}
	MovedOrphan_D out;
	out.Asset = data.Id;
	out.Path = FString(data.MountPath);
	if (const std::optional<SAssetMeta> own = ReadMetaAt(Mounts, GetMetaPath(out.Path)); own.has_value())
	{
		out.bSameSettings = HasSameSettings(*orphan, *own);
	}
	return out;
}

void FindMissingCompanions (const CRegistryView& View, const CMountTable& Mounts, std::vector<SDiagnostic>& Out)
{
	const auto isThere = [&] (FStringView MountPath)
	{
		if (View.FindFile(MountPath).has_value())
		{
			return true;
		}
		const std::optional<std::filesystem::path> path = Mounts.FromMountPath(MountPath);
		return !path.has_value() || platform::Stat(*path).has_value();
	};
	const auto add = [&] (SRecordId Record, FStringView MountPath, FStringView FieldPath)
	{
		SAssetData asset;
		if (View.GetRecord(Record, asset))
		{
			SDiagnostic& problem = Out.emplace_back();
			problem.Severity = ESeverity::Warning;
			problem.Code = kRef001;
			problem.Subject = asset.MountPath;
			problem.FieldPath = FString(FieldPath);
			problem.Message = FString::Format("{}{}{}", kNeeds, MountPath, kWhichIsGone);
		}
	};
	std::map<FString, std::vector<FStringView>> spellings;   // by the name without its escapes
	View.ForEachRecord([&] (SRecordId Record)
	{
		if (!View.GetImporterName(Record).Equals<ESearchCase::IgnoreCaseAscii>("Model.Gltf"))
		{
			// What others read by path they report themselves, and the files beside a .blend it does without: Blender exports it all
			// the same, with a sound or a font missing.
			return;
		}
		spellings.clear();
		View.ForEachCompanion(Record, [&] (FStringView MountPath)
		{
			spellings[frt::text::DecodeUriEscapes(MountPath).value_or(FString(MountPath))].push_back(MountPath);
		});
		for (const auto& [name, files] : spellings)
		{
			if (std::ranges::none_of(files, isThere))
			{
				const auto plain = std::ranges::find(files, name.View());
				add(Record, plain != files.end() ? *plain : files.front(), {});
			}
		}
		constexpr EDepFlags kByPath = EDepFlags::Build | EDepFlags::Path | EDepFlags::Declared;
		View.ForEachDependency(Record, kByPath | EDepFlags::Unresolved, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			if (!Edge.bAmbiguous && !isThere(Edge.TargetPath))
			{
				add(Record, Edge.TargetPath, Edge.FieldPath);
			}
		});
	});
}

FStringView GetMissingCompanion (const SDiagnostic& Problem)
{
	const FStringView message = Problem.Message;
	return Problem.Code == kRef001 && message.StartsWith(kNeeds) && message.EndsWith(kWhichIsGone)
		? message.RightChop(FStringView(kNeeds).Len()).LeftChop(FStringView(kWhichIsGone).Len())
		: FStringView();
}

FString DescribeUnreadDocuments (
	const CRegistryView& View,
	std::span<const FString> Targets,
	TFunctionRef<bool(FStringView Path)> IsLeftOut)
{
	// What the project's files use the engine's do not know.
	const bool bEngineToo = std::ranges::any_of(
		Targets, [] (const FString& Target) { return Target.IsEmpty() || Target.StartsWith("/Engine/"); });
	constexpr FStringLiteral kUsers[] = {
		"Document", "DataTable.Csv", "Material.Legacy", "Input.Legacy", "Model.Gltf"
	};
	const SRegistryTables& tables = GetTables(View);
	std::vector<FString> paths;
	View.ForEachRecord([&] (SRecordId Record)
	{
		const uint32 file = tables.Assets.File[Record.Value];
		const bool bBrokenMeta = tables.Files.MetaState[file] == EMetaState::Broken;
		const bool bBrokenFile = tables.Assets.ImportStatus[Record.Value] == EImportStatus::AnalyzeFailed;
		if (!bBrokenMeta && !bBrokenFile)
		{
			return;
		}
		const FStringView path = tables.Paths.Get(tables.Files.Path[file]);
		if ((!bEngineToo && path.StartsWith("/Engine/")) || IsLeftOut(path))
		{
			return;
		}
		const FStringView importer = View.GetImporterName(Record);
		if (bBrokenFile && std::ranges::any_of(kUsers, [importer] (FStringLiteral User) { return importer == User; }))
		{
			paths.emplace_back(path);
		}
		else if (bBrokenMeta && importer.StartsWith("Model."))
		{
			paths.push_back(GetMetaPath(path));   // it says which materials the model takes
		}
	});
	if (paths.empty())
	{
		return {};
	}
	std::ranges::sort(paths, LessPortableThenBytes);
	FString names;
	for (size_t i = 0u; i < std::min(paths.size(), kMaxUnreadNamed); ++i)
	{
		names.Append(i == 0u ? "" : ", ").Append(ToDisplayText(GetMountPathLeaf(paths[i])));
	}
	if (paths.size() > kMaxUnreadNamed)
	{
		names.AppendFormat(" and {} more", paths.size() - kMaxUnreadNamed);
	}
	return paths.size() == 1u
		? FString::Format("1{}it uses is not known: {}", kUnreadDocument, names)
		: FString::Format("{}{}they use is not known: {}", paths.size(), kUnreadDocuments, names);
}

bool IsAboutUnreadDocuments (FStringView Sentence)
{
	return Sentence.Contains(kUnreadDocument) || Sentence.Contains(kUnreadDocuments);
}

SValidationCounts CountValidation (std::span<const SDiagnostic> Problems) noexcept
{
	SValidationCounts counts;
	for (const SDiagnostic& problem : Problems)
	{
		switch (problem.Severity)
		{
			case ESeverity::Error: ++counts.Errors; break;
			case ESeverity::Warning: ++counts.Warnings; break;
			case ESeverity::Info: ++counts.Infos; break;
		}
	}
	return counts;
}
}
