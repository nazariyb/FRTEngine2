#include "Assets/Pipeline/Importers/ImporterUtils.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/Importers/BlenderHeader.h"
#include "Assets/Pipeline/Importers/BlenderTranslate.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Pipeline/TreeCache.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Tools/ToolLabelIndex.h"
#include "EnginePaths.h"
#include "Platform/BlockingFileReader.h"
#include "Platform/FileSystem.h"
#include "Platform/Process.h"
#include "Reflect/DataTreeJson.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
namespace
{
// ---- The label table's reader (BlenderTranslate.h; its writer is BlenderTranslate.cpp's WriteBlenderLabels) ----

// A mount path the table holds made whole: "" is the model, "#<label>" one of its own sub-assets, any other as it is.
FString WholeFromModel (FStringView Path, FStringView ModelMountPath)
{
	if (Path.IsEmpty())
	{
		return FString(ModelMountPath);
	}
	if (Path[0] == '#')
	{
		return FString::Format("{}{}", ModelMountPath, Path);
	}
	return FString(Path);
}

std::optional<FStringView> TextOf (reflect::HDataNode Node, FStringView Key)
{
	return Node.FindChild(Key).AsText();
}

// An unsigned field of at most Max.
std::optional<uint64> UIntOf (reflect::HDataNode Node, FStringView Key, uint64 Max)
{
	const std::optional<int64> value = Node.FindChild(Key).AsInt64();
	return value && *value >= 0 && static_cast<uint64>(*value) <= Max
		? std::optional<uint64>(static_cast<uint64>(*value))
		: std::nullopt;
}

// A field of 16 hex digits.
std::optional<uint64> HexOf (reflect::HDataNode Node, FStringView Key)
{
	const std::optional<FStringView> text = TextOf(Node, Key);
	return text && text->Len() == 16u ? text->ToUInt64(16u) : std::nullopt;
}

bool DecodeTag (reflect::HDataNode Node, STagDecl& Out)
{
	const std::optional<FStringView> key = TextOf(Node, "key");
	const std::optional<uint64> type = UIntOf(Node, "type", static_cast<uint64>(ETagType::RowRef));
	const std::optional<uint64> aux = UIntOf(Node, "aux", UINT32_MAX);
	const std::optional<uint64> bits = HexOf(Node, "bits");
	const std::optional<FStringView> text = TextOf(Node, "text");
	if (!key || !type || !aux || !bits || !text)
	{
		return false;
	}
	Out.Key = FString(*key);
	Out.Value.Type = static_cast<ETagType>(*type);
	Out.Value.Aux = static_cast<uint32>(*aux);
	Out.Value.Bits = *bits;
	Out.Value.Text = FString(*text);
	return true;
}

// One line of the table into Out and Inputs; false for a line that is no such line.
bool DecodeLine (
	reflect::HDataNode Line,
	FStringView Kind,
	FStringView ModelMountPath,
	SAnalyzeResult& Out,
	std::vector<SBlenderLabelInput>& Inputs)
{
	if (Kind == "tag")
	{
		return DecodeTag(Line, Out.Tags.emplace_back());
	}
	if (Kind == "sub")
	{
		const std::optional<FStringView> label = TextOf(Line, "label");
		const std::optional<uint64> subId = HexOf(Line, "subId");
		const std::optional<FStringView> typeName = TextOf(Line, "type");
		const std::optional<uint64> flags = UIntOf(Line, "flags", UINT16_MAX);
		const reflect::HDataNode tags = Line.FindChild("tags");
		const reflect::TypeId type =
			typeName ? reflect::CTypeRegistry::Get().Find(*typeName).Type : reflect::InvalidTypeId;
		if (!label || !subId || type == reflect::InvalidTypeId || !flags || !tags.IsSequence())
		{
			return false;
		}
		SSubEntryDecl& sub = Out.SubEntries.emplace_back();
		sub.Label = FString(*label);
		sub.SubId = *subId;
		sub.Type = type;
		sub.Flags = static_cast<ERecordFlags>(*flags);
		for (uint32 i = 0u; i < tags.GetCount(); ++i)
		{
			if (!DecodeTag(tags.GetValue(i), sub.Tags.emplace_back()))
			{
				return false;
			}
		}
		return true;
	}
	if (Kind == "edge")
	{
		const std::optional<uint64> from = HexOf(Line, "from");
		const std::optional<FStringView> path = TextOf(Line, "path");
		const std::optional<uint64> flags = UIntOf(Line, "flags", UINT16_MAX);
		const std::optional<FStringView> field = TextOf(Line, "field");
		if (!from || !path || !flags || !field)
		{
			return false;
		}
		SEdgeDecl& edge = Out.Edges.emplace_back();
		edge.FromSub = *from;
		edge.TargetPath = WholeFromModel(*path, ModelMountPath);
		edge.Flags = static_cast<EDepFlags>(*flags);
		edge.FieldPath = FString(*field);
		return true;
	}
	if (Kind == "companion")
	{
		const std::optional<FStringView> path = TextOf(Line, "path");
		if (path)
		{
			Out.Companions.emplace_back(*path);
		}
		return path.has_value();
	}
	if (Kind == "diagnostic")
	{
		const std::optional<uint64> severity = UIntOf(Line, "severity", static_cast<uint64>(ESeverity::Error));
		const std::optional<uint64> code = UIntOf(Line, "code", UINT32_MAX);
		const std::optional<FStringView> subject = TextOf(Line, "subject");
		const std::optional<FStringView> field = TextOf(Line, "field");
		const std::optional<FStringView> message = TextOf(Line, "message");
		if (!severity || !code || !subject || !field || !message)
		{
			return false;
		}
		SDiagnostic& diagnostic = Out.Diagnostics.emplace_back();
		diagnostic.Severity = static_cast<ESeverity>(*severity);
		diagnostic.Code = static_cast<uint32>(*code);
		diagnostic.Subject = WholeFromModel(*subject, ModelMountPath);
		diagnostic.FieldPath = FString(*field);
		diagnostic.Message = FString(*message);
		return true;
	}
	if (Kind == "input")
	{
		const std::optional<FStringView> path = TextOf(Line, "path");
		const std::optional<bool> bExists = Line.FindChild("exists").AsBool();
		const std::optional<bool> bPassThrough = Line.FindChild("passThrough").AsBool();
		if (!path || path->IsEmpty() || !bExists || !bPassThrough)
		{
			return false;
		}
		Inputs.push_back(SBlenderLabelInput { FString(*path), *bExists, *bPassThrough });
		return true;
	}
	return false;
}

/**
 * The file a mount path names, for Analyze's local checks of a label index entry (decision 28's "verify locally"): through the
 * registry's mount table (SAnalyzeContext::Mounts, every registry's Analyze); without one, a path of the model's own mount
 * below the root In.Path is in (In.FileMountPath's segments up from In.Path), else the process's installed mount table
 * (paths::FromMountPath). Nullopt for a path no table maps: with the registry's table, a mount it no longer has (FindLabels:
 * a miss); without one, not checked.
 */
std::optional<std::filesystem::path> ToDiskPath (const SAnalyzeInput& In, FStringView MountPath)
{
	const auto mountOf = [] (FStringView Path) -> FStringView
	{
		return Path.Len() > 1u && Path[0] == '/'
			? Path.Left(1u + Path.RightChop(1u).SplitFirst('/').Left.Len())
			: FStringView();
	};
	if (In.Context != nullptr && In.Context->Mounts != nullptr)
	{
		return In.Context->Mounts->FromMountPath(MountPath);
	}
	const FStringView mount = mountOf(In.FileMountPath.View());
	if (!mount.IsEmpty() && mountOf(MountPath) == mount && MountPath.Len() > mount.Len() + 1u
		&& MountPath[mount.Len()] == '/' && !In.Path.empty())
	{
		std::filesystem::path root = In.Path;
		for (FStringView rest = In.FileMountPath.View().RightChop(mount.Len() + 1u);;)
		{
			root = root.parent_path();
			const SStringSplit split = rest.SplitFirst('/');
			if (!split.bFound)
			{
				break;
			}
			rest = split.Right;
		}
		return root / MountPath.RightChop(mount.Len() + 1u).ToPath();
	}
	return paths::FromMountPath(MountPath);
}

bool IsSameStat (const platform::SFileStat& Stat, const SBuildFileStamp& Stamp) noexcept
{
	return !Stat.bDirectory && Stat.Size == Stamp.Size && Stat.LastWriteTime == Stamp.LastWriteTime
		&& Stat.Identity == Stamp.Identity;
}

// The located Blender's version as a header spells one (major * 100 + minor): its identity's version string's "x.y" when a
// process or the identity cache said it, else the executable's file version; nullopt when neither is known.
std::optional<uint16> GetLocatedVersion (const SToolStatus& Status)
{
	if (Status.Identity && !Status.Identity->Version.IsEmpty())
	{
		const FStringView version = Status.Identity->Version.View();
		const SStringSplit major = version.SplitFirst('.');
		if (major.bFound)
		{
			FStringView minor = major.Right;
			uint32 digits = 0u;
			while (digits < minor.Len() && minor[digits] >= '0' && minor[digits] <= '9')
			{
				++digits;
			}
			const std::optional<uint32> majorValue = major.Left.ToUInt32();
			const std::optional<uint32> minorValue = minor.Left(digits).ToUInt32();
			if (majorValue && minorValue && *majorValue < 600u && *minorValue < 100u)
			{
				return static_cast<uint16>(*majorValue * 100u + *minorValue);
			}
		}
	}
	if (!Status.Exe.IsEmpty())
	{
		const std::optional<platform::SFileVersion> version = platform::GetExecutableVersion(Status.Exe.ToPath());
		if (version && version->Major > 0u && version->Major < 600u && version->Minor < 100u)
		{
			return static_cast<uint16>(version->Major * 100u + version->Minor);
		}
	}
	return std::nullopt;
}


/**
 * Model.Blender (§7.11, §7.12; M9c decisions 25-37). Analyze is a lookup, never a run (decision 28):
 * - it reads the file's first BlenderHeaderReadBytes, statted before and after (a save in between is bSourceChanged: read
 *   again once it settles), for the header (BlenderHeader.h): anything that is no .blend header is AnalyzeFailed, "not a
 *   .blend file: ...", whatever the tool's state - so the header comes first (piece R's CToolTerms and the pending-label
 *   resolver count on an AnalyzeFailed .blend failing for its own bytes);
 * - the record's BlenderVersion tag is the header's version ("2.79", "5.1"; none for a gzip file, decision 35);
 * - the tool's status (CExternalTools::GetStatus, which locates and never starts): unavailable is decision 37's
 *   ImporterUnavailable with IMP010, a warning, DescribeToolUnavailable's text;
 * - the label index (decision 29; ToolLabelIndex.h), through the registry's tree cache's DDC (none: a miss), under the key
 *   the build service writes at the Translate's commit: the importer's AnalyzeVersion, the Translate row's version, the export
 *   script's hash (the status's), the settings' own AnalyzeHash (the registry hands a tool importer's Analyze the hash without
 *   the folder's filter hash its stamp folds in: the Types filter and Validation act on the result, never on the labels), the
 *   file's mount path (a moved or renamed .blend resolves its relative paths elsewhere: it misses, and is exported again) and
 *   the file's stat as read. A hit is one only while every Build:File input the entry records has the stat it was exported
 *   with, and every input that was missing is missing still (stats: "verify locally"; through the registry's mount table, in
 *   which an input of a mount the table no longer has is a miss); a pass-through image's source is not checked, since its
 *   content never changes the labels. A hit gives the record the label table's tags (the model facts),
 *   sub-entries, edges and companions, its diagnostics, and per reported input that is no pass-through image's source an
 *   upstream Build | Declared edge ("Blender.Inputs.<n>") from the record and from each sub-entry with a build when an
 *   importer claims its file's extension (a linked .blend, a texture whose pixels entered the export; a missing one too, its
 *   edge unresolved until the file appears), else a companion (a cache, any file no importer claims, there or missing):
 *   either way its edit reloads what is held of the model (FindLabels);
 * - a miss of an available tool is LabelsPending (decision 30): no sub-entries, the facts BlenderVersion alone, and the
 *   registry keeps the labels the record had; an unavailable tool's miss is no sub-entries (decision 37);
 * - a file saved by a newer Blender than the located one is a warning (decision 33): the export may lose data.
 * It never hashes the file (ContentHash stays nullopt) and never starts Blender. GetBuilds is the glTF records'
 * (GetGltfBuilds); Translate is BlenderTranslate.cpp's (TranslateBlender). This file is in no builder row.
 */
class CBlenderImporter final : public IAssetImporter
{
public:
	virtual const SImporterDesc& GetInfo () const noexcept override
	{
		static const SImporterDesc* const desc = FindImporter("Model.Blender");
		return *desc;
	}

	virtual bool Analyze (
		const SAnalyzeInput& In,
		const SResolvedSettings& Settings,
		SAnalyzeResult& Out) const override
	{
		// The header, between two stats of the file (Blender saves by writing `<f>@` and renaming it over the file).
		FString error;
		const std::optional<platform::SFileStat> before = platform::Stat(In.Path, &error);
		if (!before.has_value() || before->bDirectory)
		{
			Out.bSourceChanged = !before.has_value();   // gone between the scan and this read: a rename in flight
			Out.Diagnostics.push_back(importers::MakeFileDiagnostic(
				In, ESeverity::Error,
				FString::Format(
					"cannot open the .blend: {}", before.has_value() ? FString("it is a directory") : error)));
			return false;
		}
		platform::CBlockingFileReader reader;
		if (!reader.Open(In.Path, &error))
		{
			Out.bSourceChanged = reader.GetLastFailure() == platform::EFileFailure::InUse
				|| reader.GetLastFailure() == platform::EFileFailure::NotFound;
			Out.Diagnostics.push_back(importers::MakeFileDiagnostic(
				In, ESeverity::Error, FString::Format("cannot open the .blend: {}", error)));
			return false;
		}
		bool bMoved = reader.GetSize() != before->Size;
		std::vector<uint8> head(
			static_cast<size_t>((std::min)(reader.GetSize(), static_cast<uint64>(BlenderHeaderReadBytes))));
		const std::optional<uint64> read = reader.ReadAt(0u, head, &error);
		bMoved = bMoved || (!read.has_value() && reader.GetLastFailure() == platform::EFileFailure::InUse)
			|| (read.has_value() && *read < head.size());
		reader.Close();
		const std::optional<platform::SFileStat> after = platform::Stat(In.Path);
		if (bMoved || !after.has_value() || after->bDirectory || after->Size != before->Size
			|| after->LastWriteTime != before->LastWriteTime || !(after->Identity == before->Identity))
		{
			Out.bSourceChanged = true;
			Out.Diagnostics.push_back(importers::MakeFileDiagnostic(
				In, ESeverity::Error,
				"the .blend changed while it was read (a save still writing it?): it is read again once it settles"));
			return false;
		}
		if (!read.has_value())
		{
			Out.Diagnostics.push_back(importers::MakeFileDiagnostic(
				In, ESeverity::Error, FString::Format("cannot read the .blend: {}", error)));
			return false;
		}
		head.resize(static_cast<size_t>(*read));
		EBlenderHeaderError headerError = EBlenderHeaderError::NotBlend;
		const std::optional<SBlenderHeader> header = ReadBlenderHeader(head, &headerError);
		if (!header.has_value())
		{
			Out.Diagnostics.push_back(
				importers::MakeFileDiagnostic(In, ESeverity::Error, FString(DescribeBlenderHeaderError(headerError))));
			return false;
		}

		// The tool, then the labels of the last export of exactly these bytes and settings.
		const SToolStatus status = CExternalTools::Get().GetStatus(GetExternalTool(GetInfo()));
		const bool bHit = FindLabels(In, Settings, *before, status, Out);
		if (!status.bAvailable)
		{
			Out.Status = EImportStatus::ImporterUnavailable;
			Out.Diagnostics.push_back(
				importers::MakeFileDiagnostic(In, ESeverity::Warning, DescribeToolUnavailable(status), Imp010));
		}
		else
		{
			if (!bHit)
			{
				Out.Flags |= ERecordFlags::LabelsPending;
			}
			const std::optional<uint16> located = header->Version != 0u ? GetLocatedVersion(status) : std::nullopt;
			if (located && header->Version > *located)
			{
				Out.Diagnostics.push_back(importers::MakeFileDiagnostic(
					In, ESeverity::Warning,
					FString::Format(
						"saved by Blender {}, newer than "
						"the located {}: the export may lose data",
						FormatBlenderVersion(header->Version), FormatBlenderVersion(*located))));
			}
		}
		if (const FString version = FormatBlenderVersion(header->Version); !version.IsEmpty())
		{
			Out.Tags.push_back({ "BlenderVersion", STagValue::FromName(version.View()) });
		}
		return true;
	}

	// The builds of a glTF record (GltfLabels.h): Model.Blender's labels are the glTF translation's (decision 26).
	virtual void GetBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out) const override
	{
		GetGltfBuilds(Analysis, Out);
	}

	virtual EBuildResult Translate (
		IBuildContext& Context,
		const SResolvedSettings& Settings,
		SBuildOutputs& Out) const override
	{
		return TranslateBlender(Context, Settings, Out);
	}

private:
	// The label index's entry of this file's stat and settings, checked against the disk, into Out (see the class comment);
	// false on a miss, Out untouched.
	bool FindLabels (
		const SAnalyzeInput& In,
		const SResolvedSettings& Settings,
		const platform::SFileStat& Stat,
		const SToolStatus& Status,
		SAnalyzeResult& Out) const
	{
		const CDerivedDataCache* const store =
			In.Context != nullptr && In.Context->TreeCache != nullptr ? In.Context->TreeCache->GetStore() : nullptr;
		SBuilderKeyVersion version;
		if (store == nullptr || !FindTranslateKeyVersion(GetTranslateBuilder(GetInfo()).View(), version))
		{
			return false;
		}
		const hash::SContentHash key = MakeToolLabelKey(
			GetInfo().AnalyzeVersion, version, Status.ScriptHash, Settings.AnalyzeHash, In.FileMountPath.View(),
			Stat.Identity, Stat.Size, Stat.LastWriteTime);
		SToolLabelRecord record;
		if (!ReadToolLabels(*store, key, record))
		{
			return false;
		}
		// The registry's table maps every input its exports recorded (the build service maps each reported path through it, and an
		// input in no mount is IMP012, which records nothing), so an input it cannot map is in a mount it no longer has - a plugin
		// removed since the export, or another registry's export of the same file - and only an export can say what the file reads
		// now: a miss. Without a table (an Analyze no registry runs) such an input is not checked.
		const bool bRegistryTable = In.Context != nullptr && In.Context->Mounts != nullptr;
		for (const SBuildFileStamp& stamp : record.Inputs)
		{
			const std::optional<std::filesystem::path> path = ToDiskPath(In, stamp.Name.View());
			if (!path)
			{
				if (bRegistryTable)
				{
					return false;   // in a mount the registry no longer has: export again
				}
				continue;   // a path no mount table maps (ToDiskPath): not checked
			}
			const std::optional<platform::SFileStat> now = platform::Stat(*path);
			if (!now || !IsSameStat(*now, stamp))
			{
				return false;   // an input's edit since the export: export again
			}
		}
		SAnalyzeResult labels;
		std::vector<SBlenderLabelInput> inputs;
		if (!ReadBlenderLabels(record.Labels, In.FileMountPath.View(), labels, inputs))
		{
			return false;
		}
		for (const SBlenderLabelInput& input : inputs)
		{
			if (!input.bExists && !input.bPassThrough)
			{
				// Missing as the export script judges it (frt_export.py's Inputs: a regular file or nothing), so a folder at the path
				// - an image whose path names a folder - is no created input, and the next re-analysis is not a miss again.
				const std::optional<std::filesystem::path> path = ToDiskPath(In, input.MountPath.View());
				if (!path && bRegistryTable)
				{
					return false;   // in a mount the registry no longer has: export again
				}
				const std::optional<platform::SFileStat> now = path ? platform::Stat(*path) : std::nullopt;
				if (now && !now->bDirectory)
				{
					return false;   // a missing input created since the export: export again
				}
			}
		}

		for (STagDecl& tag : labels.Tags)
		{
			Out.Tags.push_back(std::move(tag));
		}
		for (SSubEntryDecl& sub : labels.SubEntries)
		{
			Out.SubEntries.push_back(std::move(sub));
		}
		for (SEdgeDecl& edge : labels.Edges)
		{
			Out.Edges.push_back(std::move(edge));
		}
		const auto addCompanion = [&Out] (const FString& Path)
		{
			if (std::find(Out.Companions.begin(), Out.Companions.end(), Path) == Out.Companions.end())
			{
				Out.Companions.push_back(Path);
			}
		};
		for (const FString& companion : labels.Companions)
		{
			addCompanion(companion);
		}
		for (SDiagnostic& diagnostic : labels.Diagnostics)
		{
			Out.Diagnostics.push_back(std::move(diagnostic));
		}
		// The reported inputs the catalog follows (decision 28): an asset of its own (a linked .blend, a texture whose pixels entered
		// the export) an upstream edge - Build | Declared, no Path (RegistryCatalog.cpp's IsUpstreamEdge) - from the record and from
		// each sub-entry the Translate's values build, any other file a companion. The model's Translate reads the input's bytes,
		// so the catalog must see its edits as it sees a companion's (the file's stat in FileInputsOf): a Path edge is a read by
		// path, whose target the catalog follows for its resolution alone (InputsOf) and never for its edits
		// (NoteUpstreamDependents), and a sub-entry's InputsOf holds the edges it declares, not the record's - so with Build | Path
		// | Declared from the record alone, a library edit reloaded neither the held model nor its mesh. An upstream edge folds the
		// input's record and file into the InputsOf of each loaded record that declares it, and its record's change notes them.
		// A pass-through image's source is its image entry's edge already (the label table's): its content enters no value.
		std::vector<uint64> builtFrom { 0u };   // the record, then each sub-entry with a build: not NoBuild, an image only Embedded
		for (const SSubEntryDecl& sub : Out.SubEntries)
		{
			if (!HasAnyFlags(sub.Flags, ERecordFlags::NoBuild)
				&& (!sub.Label.View().StartsWith("image:") || HasAnyFlags(sub.Flags, ERecordFlags::Embedded)))
			{
				builtFrom.push_back(sub.SubId);
			}
		}
		for (size_t n = 0u; n < inputs.size(); ++n)
		{
			const SBlenderLabelInput& input = inputs[n];
			if (input.bPassThrough)
			{
				continue;
			}
			if (FindImporterForFile(GetMountPathLeaf(input.MountPath.View())) == nullptr)
			{
				addCompanion(input.MountPath);
				continue;
			}
			for (const uint64 from : builtFrom)
			{
				SEdgeDecl& edge = Out.Edges.emplace_back();
				edge.FromSub = from;
				edge.TargetPath = input.MountPath;
				edge.Flags = EDepFlags::Build | EDepFlags::Declared;
				edge.FieldPath = FString::Format("Blender.Inputs.{}", n);
			}
		}
		return true;
	}
};
}


bool ReadBlenderLabels (
	std::span<const uint8> Bytes,
	FStringView ModelMountPath,
	SAnalyzeResult& Out,
	std::vector<SBlenderLabelInput>& OutInputs,
	FString* OutError)
{
	SAnalyzeResult read;
	std::vector<SBlenderLabelInput> inputs;
	const auto fail = [OutError] (uint32 Line, FStringView Why)
	{
		if (OutError != nullptr)
		{
			*OutError = FString::Format("line {} of the label table: {}", Line, Why);
		}
		return false;
	};
	const FStringView text(reinterpret_cast<const char*>(Bytes.data()), static_cast<uint32>(Bytes.size()));
	if (Bytes.size() > UINT32_MAX)
	{
		return fail(0u, "too long");
	}
	bool bHeader = false;
	uint32 line = 0u;
	for (FStringView rest = text; !rest.IsEmpty();)
	{
		const SStringSplit split = rest.SplitFirst('\n');
		const FStringView lineText = split.Left;
		rest = split.bFound ? split.Right : FStringView();
		++line;
		if (!split.bFound)
		{
			return fail(line, "not ended by a line break");
		}
		reflect::CDataTree tree;
		SDiagnostic parseError;
		if (!reflect::ParseJson(lineText, tree, &parseError) || !tree.GetRoot().IsMap())
		{
			return fail(
				line, parseError.Message.IsEmpty() ? FStringView("not a JSON object") : parseError.Message.View());
		}
		const reflect::HDataNode root = tree.GetRoot();
		const std::optional<FStringView> kind = TextOf(root, "kind");
		if (!kind)
		{
			return fail(line, "no kind");
		}
		if (!bHeader)
		{
			if (*kind != "labels" || UIntOf(root, "format", UINT32_MAX) != std::optional<uint64>(BlenderLabelsFormat))
			{
				return fail(line, "not a label table of this format");
			}
			bHeader = true;
			continue;
		}
		if (!DecodeLine(root, *kind, ModelMountPath, read, inputs))
		{
			return fail(line, "a line of no known kind, or a field missing");
		}
	}
	if (!bHeader)
	{
		return fail(0u, "empty");
	}
	Out.Tags.insert(
		Out.Tags.end(), std::make_move_iterator(read.Tags.begin()), std::make_move_iterator(read.Tags.end()));
	Out.SubEntries.insert(
		Out.SubEntries.end(), std::make_move_iterator(read.SubEntries.begin()),
		std::make_move_iterator(read.SubEntries.end()));
	Out.Edges.insert(
		Out.Edges.end(), std::make_move_iterator(read.Edges.begin()), std::make_move_iterator(read.Edges.end()));
	Out.Companions.insert(
		Out.Companions.end(), std::make_move_iterator(read.Companions.begin()),
		std::make_move_iterator(read.Companions.end()));
	Out.Diagnostics.insert(
		Out.Diagnostics.end(), std::make_move_iterator(read.Diagnostics.begin()),
		std::make_move_iterator(read.Diagnostics.end()));
	OutInputs = std::move(inputs);
	return true;
}


namespace importers
{
const IAssetImporter& GetBlenderImporter () noexcept
{
	static const CBlenderImporter importer;
	return importer;
}
}
}
