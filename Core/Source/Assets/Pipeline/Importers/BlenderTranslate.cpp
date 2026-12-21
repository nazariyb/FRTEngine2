#include "Assets/Pipeline/Importers/BlenderTranslate.h"

#include <algorithm>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <cgltf.h>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Pipeline/Importers/AssimpRecordingIo.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Pipeline/Importers/GltfTranslate.h"
#include "Assets/Tools/ExternalTool.h"
#include "Assets/Tools/ToolLabelIndex.h"
#include "Reflect/TypeRegistry.h"
#include "Text/JsonWriter.h"
#include "Text/Uri.h"


// Model.Blender's Translate step (BlenderTranslate.h). A source of the Translate:Model.Blender row (Assets/BuilderVersions.inl):
// pure - what it reads comes through the build context (RunTool's export, ResolvePath) - so no file access, no global state,
// no iteration of a hash table into an output.
namespace frt::assets
{
namespace
{
// frt.BlenderSettings' own fields (Pipeline/ImporterTable.cpp), in their order: what the export script takes (MakeBlenderToolSettings).
constexpr FStringLiteral BlenderOwnSettings[] = { "Scene", "Collection", "ApplyModifiers", "IncludeHidden" };

// A Translate problem about the model (Subject: the build service's, the asset).
void ReportTranslate (IBuildContext& Context, ESeverity Severity, uint32 Code, FString Message)
{
	SDiagnostic diagnostic;
	diagnostic.Severity = Severity;
	diagnostic.Code = Code;
	diagnostic.Message = std::move(Message);
	Context.Report(diagnostic);
}

// The folder of BlenderExportRootName, its '/' included: the names Assimp opens below it are the export's files.
FStringView GetExportFolder () noexcept
{
	const FStringView root(BlenderExportRootName);
	return root.Left(root.Len() - FStringView(BlenderExportFileName).Len());
}

/**
 * What the export wrote, as the translation and the label table see it: the files (a pass-through image's copy among them)
 * and each pass-through image with whether a record answers its source's mount path (ResolvePath, a recorded Build:Path input
 * of the step, asked once per image in the result's order), which decides what the image is (Classify).
 */
class CBlenderExport
{
public:
	CBlenderExport (IBuildContext& Context, const SToolResult& Result)
		: Files(Result.Files)
	{
		for (const SToolPassThrough& image : Result.PassThrough)
		{
			const bool bRecord = !image.MountPath.IsEmpty() && Context.ResolvePath(image.MountPath.View(), FStringView()).IsValid();
			PassThrough.push_back(SPassThrough { image.File, image.MountPath, bRecord });
		}
	}

	// The file of the export named Name (relative to the export's folder), a pass-through copy included; null when none.
	[[nodiscard]] const SToolFile* FindFile (FStringView Name) const noexcept
	{
		const auto file = std::find_if(Files.begin(), Files.end(), [Name] (const SToolFile& File) { return File.Name.View() == Name; });
		return file != Files.end() ? &*file : nullptr;
	}

	// A file the export wrote that is no pass-through copy: what the glTF reads by its name.
	[[nodiscard]] const SToolFile* FindWritten (FStringView Name) const noexcept
	{
		return FindPassThrough(Name) == nullptr ? FindFile(Name) : nullptr;
	}

	/**
	 * What an image URI of the export names, as written and then URI-decoded (DecodedUri; empty: the same): a pass-through
	 * image whose source a record answers is that source's mount path; any other image the export wrote - packed, generated,
	 * composed, or a pass-through whose source no record answers - its bytes, an embedded image of the model; else nothing.
	 */
	[[nodiscard]] SGltfSlotImage Classify (FStringView Uri, FStringView DecodedUri) const
	{
		SGltfSlotImage image;
		for (const FStringView form : { Uri, DecodedUri })
		{
			if (form.IsEmpty())
			{
				continue;
			}
			if (const SPassThrough* const passed = FindPassThrough(form); passed != nullptr && passed->bRecord)
			{
				image.Kind = SGltfSlotImage::EKind::MountPath;
				image.MountPath = passed->MountPath;
				return image;
			}
			if (const SToolFile* const file = FindFile(form))
			{
				image.Kind = SGltfSlotImage::EKind::Embedded;
				image.Bytes = file->Bytes;
				return image;
			}
		}
		return image;
	}

private:
	struct SPassThrough
	{
		FString File;
		FString MountPath;
		bool bRecord = false;
	};

	[[nodiscard]] const SPassThrough* FindPassThrough (FStringView Name) const noexcept
	{
		const auto passed = std::find_if(PassThrough.begin(), PassThrough.end(), [Name] (const SPassThrough& Image) { return Image.File.View() == Name; });
		return passed != PassThrough.end() ? &*passed : nullptr;
	}

	const std::vector<SToolFile>& Files;
	std::vector<SPassThrough> PassThrough;
};

// The glTF's files for Assimp: the root, and every name below the export's folder that names a file the export wrote (its
// buffer), never a pass-through copy (decision 26: the translation reads such an image by path, through the slot resolver).
class CExportFileSource final : public IGltfFileSource
{
public:
	CExportFileSource (const CBlenderExport& InExport, std::span<const uint8> InRoot)
		: Export(InExport)
		, Root(InRoot)
	{}

	std::optional<std::span<const uint8>> ReadRoot () override
	{
		return Root;
	}

	std::optional<std::vector<uint8>> Read (FStringView Name) override
	{
		const FStringView folder = GetExportFolder();
		if (!Name.StartsWith(folder))
		{
			return std::nullopt;
		}
		const SToolFile* const file = Export.FindWritten(Name.RightChop(folder.Len()));
		return file != nullptr ? std::optional<std::vector<uint8>>(file->Bytes) : std::nullopt;
	}

private:
	const CBlenderExport& Export;
	const std::span<const uint8> Root;
};

// Each slot's external image (decision 26): what the export's URI names (CBlenderExport::Classify).
class CExportSlotResolver final : public IGltfSlotResolver
{
public:
	explicit CExportSlotResolver (const CBlenderExport& InExport)
		: Export(InExport)
	{}

	SGltfSlotImage ResolveImage (FStringView Uri, FStringView DecodedUri) override
	{
		return Export.Classify(Uri, DecodedUri);
	}

private:
	const CBlenderExport& Export;
};

// ---- The label table's writer (BlenderTranslate.h; its reader is BlenderImporter.cpp's ReadBlenderLabels) ----

// A mount path as the table holds it: one of the model's own ("<model>#<label>": "#<label>"; the model itself: "") relative
// to it, any other as it is (a mount path starts with '/', so the two never meet).
FString RelativeToModel (FStringView Path, FStringView ModelMountPath)
{
	if (Path == ModelMountPath)
	{
		return FString();
	}
	if (Path.Len() > ModelMountPath.Len() && Path.StartsWith(ModelMountPath) && Path[ModelMountPath.Len()] == '#')
	{
		return FString(Path.RightChop(ModelMountPath.Len()));
	}
	return FString(Path);
}

json::CJsonObject EncodeTag (const STagDecl& Tag)
{
	json::CJsonObject tag;
	tag.AddString("key", Tag.Key.View());
	tag.AddUInt("type", static_cast<uint64>(Tag.Value.Type));
	tag.AddUInt("aux", Tag.Value.Aux);
	tag.AddString("bits", FString::Format("{:016x}", Tag.Value.Bits).View());
	tag.AddString("text", Tag.Value.Text.View());
	return tag;
}

void AppendLine (std::vector<uint8>& Out, const json::CJsonObject& Line)
{
	FString text = Line.ToString();
	text += '\n';
	const std::span<const uint8> bytes = text.View().AsBytes();
	Out.insert(Out.end(), bytes.begin(), bytes.end());
}
}


std::vector<std::pair<FString, FString>> MakeBlenderToolSettings (const SResolvedSettings& Settings)
{
	std::vector<std::pair<FString, FString>> settings;
	if (Settings.Table == nullptr)
	{
		return settings;
	}
	const SStringEqualIgnoreCase equal;
	for (const FStringLiteral name : BlenderOwnSettings)
	{
		const std::span<const SSettingsField> fields = Settings.Table->Fields;
		const auto field = std::find_if(fields.begin(), fields.end(), [&] (const SSettingsField& Field) { return equal(Field.Name, FStringView(name)); });
		if (field == fields.end())
		{
			continue;
		}
		const uint16 index = static_cast<uint16>(field - fields.begin());
		const auto value = std::find_if(Settings.Values.begin(), Settings.Values.end(), [index] (const SSettingValue& Value) { return Value.Field == index; });
		settings.emplace_back(FString(name), value != Settings.Values.end() ? value->Text : field->Default);
	}
	return settings;
}

bool WriteBlenderLabels (const SAnalyzeResult& Described, std::span<const SBlenderLabelInput> Inputs, FStringView ModelMountPath,
	std::vector<uint8>& Out, FString& OutError)
{
	std::vector<uint8> bytes;
	AppendLine(bytes, json::CJsonObject().AddString("kind", "labels").AddUInt("format", BlenderLabelsFormat));
	for (const STagDecl& tag : Described.Tags)
	{
		AppendLine(bytes, json::CJsonObject().AddString("kind", "tag").AddFields(EncodeTag(tag)));
	}
	for (const SSubEntryDecl& sub : Described.SubEntries)
	{
		const reflect::STypeInfo* const type = reflect::CTypeRegistry::Get().Get(sub.Type);
		if (type == nullptr || !sub.Pending.Name.IsEmpty())
		{
			OutError = FString::Format("the label table cannot hold the sub-entry {}: its type is no registered type", sub.Label);
			return false;
		}
		std::vector<json::CJsonObject> tags;
		for (const STagDecl& tag : sub.Tags)
		{
			tags.push_back(EncodeTag(tag));
		}
		AppendLine(bytes, json::CJsonObject().AddString("kind", "sub").AddString("label", sub.Label.View())
			.AddString("subId", FString::Format("{:016x}", sub.SubId).View()).AddString("type", type->Name)
			.AddUInt("flags", static_cast<uint64>(sub.Flags)).AddObjectArray("tags", tags));
	}
	for (const SEdgeDecl& edge : Described.Edges)
	{
		if (edge.Target.IsValid() || !edge.TargetName.IsEmpty() || edge.ExpectedType != reflect::InvalidTypeId || edge.TargetPath.IsEmpty())
		{
			OutError = FString::Format("the label table cannot hold the edge at {}: an edge by id, by name or of a field type", edge.FieldPath);
			return false;
		}
		AppendLine(bytes, json::CJsonObject().AddString("kind", "edge").AddString("from", FString::Format("{:016x}", edge.FromSub).View())
			.AddString("path", RelativeToModel(edge.TargetPath.View(), ModelMountPath).View()).AddUInt("flags", static_cast<uint64>(edge.Flags))
			.AddString("field", edge.FieldPath.View()));
	}
	for (const FString& companion : Described.Companions)
	{
		AppendLine(bytes, json::CJsonObject().AddString("kind", "companion").AddString("path", companion.View()));
	}
	for (const SDiagnostic& diagnostic : Described.Diagnostics)
	{
		AppendLine(bytes, json::CJsonObject().AddString("kind", "diagnostic").AddUInt("severity", static_cast<uint64>(diagnostic.Severity))
			.AddUInt("code", diagnostic.Code).AddString("subject", RelativeToModel(diagnostic.Subject.View(), ModelMountPath).View())
			.AddString("field", diagnostic.FieldPath.View()).AddString("message", diagnostic.Message.View()));
	}
	// The inputs in mount path order, each once (the tool's order is its own; the table's bytes are the step's output).
	std::vector<SBlenderLabelInput> inputs(Inputs.begin(), Inputs.end());
	std::sort(inputs.begin(), inputs.end(), [] (const SBlenderLabelInput& A, const SBlenderLabelInput& B) { return A.MountPath.View() < B.MountPath.View(); });
	inputs.erase(std::unique(inputs.begin(), inputs.end(), [] (const SBlenderLabelInput& A, const SBlenderLabelInput& B) { return A.MountPath == B.MountPath; }),
		inputs.end());
	for (const SBlenderLabelInput& input : inputs)
	{
		AppendLine(bytes, json::CJsonObject().AddString("kind", "input").AddString("path", input.MountPath.View()).AddBool("exists", input.bExists)
			.AddBool("passThrough", input.bPassThrough));
	}
	Out = std::move(bytes);
	return true;
}

EBuildResult TranslateBlender (IBuildContext& Context, const SResolvedSettings& Settings, SBuildOutputs& Out)
{
	SToolRequest request;
	request.Tool = BlenderToolName;
	request.Settings = MakeBlenderToolSettings(Settings);
	SToolResult result;
	if (Context.RunTool(request, result) != EInputResult::Ok)
	{
		return EBuildResult::Failed;   // RunTool reported why (nothing for a discarded or an aborted run: the build service's)
	}
	const FString modelPath(Context.GetAsset().MountPath);
	const CBlenderExport exported(Context, result);
	const SToolFile* const root = exported.FindWritten(BlenderExportFileName);
	if (root == nullptr)
	{
		ReportTranslate(Context, ESeverity::Error, Build001, FString::Format("Blender's export of {} holds no {}", modelPath,
			FStringView(BlenderExportFileName)));
		return EBuildResult::Failed;
	}

	// The glTF translation, as Model.Gltf's (decision 26).
	CExportFileSource files(exported, root->Bytes);
	CExportSlotResolver slots(exported);
	const EBuildResult translated = TranslateGltf(Context, SGltfTranslateInput { Settings, files, slots, BlenderExportRootName, modelPath.View() }, Out);
	if (translated != EBuildResult::Ok)
	{
		return translated;
	}

	// The label table (decision 27): what Analyze declares for this export, over the same classification of its images.
	const auto failLabels = [&] (FString Why)
	{
		Out.Values.clear();
		ReportTranslate(Context, ESeverity::Error, Build001, FString::Format("the label table of {} cannot be written: {}", modelPath, Why));
		return EBuildResult::Failed;
	};
	std::span<const uint8> json = root->Bytes;
	FString error;
	if (json.size() >= GlbHeaderBytes + GlbChunkHeaderBytes && json[0] == 'g' && json[1] == 'l' && json[2] == 'T' && json[3] == 'F')
	{
		const std::optional<SGlbJsonChunk> chunk = ParseGlbHeader(json, json.size(), &error);
		if (!chunk || chunk->Offset + chunk->Length > json.size())
		{
			return failLabels(FString::Format("not a valid GLB file: {}", error));
		}
		json = json.subspan(static_cast<size_t>(chunk->Offset), static_cast<size_t>(chunk->Length));
	}
	const TGltfDataPtr document = ParseGltfJson(json, &error);
	if (!document)
	{
		return failLabels(FString::Format("cgltf cannot parse the document: {}", error));
	}
	SAnalyzeInput model;
	model.FileMountPath = modelPath;
	const auto resolveUri = [&exported] (FStringView Uri, FStringView /*FieldPath*/, bool bImage, SAnalyzeResult& /*Result*/)
	{
		SGltfUriPaths paths;
		if (!bImage)
		{
			return paths;   // a buffer: a file of the export, no file of a mount
		}
		const std::optional<FString> decoded = text::DecodeUriEscapes(Uri);
		SGltfSlotImage image = exported.Classify(Uri, decoded ? decoded->View() : FStringView());
		if (image.Kind == SGltfSlotImage::EKind::MountPath)
		{
			paths.Picked = std::move(image.MountPath);
		}
		paths.bEmbedded = image.Kind == SGltfSlotImage::EKind::Embedded;
		return paths;
	};
	// A pass-through image's mount path is answered only when a record answers it (Classify): an asset of its own.
	const auto isClaimed = [] (FStringView /*MountPath*/) { return true; };
	SAnalyzeResult described;
	DescribeGltfLabels(*document, SGltfLabelResolver { model, resolveUri, isClaimed }, described);

	std::vector<SBlenderLabelInput> inputs;
	for (const SToolInput& input : result.Inputs)
	{
		const bool bPassThrough = std::any_of(result.PassThrough.begin(), result.PassThrough.end(),
			[&input] (const SToolPassThrough& Image) { return Image.MountPath == input.MountPath; });
		inputs.push_back(SBlenderLabelInput { input.MountPath, input.bExists, bPassThrough });
	}
	if (!WriteBlenderLabels(described, inputs, modelPath.View(), Out.Add(ToolLabelsValueName), error))
	{
		return failLabels(std::move(error));
	}
	return EBuildResult::Ok;
}
}
