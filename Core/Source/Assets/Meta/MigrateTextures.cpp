#include "Assets/Meta/MigrateTextures.h"

#include <memory>

#include "Assets/Meta/MetaTypes.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryTypes.h"


namespace frt::assets
{
// Each slot's path is its leaf's (MaterialData.h): the table cannot drift from the document format.
static_assert([] ()
{
	for (const SMaterialTextureSlot& slot : MaterialTextureSlots)
	{
		if (FStringView(slot.Path) != FStringView(graphics::MaterialLeafPaths[static_cast<uint32>(slot.Leaf)]))
		{
			return false;
		}
	}
	return true;
}(), "a texture slot's path is its material leaf's");

std::optional<ETextureColorSpace> FindTextureVariantOfSubId (uint64 SubId) noexcept
{
	for (uint32 i = 0u; i < TextureColorSpaceCount && SubId != 0u; ++i)
	{
		const ETextureColorSpace space = static_cast<ETextureColorSpace>(i);
		if (SubId == MakeSubId(TextureVariantLabel(space)))
		{
			return space;
		}
	}
	return std::nullopt;
}

std::optional<STextureSpaces> ResolveTextureSpaces (
	const CRulesEngine& Rules,
	FStringView TextureMountPath,
	reflect::TypeId Type,
	const SAssetMeta* Meta)
{
	const SImporterDesc* texture = FindImporter("Texture");
	const SSettingsSchema* textureSettings = texture != nullptr ? texture->GetSettings() : nullptr;
	if (textureSettings == nullptr)
	{
		return std::nullopt;
	}
	std::vector<SDiagnostic> ignored;
	const std::shared_ptr<const SScanScope> scope =
		Rules.OpenFolderScope(GetMountPathParent(TextureMountPath), ignored);
	if (!scope)
	{
		return std::nullopt;
	}
	SFileFacts facts;
	facts.Type = Type;
	facts.Meta = Meta;
	const SEffectiveFileSettings effective = Rules.ResolveFile(*scope, TextureMountPath, facts, false);
	if (effective.Settings.Table != textureSettings)
	{
		return std::nullopt;
	}
	STextureSpaces out;
	out.Main = ParseTextureColorSpaceName(FindSettingValue(effective.Settings, "ColorSpace"))
		.value_or(ETextureColorSpace::Srgb);
	if (!ParseTextureVariants(
		FindSettingValue(effective.Settings, "Variants"), out.Main, out.Variants, out.VariantsError))
	{
		out.Variants.clear();
	}
	return out;
}
}


/**
 * The migration itself (MigrateTextures.h; M8 decision 27): dev only, as the material migrations are, since it reads the
 * material-use recordings (ReadMaterialUses and MakeRecordedDefault are dev tools) and the migrate table names it only
 * where FRT_WITH_DEV_TOOLS is on (Migrations.cpp). Per root:
 * 1. the root's refusals (material-refs not recorded or a REF007 left): nothing is written;
 * 2. the uses: each frt.Material document of the root and the texture fields of its effective tree, its `base:` chain's
 *    included (a), then each optional recorded use's undecided leaves with a default string, anchored (b), and the
 *    JSON texture slots of glTF materials with builds (c, M9a decision 41). cgltf reads the JSON as Analyze does, and
 *    the registry probes each image URI as written, then with its URI escapes decoded. Like recorded defaults, model
 *    slots claim a variant by slot space and need no edit. A model material ends a `base:` chain and decides every leaf.
 *    Each use names a texture in the root's mounts. An unreadable model is refused, leaving the step unrecorded.
 * 3. per texture: its meta and effective spaces read, the main space and the variants decided, the meta planned; per
 *    document use whose reference does not claim the asset built in its slot's space, the field's rewrite planned;
 * 4. the plan check: each use's claim, read from the planned documents' emitted bytes and resolved over the planned metas,
 *    is built in the use's space (or the root is aborted before any write);
 * 5. one op of the root's writer (the metas, then the documents), the files scanned again, and only then each file's line
 *    and JSON object printed; a dry run (no writer) prints the plan after step 4 and writes nothing.
 */
#if FRT_WITH_DEV_TOOLS

#include <algorithm>
#include <array>
#include <filesystem>
#include <map>
#include <span>
#include <utility>

#include <cgltf.h>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/DocumentWriters.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/MountPaths.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Pipeline/Importers/ImporterUtils.h"
#include "Assets/RecordFrames.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/TextAssetIO.h"
#include "Graphics/Render/MaterialData.h"
#include "Graphics/Render/MaterialFields.h"
#include "Graphics/Render/MaterialUseReader.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/DocumentIO.h"
#include "Text/JsonWriter.h"
#include "Text/Uri.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
using graphics::EMaterialLeaf;
using reflect::CDataTree;
using reflect::CDataTreeEdit;
using reflect::HDataNode;
using unicode::ToDisplayText;

constexpr FStringLiteral Step = "texture-colorspaces";
constexpr FStringLiteral MaterialRefsStep = "material-refs";
constexpr FStringLiteral LegacyMaterialExtension = ".frtmat.yml";
constexpr FStringLiteral BaseKey = "base";
constexpr FStringLiteral SubKey = "sub";
constexpr FStringLiteral AssetKey = "$asset";
constexpr FStringLiteral ColorSpaceSetting = "ColorSpace";
constexpr FStringLiteral VariantsSetting = "Variants";
// The legacy header's version that `migrate material-refs` leaves over a canonical body (M7 decision 16).
constexpr int32 LegacyHeaderVersion = 4;
// How deep a `base:` chain is followed before it is taken for a cycle.
constexpr uint32 MaxBaseDepth = 32u;

// The slots (MaterialTextureSlots, EnsureMaterial's order) and, for each, the member of the migrations' record
// (SMaterialFields, decision 61) a recorded default holds its string in.
constexpr std::span<const SMaterialTextureSlot> Slots = MaterialTextureSlots;
constexpr FString graphics::SMaterialFields::* DefaultFields[std::size(MaterialTextureSlots)] = {
	&graphics::SMaterialFields::BaseColorTexturePath,
	&graphics::SMaterialFields::NormalTexturePath,
	&graphics::SMaterialFields::MetallicRoughnessTexturePath,
	&graphics::SMaterialFields::EmissiveTexturePath,
};
static_assert(
	MaterialTextureSlots[0].Leaf == EMaterialLeaf::AlbedoTexture
		&& MaterialTextureSlots[1].Leaf == EMaterialLeaf::NormalTexture
		&& MaterialTextureSlots[2].Leaf == EMaterialLeaf::MetallicRoughnessTexture
		&& MaterialTextureSlots[3].Leaf == EMaterialLeaf::EmissiveTexture,
	"DefaultFields follows MaterialTextureSlots");

constexpr ETextureColorSpace AllSpaces[TextureColorSpaceCount] = {
	ETextureColorSpace::Srgb, ETextureColorSpace::Linear, ETextureColorSpace::Normal
};

// The plan check's seam (SetTextureColorSpaceMismatchForTest): the texture whose claims it takes as built in another space.
FString MismatchForTest;

[[nodiscard]] FStringView SpaceName (ETextureColorSpace Space) noexcept
{
	return GetTextureColorSpaceName(Space);
}

// "Linear Normal": the `Variants` setting's text for Spaces (enum order), "" for none.
[[nodiscard]] FString JoinSpaces (std::span<const ETextureColorSpace> Spaces)
{
	FString text;
	for (const ETextureColorSpace space : Spaces)
	{
		text += text.IsEmpty() ? "" : " ";
		text += SpaceName(space);
	}
	return text;
}

[[nodiscard]] std::vector<FString> SpaceNames (std::span<const ETextureColorSpace> Spaces)
{
	std::vector<FString> names;
	for (const ETextureColorSpace space : Spaces)
	{
		names.emplace_back(SpaceName(space));
	}
	return names;
}

// The sub-id a use in Space claims of a texture whose main asset is built in Main: 0 (the main asset) or its variant's.
[[nodiscard]] uint64 GetClaimSubId (ETextureColorSpace Space, ETextureColorSpace Main) noexcept
{
	return Space == Main ? 0u : MakeSubId(TextureVariantLabel(Space));
}

// "the main asset" or "variant:Linear", as a person reads a claim.
[[nodiscard]] FString DescribeClaim (uint64 SubId)
{
	if (SubId == 0u)
	{
		return FString("the main asset");
	}
	const std::optional<ETextureColorSpace> variant = FindTextureVariantOfSubId(SubId);
	return variant.has_value()
		? FString(TextureVariantLabel(*variant))
		: FString::Format("the sub-asset ${:016x}", SubId);
}

[[nodiscard]] bool IsLegacyMaterialPath (FStringView MountPath) noexcept
{
	const FStringView leaf = GetMountPathLeaf(MountPath);
	return leaf.Len() > LegacyMaterialExtension.Len()
		&& leaf.EndsWith<ESearchCase::IgnoreCase>(LegacyMaterialExtension);
}

// A file's bytes from one unchanged version of it; nullopt when it cannot be read or changed meanwhile.
[[nodiscard]] std::optional<FString> ReadStableBytes (const std::filesystem::path& Path)
{
	FString bytes;
	const platform::EStableRead read = platform::ReadFileChunksStable(Path, [&bytes] (std::span<const uint8> Chunk)
	{
		bytes += FStringView(reinterpret_cast<const char*>(Chunk.data()), static_cast<uint32>(Chunk.size()));
	});
	return read == platform::EStableRead::Stable ? std::optional<FString>(std::move(bytes)) : std::nullopt;
}

[[nodiscard]] SAssetOpStep MakeWrite (FStringView MountPath, FStringView Text, const hash::SContentHash& Prior)
{
	SAssetOpStep step;
	step.Kind = EAssetOpStep::WriteFile;
	step.Path = FString(MountPath);
	step.Bytes.assign(Text.AsBytes().begin(), Text.AsBytes().end());
	step.Hash = hash::HashContent(Text.AsBytes());
	step.Prior = EAssetOpPrior::Holds;
	step.PriorHash = Prior;
	return step;
}

// A problem about Subject (a mount path), its File relative to the owner root when Mounts knows the mount.
[[nodiscard]] SDiagnostic MakeProblem (
	const CMountTable& Mounts,
	ESeverity Severity,
	uint32 Code,
	FStringView Subject,
	FString Message)
{
	SDiagnostic problem;
	problem.Severity = Severity;
	problem.Code = Code;
	problem.Subject = FString(Subject);
	problem.Message = std::move(Message);
	FStringView mountName;
	FStringView relative;
	if (SplitMountPath(Subject, mountName, relative))
	{
		if (const SMount* mount = Mounts.Find(mountName); mount != nullptr)
		{
			problem.File = mount->GetSourceFile(relative);
		}
	}
	return problem;
}

/**
 * Meta's `Settings.<Key>` set to Text (nullopt: removed), in canonical scalar style for its text. A key Settings holds in
 * another case is that key (the rules engine reads keys under the portable fold), set in place; a new key goes before the
 * first key the settings type declares after it, so the order is the declared one wherever the meta's was. Settings that
 * end up empty go, and SettingsVersion with them; Settings that appear take SettingsVersion 1 (§3.2). True when the meta
 * changed.
 */
bool SetMetaSetting (SAssetMeta& Meta, const SSettingsSchema& Schema, FStringView Key, std::optional<FStringView> Text)
{
	CDataTreeEdit edit;
	if (Meta.Settings.IsEmpty() || !Meta.Settings.GetRoot().IsMap())
	{
		if (!Text.has_value())
		{
			return false;
		}
		(void)edit.ResetToMap();
	}
	else
	{
		edit.Reset(Meta.Settings);
	}
	const uint32 root = edit.GetRoot();
	FString spelling(Key);
	uint32 existing = CDataTreeEdit::InvalidNode;
	for (uint32 i = 0u, count = edit.GetCount(root); i < count; ++i)
	{
		if (edit.GetKey(root, i).Equals<ESearchCase::IgnoreCase>(Key))
		{
			spelling = FString(edit.GetKey(root, i));
			existing = edit.GetValue(root, i);
			break;
		}
	}
	if (!Text.has_value())
	{
		if (!edit.IsValid(existing))
		{
			return false;
		}
		(void)edit.Remove(root, spelling);
	}
	else
	{
		if (edit.IsValid(existing) && edit.GetKind(existing) == reflect::EDataNodeKind::Scalar && !edit.IsNull(existing)
			&& edit.GetText(existing) == *Text)
		{
			return false;
		}
		// An empty plain scalar reads back as null: "" is written quoted.
		(void)edit.SetScalar(
			root, spelling, *Text,
			Text->IsEmpty() ? reflect::EScalarStyle::DoubleQuoted : reflect::EScalarStyle::Plain);
		if (!edit.IsValid(existing))
		{
			const int32 declared = FindSettingsField(Schema, Key);
			const uint32 count = edit.GetCount(root);
			uint32 at = count - 1u;
			for (uint32 i = 0u; i + 1u < count && declared >= 0; ++i)
			{
				if (FindSettingsField(Schema, edit.GetKey(root, i)) > declared)
				{
					at = i;
					break;
				}
			}
			std::vector<uint32> order;
			for (uint32 i = 0u; i < count; ++i)
			{
				if (i == at)
				{
					order.push_back(count - 1u);
				}
				if (i != count - 1u)
				{
					order.push_back(i);
				}
			}
			(void)edit.SetEntryOrder(root, order);
		}
	}
	CDataTree tree;
	if (!edit.Finish(tree))
	{
		return false;
	}
	if (tree.GetRoot().GetCount() == 0u)
	{
		Meta.Settings = CDataTree();
		Meta.SettingsVersion.reset();
	}
	else
	{
		Meta.Settings = std::move(tree);
		if (!Meta.SettingsVersion.has_value())
		{
			Meta.SettingsVersion = 1u;
		}
	}
	return true;
}

// Whether the meta sets a colour space for a target (`Targets: { Win64: { ColorSpace: ... } }`), which a per-root decision
// cannot keep consistent: such a texture is a person's.
[[nodiscard]] bool HasTargetColorSpaces (const SAssetMeta& Meta)
{
	if (Meta.Targets.IsEmpty() || !Meta.Targets.GetRoot().IsMap())
	{
		return false;
	}
	for (const reflect::SDataChild& target : Meta.Targets.GetRoot().GetChildren())
	{
		if (!target.Value.IsMap())
		{
			continue;
		}
		for (const reflect::SDataChild& setting : target.Value.GetChildren())
		{
			if (setting.Key.Equals<ESearchCase::IgnoreCase>(FStringView(ColorSpaceSetting))
				|| setting.Key.Equals<ESearchCase::IgnoreCase>(FStringView(VariantsSetting)))
			{
				return true;
			}
		}
	}
	return false;
}

// Where a use comes from: a document's field (a), a recorded default string (b) or a glTF material's slot (c, M9a decision 41).
// Only a field is ever rewritten; the other two claim by slot space and fall back to the main asset.
enum class EUseKind : uint8
{
	Field,
	Default,
	Model,
};


// One use: a texture at a slot's space, from a document's field, a recorded default or a glTF slot.
struct SUse
{
	uint32 Texture = 0u;     // Textures index
	uint32 Slot = 0u;        // Slots index
	uint32 Document = ~0u;   // a field's: Documents index; ~0u for a recorded default or glTF slot
	uint64 SubId = 0u;       // a field's: the reference's sub-id as read
	FString Label;           // how a person names it
	EUseKind Kind = EUseKind::Field;
	[[nodiscard]] bool IsField () const noexcept { return Kind == EUseKind::Field; }
	[[nodiscard]] ETextureColorSpace Space () const noexcept { return Slots[Slot].Space; }
};


// One used texture of the root.
struct STextureEntry
{
	FString MountPath;
	SGuid Guid;
	reflect::TypeId Type = reflect::InvalidTypeId;
	bool bRefused = false;
	std::vector<uint32> Uses;                                 // Uses indices
	std::array<uint32, TextureColorSpaceCount> Fields {};     // uses per space, by documents' fields
	std::array<uint32, TextureColorSpaceCount> Defaults {};   // ... by recorded defaults
	std::array<uint32, TextureColorSpaceCount> Models {};     // ... by glTF slots
	// The plan.
	FString MetaPath;
	hash::SContentHash MetaHash;
	SAssetMeta Meta;
	SAssetMeta Planned;
	STextureSpaces Current;
	ETextureColorSpace Main = ETextureColorSpace::Srgb;
	std::vector<ETextureColorSpace> Variants;
	bool bWrite = false;
	FString NewMetaText;

	[[nodiscard]] uint32 Count (ETextureColorSpace Space) const noexcept
	{
		const uint32 index = static_cast<uint32>(Space);
		return Fields[index] + Defaults[index] + Models[index];
	}
};


// One frt.Material document of the root (or a `base:` of one, read for its mask alone).
struct SDocumentEntry
{
	FString MountPath;
	SGuid Guid;
	bool bOwn = false;      // of the root's mounts: its fields are uses
	bool bLegacy = false;   // a `.frtmat.yml` at the legacy header's version 4: read, never rewritten
	bool bReadable = false;
	SDocumentRead Read;                                // Tree always; Bytes, Hash and Type for a `.frt`
	uint64 Mask = 0u;                                  // the leaves its own keys decide (ComputeMaterialPresentMask), once readable
	std::vector<std::pair<uint32, uint64>> Rewrites;   // (slot, the sub-id its field must claim)
	FString NewText;
	CDataTree NewTree;   // NewText parsed back: what the plan check reads
};


class CTextureMigration
{
public:
	explicit CTextureMigration (const SMigrateContext& InContext)
		: Context(InContext)
	{}

	// False, with Out.Error, when the step cannot run at all (no registry, recordings that do not read).
	bool Open ()
	{
		if (Context.Registry == nullptr || Context.Mounts == nullptr)
		{
			Out.Error = FString::Format("migrate {} runs over a registry, and this run has none", Step);
			return false;
		}
		const SImporterDesc* texture = FindImporter("Texture");
		Schema = texture != nullptr ? texture->GetSettings() : nullptr;
		if (Schema == nullptr)
		{
			Out.Error = FString::Format("migrate {}: frt.TextureSettings is not registered in this build", Step);
			return false;
		}
		for (const std::filesystem::path& file : Context.MaterialUseFiles)
		{
			const std::optional<FString> text = platform::ReadFileText(file);
			std::vector<graphics::SMaterialUse> uses;
			FString error;
			if (!text.has_value() || !graphics::ReadMaterialUses(text->View(), uses, error))
			{
				Out.Error = FString::Format(
					"migrate {}: --material-uses: {}: {}", Step, FString::FromPath(file, EPathStyle::Generic),
					text.has_value() ? error.View() : FStringView("cannot be read"));
				return false;
			}
			for (graphics::SMaterialUse& use : uses)
			{
				// The same use recorded by two runs is one use.
				const bool bSeen = std::any_of(
					Recorded.begin(), Recorded.end(), [&] (const graphics::SMaterialUse& Other)
				{
					return Other.DefaultHash == use.DefaultHash && Other.Guid == use.Guid
						&& Other.MaterialPath == use.MaterialPath && Other.ModelPath == use.ModelPath
						&& Other.AssimpIndex == use.AssimpIndex;
				});
				if (!bSeen)
				{
					Recorded.push_back(std::move(use));
				}
			}
		}
		return true;
	}

	[[nodiscard]] const CRegistryView& View () const { return Context.Registry->Live(); }

	[[nodiscard]] bool IsOwnMountPath (FStringView MountPath) const noexcept
	{
		const SMount* mount = Context.Mounts->Find(GetMountNameOf(MountPath));
		return mount != nullptr
			&& std::find(Context.OwnMounts.begin(), Context.OwnMounts.end(), mount->Id) != Context.OwnMounts.end();
	}

	[[nodiscard]] FStringView EngineSwitch () const noexcept
	{
		return Context.bEngine ? FStringView(" --engine") : FStringView();
	}

	// A frt.Material record: a `.frt` document of that type (the Document importer) or a legacy material.
	[[nodiscard]] bool IsMaterial (const SAssetData& Data) const noexcept
	{
		return Data.AssetType == EAssetTypeIndex::Material
			|| View().IsOfType(Data.Record, reflect::TTypeTraits<graphics::SMaterialData>::Name);
	}

	// The asset record (main asset) a GUID names, through the alias index, copied out; nullopt when the view has none.
	[[nodiscard]] std::optional<SAssetData> FindAsset (const SGuid& Guid) const
	{
		SAssetData data;
		const std::optional<SRecordId> record = Guid.IsValid() ? View().Find(SAssetId { Guid, 0u }) : std::nullopt;
		return record.has_value() && View().GetRecord(View().GetOwner(*record), data)
			? std::optional<SAssetData>(std::move(data))
			: std::nullopt;
	}

	// ---- 1. The root's refusals ----

	// False, with Out.Error (and Refused, Problems naming each file), when the root cannot be migrated yet.
	bool CheckRoot ()
	{
		SMigrationsFile ledger;
		SDiagnostic error;
		if (!ReadMigrations(Context.Root, ledger, &error))
		{
			Out.Error = FString::Format("migrate {}: {} cannot be read: {}", Step, MigrationsFile, error.Message);
			return false;
		}
		// Recorded in the file, or, in a dry run, by an earlier step of it that would record it (SMigrateContext::DryRunRecorded):
		// `migrate --all` records material-refs before this step runs, so its preview must not refuse what the run does not.
		const auto isRefs = [] (FStringView Name)
		{
			return Name.Equals<ESearchCase::IgnoreCaseAscii>(FStringView(MaterialRefsStep));
		};
		const bool bRefs = std::any_of(
			ledger.Applied.begin(), ledger.Applied.end(), [&] (const FString& Name) { return isRefs(Name.View()); })
			|| (Context.bDryRun
				&& std::any_of(
					Context.DryRunRecorded.begin(), Context.DryRunRecorded.end(),
					[&] (FStringLiteral Name) { return isRefs(Name); }));
		if (!bRefs)
		{
			Out.Error = FString::Format(
				"migrate {}: {} does not record {}: run FRT.bat assets migrate {}{} first (the materials' legacy texture "
				"references become $asset references); nothing in {} was written",
				Step, MigrationsFile, MaterialRefsStep, MaterialRefsStep, EngineSwitch(), Context.RootMountPath);
			return false;
		}

		std::vector<FString> legacy;
		View().ForEachProblem([&] (FStringView Subject, EProblemSource, const SDiagnostic& Diagnostic)
		{
			const FStringView subject = Diagnostic.Subject.IsEmpty() ? Subject : Diagnostic.Subject.View();
			if (Diagnostic.Code == Ref007 && IsOwnMountPath(subject)
				&& std::find(legacy.begin(), legacy.end(), subject) == legacy.end())
			{
				legacy.emplace_back(subject);
			}
		});
		if (!legacy.empty())
		{
			return RefuseRoot(legacy, Ref007, [&] (FStringView Path)
			{
				return FString::Format(
					"{} holds a legacy texture reference (REF007): run FRT.bat assets migrate {}{} first",
					ToDisplayText(Path), MaterialRefsStep, EngineSwitch());
			}, FString::Format(
				"{} file(s) hold legacy texture references (REF007): run FRT.bat assets migrate {}{} first",
				legacy.size(), MaterialRefsStep, EngineSwitch()));
		}

		return true;
	}

	// ---- 2. The uses ----

	// The root's frt.Material documents, in path order, each read once; a document that cannot be read is refused.
	void ReadDocuments ()
	{
		std::vector<FString> paths;
		View().ForEachFile([&] (uint32 Row)
		{
			SFileData file;
			if (!View().GetFile(Row, file) || file.Class != EFileClass::Asset || !IsOwnMountPath(file.MountPath))
			{
				return;
			}
			SAssetData data;
			if (file.Record.IsValid() && View().GetRecord(file.Record, data) && IsMaterial(data))
			{
				paths.emplace_back(file.MountPath);
			}
		});
		std::sort(
			paths.begin(), paths.end(),
			[] (const FString& A, const FString& B) { return LessPortableThenBytes(A, B); });
		for (const FString& path : paths)
		{
			(void)LoadDocument(path, true);
		}
	}

	/**
	 * The document at MountPath (its index, loading it once). bOwn: a document of the root, whose unreadable file is refused
	 * here; a `base:` of another root is read for its mask alone. A `.frtmat.yml` is read as the legacy header over a v4 body;
	 * one at an older version holds no `$asset` reference (its legacy ones are REF007's) and so no use: it is left out.
	 */
	std::optional<uint32> LoadDocument (FStringView MountPath, bool bOwn)
	{
		for (uint32 i = 0u; i < Documents.size(); ++i)
		{
			if (Documents[i].MountPath == MountPath)
			{
				return i;
			}
		}
		SDocumentEntry entry;
		entry.MountPath = FString(MountPath);
		entry.bOwn = bOwn;
		entry.bLegacy = IsLegacyMaterialPath(MountPath);
		if (const std::optional<SStoredFile> stored = FindStoredFile(View(), MountPath);
			stored.has_value() && stored->MetaState == EMetaState::Paired)
		{
			entry.Guid = stored->Guid;
		}
		SDiagnostic problem;
		if (entry.bLegacy)
		{
			const std::optional<std::filesystem::path> file = Context.Mounts->FromMountPath(MountPath);
			std::optional<FString> bytes = file.has_value() ? ReadStableBytes(*file) : std::nullopt;
			std::optional<FString> text = bytes.has_value() ? platform::DecodeTextFile(*bytes) : std::nullopt;
			if (text.has_value() && text::GetTextAssetVersionFromText(*text) != LegacyHeaderVersion)
			{
				return std::nullopt;
			}
			if (!text.has_value() || !reflect::ParseYaml(*text, entry.Read.Tree, &problem))
			{
				problem.Message = FString::Format(
					"{} cannot be read: {}", ToDisplayText(MountPath),
					text.has_value() ? problem.Message : FString("gone, changing while read, or not text"));
				problem = MakeProblem(*Context.Mounts, ESeverity::Error, 0u, MountPath, std::move(problem.Message));
			}
			else
			{
				entry.bReadable = true;
				entry.Read.Hash = hash::HashContent(bytes->View().AsBytes());
			}
		}
		else if (ReadDocumentForWrite(*Context.Mounts, MountPath, entry.Read, &problem))
		{
			entry.bReadable = true;
		}
		if (!entry.bReadable && bOwn)
		{
			problem.Severity = ESeverity::Error;
			problem.Message += ": its texture fields are uses this step cannot see, so it is left for a person";
			RefuseWith(MountPath, std::move(problem));
		}
		if (entry.bReadable)
		{
			entry.Mask = graphics::ComputeMaterialPresentMask(entry.Read.Tree.GetRoot());
		}
		Documents.push_back(std::move(entry));
		return static_cast<uint32>(Documents.size() - 1u);
	}

	/**
	 * (a) The texture fields of each document of the root's effective tree (M8 decision 27: `base:` included): per slot, the
	 * field of the first document along its `base:` chain that decides the leaf - its own key, else its base's, and so on, as
	 * the Material builder merges them over [defaults, base, document] - when that reference is non-null. A field a document
	 * inherits is a use of that document as well as of its base, since each one's material claims it at run time; its
	 * rewrite is the base's, which holds the field. A document whose chain cannot be read counts its own fields alone (a
	 * warning: its build reports the chain).
	 */
	void CollectFieldUses ()
	{
		for (uint32 index = 0u, count = static_cast<uint32>(Documents.size()); index < count; ++index)
		{
			if (!Documents[index].bOwn || !Documents[index].bReadable)
			{
				continue;
			}
			std::vector<uint32> chain;
			FString why;
			bool bModelBase = false;
			if (!GetBaseChain(Documents[index].MountPath, chain, bModelBase, why))
			{
				const FString document = Documents[index].MountPath;
				Out.Problems.push_back(MakeProblem(
					*Context.Mounts, ESeverity::Warning, 0u, document,
					FString::Format(
						"{}: {}, so the texture fields it "
						"would inherit decide no colour space (its build reports the chain)",
						ToDisplayText(document), why)));
				chain.assign(1u, index);
			}
			for (uint32 slot = 0u; slot < Slots.size(); ++slot)
			{
				const uint64 bit = graphics::GetMaterialLeafBit(Slots[slot].Leaf);
				const auto holder = std::find_if(
					chain.begin(), chain.end(),
					[&] (const uint32 Document) { return (Documents[Document].Mask & bit) != 0u; });
				if (holder != chain.end())
				{
					CollectFieldUse(index, *holder, slot);
				}
			}
		}
	}

	/**
	 * Slot of document Index's effective tree, which document Holder decides (Index itself, or a base along its chain). Only
	 * a document's own field reports a problem: an inherited one is reported by its holder's own pass, or by its own root.
	 */
	void CollectFieldUse (uint32 Index, uint32 Holder, uint32 Slot)
	{
		const bool bOwnField = Holder == Index;
		const FString document = Documents[Holder].MountPath;
		const HDataNode field = Documents[Holder].Read.Tree.GetRoot().Find(Slots[Slot].Path);
		if (!field.IsValid() || field.IsNull())
		{
			return;   // decided as no texture (a null field, or a null group)
		}
		SArchiveRef reference;
		SDiagnostic error;
		if (!reflect::ReadAssetRefNode(field, reference, &error) || reference.IsRow())
		{
			if (bOwnField)
			{
				SDiagnostic problem = MakeProblem(
					*Context.Mounts, ESeverity::Error, 0u, document,
					FString::Format(
						"{}: {} is no texture reference "
						"({}): fix it by hand",
						ToDisplayText(document), Slots[Slot].Path,
						reference.IsRow() ? FStringView("a row") : error.Message.View()));
				problem.FieldPath = FString(Slots[Slot].Path);
				problem.Line = field.GetLine();
				problem.Column = field.GetColumn();
				RefuseWith(document, std::move(problem));
			}
			return;
		}
		if (reference.IsNull())
		{
			return;
		}
		if (reference.Id.SubId != 0u && !FindTextureVariantOfSubId(reference.Id.SubId).has_value())
		{
			if (bOwnField)
			{
				SDiagnostic problem = MakeProblem(
					*Context.Mounts, ESeverity::Error, 0u, document,
					FString::Format(
						"{}: {} names {} of {}, which is no "
						"colour-space variant: settle it by hand",
						ToDisplayText(document), Slots[Slot].Path,
						reference.Sub.IsEmpty()
							? DescribeClaim(reference.Id.SubId)
							: FString::Format("the sub-asset {}", reference.Sub),
						reference.Id.Guid.ToString()));
				problem.FieldPath = FString(Slots[Slot].Path);
				problem.Line = field.GetLine();
				problem.Column = field.GetColumn();
				RefuseWith(document, std::move(problem));
			}
			return;
		}
		const std::optional<SAssetData> data = FindAsset(reference.Id.Guid);
		if (!data.has_value() || data->AssetType != EAssetTypeIndex::Texture)
		{
			// The material's own build reports a dangling or mistyped reference; no texture's space is decided by it.
			if (bOwnField)
			{
				Out.Problems.push_back(MakeProblem(
					*Context.Mounts, ESeverity::Warning, 0u, document,
					FString::Format(
						"{}: {} names {}, which is no "
						"texture of the registry: it decides no colour space",
						ToDisplayText(document), Slots[Slot].Path, reference.Id.Guid.ToString())));
			}
			return;
		}
		if (!IsOwnMountPath(data->MountPath))
		{
			++Foreign;
			return;
		}
		AddUse(
			*data, Slot, Holder, reference.Id.SubId,
			bOwnField
				? FString::Format("{} {}", document, Slots[Slot].Path)
				: FString::Format("{} {} (from its base {})", Documents[Index].MountPath, Slots[Slot].Path, document));
	}

	/**
	 * The `base:` chain of the material document at MaterialPath, as the Material builder follows it: OutChain gets the
	 * Documents indices of the document, its base, that base's base and so on, each loaded once. False, with why in OutWhy
	 * (OutChain then holds the documents read so far), when the chain cannot be read: a document that does not read, a base
	 * that is neither a material document nor a model material, an unreadable reference, a cycle, or excessive depth.
	 * A model material terminates the chain and sets bOutModelBase without adding a document.
	 */
	bool GetBaseChain (FStringView MaterialPath, std::vector<uint32>& OutChain, bool& bOutModelBase, FString& OutWhy)
	{
		OutChain.clear();
		bOutModelBase = false;
		FString path(MaterialPath);
		for (uint32 depth = 0u; depth < MaxBaseDepth; ++depth)
		{
			const std::optional<uint32> index = LoadDocument(path, IsOwnMountPath(path));
			if (!index.has_value() || !Documents[*index].bReadable)
			{
				OutWhy = FString::Format("{} cannot be read", ToDisplayText(path));
				return false;
			}
			if (std::find(OutChain.begin(), OutChain.end(), *index) != OutChain.end())
			{
				OutWhy = FString::Format("its base: chain reaches {} twice", ToDisplayText(path));
				return false;
			}
			OutChain.push_back(*index);
			const HDataNode base = Documents[*index].Read.Tree.GetRoot().FindChild(BaseKey);
			if (!base.IsValid() || base.IsNull())
			{
				return true;
			}
			SArchiveRef reference;
			SDiagnostic error;
			std::optional<SAssetData> data;
			if (reflect::ReadAssetRefNode(base, reference, &error) && !reference.IsNull() && !reference.IsRow())
			{
				if (reference.Id.SubId == 0u)
				{
					data = FindAsset(reference.Id.Guid);
				}
				else
				{
					const std::optional<SRecordId> record = View().Find(reference.Id);
					SAssetData sub;
					if (record.has_value() && record->IsSubEntry() && View().GetRecord(*record, sub) && IsMaterial(sub)
						&& View()
							.GetImporterName(View().GetOwner(*record))
							.Equals<ESearchCase::IgnoreCaseAscii>(FStringView("Model.Gltf")))
					{
						bOutModelBase = true;
						return true;
					}
				}
			}
			if (!data.has_value() || !IsMaterial(*data))
			{
				OutWhy = FString::Format("the base: of {} names no material document", ToDisplayText(path));
				return false;
			}
			path = data->MountPath;
		}
		OutWhy = FString::Format("its base: chain is deeper than {}", MaxBaseDepth);
		return false;
	}

	/**
	 * The leaves a material decides (its present mask through its `base:` chain, as the Material builder's payload holds
	 * it), or nullopt when the chain cannot be read (GetBaseChain). Why goes to OutWhy.
	 */
	std::optional<uint64> GetDecidedMask (FStringView MaterialPath, FString& OutWhy)
	{
		std::vector<uint32> chain;
		bool bModelBase = false;
		if (!GetBaseChain(MaterialPath, chain, bModelBase, OutWhy))
		{
			return std::nullopt;
		}
		uint64 mask = bModelBase ? graphics::MaterialAllLeavesMask : 0u;
		for (const uint32 document : chain)
		{
			mask |= Documents[document].Mask;
		}
		return mask;
	}

	// (b) With recordings: each use's undecided leaves with a default string, anchored, that name a texture of the root.
	void CollectDefaultUses ()
	{
		for (const graphics::SMaterialUse& use : Recorded)
		{
			uint64 decided = 0u;
			if (const std::optional<SAssetData> material = FindAsset(use.Guid);
				material.has_value() && IsMaterial(*material))
			{
				if (!IsOwnMountPath(material->MountPath))
				{
					continue;   // another root's material: its own migration, with its own recordings
				}
				FString why;
				const std::optional<uint64> mask = GetDecidedMask(material->MountPath, why);
				if (!mask.has_value())
				{
					RefuseWith(
						material->MountPath,
						MakeProblem(
							*Context.Mounts, ESeverity::Error, 0u, material->MountPath,
							FString::Format(
								"{}: {}, so the "
								"leaves it leaves to its callers' defaults are unknown: settle it by hand",
								ToDisplayText(material->MountPath), why)));
					continue;
				}
				decided = *mask;
			}
			// Missing (`-`, or a GUID no record has now): the runtime then handed out the caller's default, every leaf undecided.
			const graphics::SMaterialFields defaults = graphics::MakeRecordedDefault(use);
			const FString caller = use.IsStandalone()
				? FString("standalone")
				: FString::Format("model:{}#{}", use.ModelPath, use.AssimpIndex);
			for (uint32 slot = 0u; slot < Slots.size(); ++slot)
			{
				const FString& text = defaults.*(DefaultFields[slot]);
				if ((decided & graphics::GetMaterialLeafBit(Slots[slot].Leaf)) != 0u || text.IsEmpty())
				{
					continue;
				}
				const std::optional<FString> anchored = AnchorTextureMountPath(use.MaterialPath, text, Context.Mounts);
				const std::optional<SRecordId> texture =
					anchored.has_value() ? View().FindByPath(*anchored) : std::nullopt;
				SAssetData data;
				if (!texture.has_value() || !View().GetRecord(View().GetOwner(*texture), data)
					|| data.AssetType != EAssetTypeIndex::Texture)
				{
					continue;   // no claim at run time either (an Info line there)
				}
				if (!IsOwnMountPath(data.MountPath))
				{
					++Foreign;
					continue;
				}
				AddUse(
					data, slot, ~0u, 0u,
					FString::Format("the default recorded for {} ({}) {}", use.MaterialPath, caller, Slots[slot].Path),
					EUseKind::Default);
			}
		}
	}

	// The registry probes the URI as written before trying URI escape decoding (M9a decision 15).
	[[nodiscard]] std::optional<SAssetData> FindModelTexture (FStringView Model, FStringView Uri) const
	{
		const std::optional<FString> path = importers::ResolveRelativeReference(Model, Uri);
		const std::optional<SRecordId> record = path.has_value() ? View().FindByPath(*path) : std::nullopt;
		SAssetData data;
		if (record.has_value() && View().GetRecord(View().GetOwner(*record), data)
			&& data.AssetType == EAssetTypeIndex::Texture)
		{
			return data;
		}
		return std::nullopt;
	}

	void CollectModelSlot (
		FStringView Model,
		FStringView Label,
		uint32 Slot,
		const cgltf_texture_view& TextureView,
		bool bUsesBasisu)
	{
		if (TextureView.texture == nullptr)
		{
			return;
		}
		const cgltf_texture& gltfTexture = *TextureView.texture;
		// Assimp's Texture::Read (glTF2Asset.inl) uses the Basis Universal source when the document lists the extension
		// and the texture supplies that source, so the slot must claim that same image.
		const cgltf_image* image = bUsesBasisu && gltfTexture.has_basisu && gltfTexture.basisu_image != nullptr
			? gltfTexture.basisu_image
			: gltfTexture.image;
		if (image == nullptr || image->uri == nullptr)
		{
			return;
		}
		bool bReplaced = false;
		const FString uri = DecodeGltfJsonString(image->uri, bReplaced);
		if (uri.StartsWith<ESearchCase::IgnoreCaseAscii>("data:"))
		{
			return;
		}
		std::optional<SAssetData> texture = FindModelTexture(Model, uri);
		if (!texture.has_value())
		{
			const std::optional<FString> decoded = frt::text::DecodeUriEscapes(uri);
			if (decoded.has_value())
			{
				texture = FindModelTexture(Model, *decoded);
			}
		}
		if (!texture.has_value())
		{
			return;
		}
		if (!IsOwnMountPath(texture->MountPath))
		{
			++Foreign;
			return;
		}
		AddUse(*texture, Slot, ~0u, 0u, FString::Format("{} {} {}", Model, Label, Slots[Slot].Path), EUseKind::Model);
	}

	// (c) A model contributes the slots of the materials Assimp imports and Analyze declares (M9a decision 41).
	// A model whose glTF cannot be read or parsed is refused so the step stays unrecorded until its uses can be read.
	void CollectModelUses ()
	{
		std::vector<FString> models;
		View().ForEachFile([&] (uint32 Row)
		{
			SFileData file;
			if (View().GetFile(Row, file) && file.Record.IsValid() && IsOwnMountPath(file.MountPath)
				&& View().GetImporterName(file.Record).Equals<ESearchCase::IgnoreCaseAscii>(FStringView("Model.Gltf")))
			{
				models.emplace_back(file.MountPath);
			}
		});
		std::sort(
			models.begin(), models.end(),
			[] (const FString& A, const FString& B) { return LessPortableThenBytes(A, B); });
		ModelCount = static_cast<uint32>(models.size());
		for (const FString& model : models)
		{
			const auto path = Context.Mounts->FromMountPath(model);
			TGltfDataPtr data;
			if (path.has_value())
			{
				if (GetMountPathLeaf(model).EndsWith<ESearchCase::IgnoreCaseAscii>(".glb"))
				{
					if (const auto json = ReadGlbJsonChunk(*path); json.has_value())
					{
						data = ParseGltfJson(*json);
					}
				}
				else if (const auto json = ReadStableBytes(*path); json.has_value())
				{
					data = ParseGltfJson(json->View().AsBytes());
				}
			}
			if (!data)
			{
				RefuseWith(
					model,
					MakeProblem(
						*Context.Mounts, ESeverity::Error, 0u, model,
						FString::Format(
							"{}: its glTF cannot "
							"be read or parsed (its own Analyze reports why), so its material slots are uses this step cannot see. It is left "
							"for a person, and the step stays unrecorded until it can be read",
							ToDisplayText(model))));
				continue;
			}
			bool bUsesBasisu = false;
			for (cgltf_size i = 0; i < data->extensions_used_count; ++i)
			{
				if (FStringView(data->extensions_used[i]) == "KHR_texture_basisu")
				{
					bUsesBasisu = true;
					break;
				}
			}
			const std::vector<uint32> order = GltfAssimpMaterialOrder(*data);
			for (const uint32 index : order)
			{
				const FString label = GltfMaterialLabel(*data, index);
				if (label.IsEmpty())
				{
					continue;
				}
				const cgltf_material& material = data->materials[index];
				const cgltf_texture_view& base = material.pbr_metallic_roughness.base_color_texture;
				// The views follow MaterialTextureSlots so each use claims the same space as the built material.
				const cgltf_texture_view* views[] = {
					base.texture == nullptr && material.has_pbr_specular_glossiness
						? &material.pbr_specular_glossiness.diffuse_texture
						: &base,
					&material.normal_texture,
					&material.pbr_metallic_roughness.metallic_roughness_texture,
					&material.emissive_texture,
				};
				static_assert(sizeof(views) / sizeof(views[0]) == Slots.size());
				for (uint32 slot = 0u; slot < Slots.size(); ++slot)
				{
					CollectModelSlot(model, label, slot, *views[slot], bUsesBasisu);
				}
			}
		}
	}

	void AddUse (
		const SAssetData& Texture,
		uint32 Slot,
		uint32 Document,
		uint64 SubId,
		FString Label,
		EUseKind Kind = EUseKind::Field)
	{
		uint32 texture = 0u;
		while (texture < Textures.size() && Textures[texture].Guid != Texture.Id.Guid)
		{
			++texture;
		}
		if (texture == Textures.size())
		{
			STextureEntry& entry = Textures.emplace_back();
			entry.MountPath = Texture.MountPath;
			entry.Guid = Texture.Id.Guid;
			entry.Type = Texture.Type;
		}
		SUse& use = Uses.emplace_back();
		use.Texture = texture;
		use.Slot = Slot;
		use.Document = Document;
		use.SubId = SubId;
		use.Label = std::move(Label);
		STextureEntry& entry = Textures[texture];
		entry.Uses.push_back(static_cast<uint32>(Uses.size() - 1u));
		use.Kind = Kind;
		auto& counts = use.IsField() ? entry.Fields : (Kind == EUseKind::Default ? entry.Defaults : entry.Models);
		++counts[static_cast<uint32>(use.Space())];
	}

	// ---- 3. The decision, per texture ----

	void Decide ()
	{
		std::sort(Textures.begin(), Textures.end(), [] (const STextureEntry& A, const STextureEntry& B)
		{
			return LessPortableThenBytes(A.MountPath, B.MountPath);
		});
		// Sorting moved the entries: each use names its texture again.
		for (uint32 texture = 0u; texture < Textures.size(); ++texture)
		{
			for (const uint32 use : Textures[texture].Uses)
			{
				Uses[use].Texture = texture;
			}
		}
		for (STextureEntry& texture : Textures)
		{
			DecideTexture(texture);
		}
		for (const SUse& use : Uses)
		{
			const STextureEntry& texture = Textures[use.Texture];
			if (texture.bRefused || !use.IsField())
			{
				continue;
			}
			// A base's field that documents inherit is several uses and one field: one rewrite.
			const std::pair<uint32, uint64> rewrite(use.Slot, GetClaimSubId(use.Space(), texture.Main));
			std::vector<std::pair<uint32, uint64>>& rewrites = Documents[use.Document].Rewrites;
			if (rewrite.second != use.SubId && std::find(rewrites.begin(), rewrites.end(), rewrite) == rewrites.end())
			{
				rewrites.push_back(rewrite);
			}
		}
	}

	void DecideTexture (STextureEntry& Texture)
	{
		const std::optional<SStoredFile> stored = FindStoredFile(View(), Texture.MountPath);
		if (!stored.has_value() || stored->MetaState != EMetaState::Paired)
		{
			RefuseTexture(
				Texture, Meta001,
				FString::Format(
					"{} is used and has no meta, so it has no colour space to keep: run FRT.bat assets migrate metas{} "
					"(META001) first",
					ToDisplayText(Texture.MountPath), EngineSwitch()));
			return;
		}
		// The meta as spelled on disk (its case may differ from the source's: META006, the lifecycle's).
		Texture.MetaPath = GetMetaPath(Texture.MountPath);
		if (const std::optional<uint32> row = View().FindMetaOfSource(Texture.MountPath); row.has_value())
		{
			SFileData file;
			if (View().GetFile(*row, file))
			{
				Texture.MetaPath = FString(file.MountPath);
			}
		}
		const std::optional<std::filesystem::path> metaFile = Context.Mounts->FromMountPath(Texture.MetaPath);
		const std::optional<FString> bytes = metaFile.has_value() ? ReadStableBytes(*metaFile) : std::nullopt;
		SMetaParseResult parsed;
		if (bytes.has_value())
		{
			ParseMeta(*bytes, parsed);
		}
		if (!bytes.has_value() || parsed.State != EMetaParseState::Ok || parsed.bNewerFormat)
		{
			RefuseTexture(
				Texture, 0u,
				FString::Format(
					"{}'s meta {}: its colour space cannot be written", ToDisplayText(Texture.MountPath),
					!bytes.has_value() ? FStringView("cannot be read")
						: parsed.bNewerFormat ? FStringView("is a newer engine's")
						: FStringView("is broken (META004)")));
			return;
		}
		if (HasTargetColorSpaces(parsed.Meta))
		{
			RefuseTexture(
				Texture, 0u,
				FString::Format(
					"{}'s meta sets a colour space per target, which one decision per texture cannot keep: settle it "
					"by hand",
					ToDisplayText(Texture.MountPath)));
			return;
		}
		Texture.MetaHash = hash::HashContent(bytes->View().AsBytes());
		Texture.Meta = std::move(parsed.Meta);
		const std::optional<STextureSpaces> current = Resolve(Texture, Texture.Meta);
		if (!current.has_value())
		{
			RefuseTexture(
				Texture, 0u,
				FString::Format(
					"{} is no texture under its rules now: settle its use by hand", ToDisplayText(Texture.MountPath)));
			return;
		}
		Texture.Current = *current;

		// The main space: the effective one while some use needs it, else the most used (ties in enum order).
		Texture.Main = Texture.Current.Main;
		if (Texture.Count(Texture.Main) == 0u)
		{
			uint32 best = 0u;
			for (const ETextureColorSpace space : AllSpaces)
			{
				if (Texture.Count(space) > best)
				{
					best = Texture.Count(space);
					Texture.Main = space;
				}
			}
		}
		// The variants: the other used spaces, and any the texture has already (a person's), never the main one.
		for (const ETextureColorSpace space : AllSpaces)
		{
			const bool bHad = std::find(Texture.Current.Variants.begin(), Texture.Current.Variants.end(), space)
				!= Texture.Current.Variants.end();
			if (space != Texture.Main && (Texture.Count(space) > 0u || bHad))
			{
				Texture.Variants.push_back(space);
			}
		}

		// The meta: ColorSpace where the effective one differs; Variants where the effective list differs (a key of the
		// meta's own that the list no longer needs is removed first, and set to the list only if a rule still differs).
		Texture.Planned = Texture.Meta;
		bool bChanged = false;
		if (current->Main != Texture.Main)
		{
			bChanged |= SetMetaSetting(Texture.Planned, *Schema, ColorSpaceSetting, SpaceName(Texture.Main));
		}
		std::optional<STextureSpaces> planned = Resolve(Texture, Texture.Planned);
		const auto variantsDiffer = [&]
		{
			return !planned.has_value() || planned->Variants != Texture.Variants || !planned->VariantsError.IsEmpty();
		};
		if (variantsDiffer() && Texture.Variants.empty()
			&& SetMetaSetting(Texture.Planned, *Schema, VariantsSetting, std::nullopt))
		{
			bChanged = true;
			planned = Resolve(Texture, Texture.Planned);
		}
		if (variantsDiffer())
		{
			bChanged |= SetMetaSetting(Texture.Planned, *Schema, VariantsSetting, JoinSpaces(Texture.Variants).View());
		}
		if (!bChanged)
		{
			return;
		}
		SDiagnostic error;
		if (!EmitMeta(Texture.Planned, Texture.NewMetaText, &error))
		{
			RefuseTexture(
				Texture, 0u,
				FString::Format("{}'s meta cannot be written: {}", ToDisplayText(Texture.MetaPath), error.Message));
			return;
		}
		Texture.bWrite = Texture.NewMetaText != *bytes;
	}

	[[nodiscard]] std::optional<STextureSpaces> Resolve (const STextureEntry& Texture, const SAssetMeta& Meta) const
	{
		return ResolveTextureSpaces(Context.Registry->GetRules(), Texture.MountPath, Texture.Type, &Meta);
	}

	void RefuseTexture (STextureEntry& Texture, uint32 Code, FString Message)
	{
		Texture.bRefused = true;
		RefuseWith(
			Texture.MountPath,
			MakeProblem(*Context.Mounts, ESeverity::Error, Code, Texture.MountPath, std::move(Message)));
	}

	// ---- The documents' rewrites ----

	// Each document whose fields must claim another asset: its tree edited and emitted. False, with Out.Error, when one cannot
	// be written: a texture's meta and the fields that claim it go together or not at all.
	bool PlanDocuments ()
	{
		for (SDocumentEntry& document : Documents)
		{
			if (document.Rewrites.empty())
			{
				continue;
			}
			std::sort(document.Rewrites.begin(), document.Rewrites.end());
			if (!document.bOwn)
			{
				return Abort(
					document.MountPath,
					FString::Format(
						"{} is another repository root's document, and {} of its fields, which documents of {} "
						"inherit through base:, must claim another asset of a texture of {}",
						ToDisplayText(document.MountPath), document.Rewrites.size(), Context.RootMountPath,
						Context.RootMountPath));
			}
			if (std::find(Out.Refused.begin(), Out.Refused.end(), document.MountPath) != Out.Refused.end())
			{
				return Abort(
					document.MountPath,
					FString::Format(
						"{} is left for a person (its problem says why), and {} of its fields must claim "
						"another asset of a texture whose meta this step would write",
						ToDisplayText(document.MountPath), document.Rewrites.size()));
			}
			if (document.bLegacy)
			{
				return Abort(
					document.MountPath,
					FString::Format(
						"{} is a legacy material document, which this step does not rewrite: run FRT.bat assets "
						"migrate documents{} first",
						ToDisplayText(document.MountPath), EngineSwitch()));
			}
			if (IsNewerDocument(document.Read.Type, document.Read.Tree.GetRoot()))
			{
				return Abort(
					document.MountPath,
					FString::Format(
						"{} was written by a newer build (TYPE005), so its fields cannot be rewritten",
						ToDisplayText(document.MountPath)));
			}
			CDataTreeEdit edit(document.Read.Tree);
			for (const auto& [slot, claim] : document.Rewrites)
			{
				const uint32 reference = edit.Find(edit.GetRoot(), Slots[slot].Path);
				if (!edit.IsValid(reference) || edit.GetKind(reference) != reflect::EDataNodeKind::Map)
				{
					return Abort(
						document.MountPath,
						FString::Format(
							"{}: {} is no reference map to rewrite", ToDisplayText(document.MountPath),
							Slots[slot].Path));
				}
				if (claim == 0u)
				{
					(void)edit.Remove(reference, SubKey);
					continue;
				}
				(void)edit.SetScalar(
					reference, SubKey, TextureVariantLabel(*FindTextureVariantOfSubId(claim)),
					reflect::EScalarStyle::DoubleQuoted);
				// §4.4's order: `$asset`, then `sub`, then the rest as they were.
				std::vector<uint32> order;
				const uint32 count = edit.GetCount(reference);
				const auto indexOf = [&] (FStringView Key) { return edit.FindKeyIndex(reference, Key); };
				for (const std::optional<uint32> first : { indexOf(AssetKey), indexOf(SubKey) })
				{
					if (first.has_value())
					{
						order.push_back(*first);
					}
				}
				for (uint32 i = 0u; i < count; ++i)
				{
					if (std::find(order.begin(), order.end(), i) == order.end())
					{
						order.push_back(i);
					}
				}
				(void)edit.SetEntryOrder(reference, order);
			}
			CDataTree tree;
			SDiagnostic error;
			if (!edit.Finish(tree, &error)
				|| !reflect::EmitDocument(tree, document.Read.Type, document.NewText, &error))
			{
				return Abort(
					document.MountPath,
					FString::Format("{} cannot be written: {}", ToDisplayText(document.MountPath), error.Message));
			}
			if (const SAssetOpStep step = MakeWrite(document.MountPath, document.NewText, document.Read.Hash);
				!FitsOpJournalFrame(step))
			{
				return Abort(
					document.MountPath,
					FString::Format(
						"{} would be {} MiB written, past the {} MiB the operation journal holds in one step",
						ToDisplayText(document.MountPath), (step.Bytes.size() + (1u << 20u) - 1u) >> 20u,
						record_frames::MaxPayloadBytes >> 20u));
			}
			if (!reflect::ParseYaml(document.NewText, document.NewTree, &error))
			{
				return Abort(
					document.MountPath,
					FString::Format(
						"{}'s rewrite does not parse back: {}", ToDisplayText(document.MountPath), error.Message));
			}
		}
		return true;
	}

	// ---- 4. The plan check ----

	// Every use of a planned texture: the asset its claim names is built in its space, over the planned metas and documents.
	bool Check ()
	{
		for (STextureEntry& texture : Textures)
		{
			if (texture.bRefused)
			{
				continue;
			}
			std::optional<STextureSpaces> after = Resolve(texture, texture.Planned);
			if (!after.has_value() || !after->VariantsError.IsEmpty())
			{
				return Abort(
					texture.MountPath,
					FString::Format(
						"the plan check: {}'s planned meta gives it {}", ToDisplayText(texture.MountPath),
						after.has_value() ? after->VariantsError : FString("no texture settings")));
			}
			const bool bSeam = !MismatchForTest.IsEmpty() && MismatchForTest == texture.MountPath;
			for (const uint32 index : texture.Uses)
			{
				const SUse& use = Uses[index];
				uint64 claim = GetClaimSubId(use.Space(), after->Main);
				if (use.IsField())
				{
					const SDocumentEntry& document = Documents[use.Document];
					const CDataTree& tree = document.NewText.IsEmpty() ? document.Read.Tree : document.NewTree;
					SArchiveRef reference;
					if (!reflect::ReadAssetRefNode(tree.GetRoot().Find(Slots[use.Slot].Path), reference)
						|| reference.Id.Guid != texture.Guid)
					{
						return Abort(
							document.MountPath,
							FString::Format(
								"the plan check: {} no longer names {}", use.Label, ToDisplayText(texture.MountPath)));
					}
					claim = reference.Id.SubId;
				}
				else if (std::find(after->Variants.begin(), after->Variants.end(), use.Space())
					== after->Variants.end())
				{
					claim = 0u;   // Default strings and glTF slots fall back to the main asset when their variant is absent.
				}
				std::optional<ETextureColorSpace> built =
					claim == 0u ? std::optional<ETextureColorSpace>(after->Main) : FindTextureVariantOfSubId(claim);
				if (built.has_value() && claim != 0u
					&& std::find(after->Variants.begin(), after->Variants.end(), *built) == after->Variants.end())
				{
					built.reset();   // a variant the planned meta does not declare: the claim resolves to nothing
				}
				if (built.has_value() && bSeam)
				{
					built =
						static_cast<ETextureColorSpace>((static_cast<uint32>(*built) + 1u) % TextureColorSpaceCount);
				}
				if (built != use.Space())
				{
					return Abort(
						texture.MountPath,
						FString::Format(
							"the plan check: {} claims {} of {}, which would be built {}, not {}", use.Label,
							DescribeClaim(claim), ToDisplayText(texture.MountPath),
							built.has_value()
								? FString::Format("as {}", SpaceName(*built))
								: FString("in no space (it would not exist)"),
							SpaceName(use.Space())));
				}
			}
		}
		return true;
	}

	// ---- 5. The write, and the report ----

	bool Write ()
	{
		std::vector<FString> planned;
		std::vector<FString> touched;
		SAssetOp op;
		for (const STextureEntry& texture : Textures)
		{
			if (!texture.bRefused && texture.bWrite)
			{
				op.Steps.push_back(MakeWrite(texture.MetaPath, texture.NewMetaText, texture.MetaHash));
				planned.push_back(texture.MountPath);
				touched.push_back(texture.MountPath);
				touched.push_back(texture.MetaPath);
			}
		}
		for (const SDocumentEntry& document : Documents)
		{
			if (!document.NewText.IsEmpty())
			{
				op.Steps.push_back(MakeWrite(document.MountPath, document.NewText, document.Read.Hash));
				planned.push_back(document.MountPath);
				touched.push_back(document.MountPath);
			}
		}
		Out.Changed = static_cast<uint32>(op.Steps.size());
		if (op.Steps.empty() || Context.bDryRun)
		{
			return true;
		}
		if (Context.Writer == nullptr)
		{
			Out.Error = FString::Format(
				"migrate {}: no writer for {} (a read-only run cannot migrate)", Step, Context.RootMountPath);
			Out.Changed = 0u;
			return false;
		}
		op.Id = SGuid::NewRandom();
		op.Verb = FString("migrate texture-colorspaces");
		SAssetCommandResult result = RunAssetOp(*Context.Writer, std::move(op));
		Out.Problems.insert(Out.Problems.end(), result.Problems.begin(), result.Problems.end());
		if (!result.IsOk())
		{
			for (const FString& path : planned)
			{
				Refuse(path);
			}
			Out.Changed = 0u;
		}
		if (result.IsOk() || result.Report.bChangedDisk)
		{
			(void)Context.Registry->ScanPathsSynchronous(touched);
		}
		return result.IsOk();
	}

	void Report () const
	{
		const FStringView verb = Context.bDryRun ? FStringView("would write") : FStringView("wrote");
		uint32 metas = 0u;
		uint32 documents = 0u;
		uint32 settled = 0u;
		for (const STextureEntry& texture : Textures)
		{
			if (texture.bRefused)
			{
				continue;
			}
			if (!texture.bWrite)
			{
				++settled;
				continue;
			}
			++metas;
			FString uses;
			for (const ETextureColorSpace space : AllSpaces)
			{
				const uint32 index = static_cast<uint32>(space);
				if (texture.Count(space) > 0u)
				{
					uses += uses.IsEmpty() ? "" : "; ";
					uses += FString::Format(
						"{} by {} field(s), {} default(s) and {} glTF slot(s)", SpaceName(space), texture.Fields[index],
						texture.Defaults[index], texture.Models[index]);
				}
			}
			Print(FString::Format(
				"  {}  {} (ColorSpace {} -> {}{}; used as {})", verb, ToDisplayText(texture.MetaPath),
				SpaceName(texture.Current.Main), SpaceName(texture.Main),
				texture.Variants.empty() ? FString() : FString::Format(", Variants: {}", JoinSpaces(texture.Variants)),
				uses));
			const std::vector<FString> variants = SpaceNames(texture.Variants);
			PrintJson(json::CJsonObject()
				.AddString("kind", "texture")
				.AddString("step", Step)
				.AddString("path", texture.MountPath)
				.AddString("meta", texture.MetaPath)
				.AddString("from", SpaceName(texture.Current.Main))
				.AddString("colorSpace", SpaceName(texture.Main))
				.AddStringArray("variants", variants)
				.AddBool("dryRun", Context.bDryRun));
		}
		for (const SDocumentEntry& document : Documents)
		{
			if (document.NewText.IsEmpty())
			{
				continue;
			}
			++documents;
			FString fields;
			std::vector<FString> names;
			for (const auto& [slot, claim] : document.Rewrites)
			{
				fields += fields.IsEmpty() ? "" : ", ";
				fields += FString::Format("{} claims {}", Slots[slot].Path, DescribeClaim(claim));
				names.emplace_back(Slots[slot].Path);
			}
			Print(FString::Format("  {}  {} ({})", verb, ToDisplayText(document.MountPath), fields));
			PrintJson(json::CJsonObject()
				.AddString("kind", "document")
				.AddString("step", Step)
				.AddString("path", document.MountPath)
				.AddStringArray("fields", names)
				.AddBool("dryRun", Context.bDryRun));
		}
		Print(FString::Format(
			"  {} used texture(s): {} meta(s) and {} document(s) {}, {} already as their uses need{}", Textures.size(),
			metas, documents, Context.bDryRun ? FStringView("to write") : FStringView("written"), settled,
			Foreign == 0u
				? FString()
				: FString::Format("; {} use(s) of other roots' textures left to those roots", Foreign)));
	}

	// The scope, printed before anything else of the step.
	void PrintScope () const
	{
		uint32 own = 0u;
		for (const SDocumentEntry& document : Documents)
		{
			own += document.bOwn ? 1u : 0u;
		}
		Print(
			Context.MaterialUseFiles.empty()
				? FString::Format(
					"  uses from {} material document(s) and the material slots of {} glTF model(s) (no --material-uses: no recorded default)",
					own, ModelCount)
				: FString::Format(
					"  uses from {} material document(s) and the material slots of {} glTF model(s) and the {} use(s) recorded in {} file(s) (--material-uses)",
					own, ModelCount, Recorded.size(), Context.MaterialUseFiles.size()));
	}

	void Print (FStringView Line) const
	{
		if (Context.Output != nullptr)
		{
			Context.Output->Print(Line);
		}
	}

	void PrintJson (const json::CJsonObject& Object) const
	{
		if (Context.Output != nullptr)
		{
			Context.Output->PrintJson(Object);
		}
	}

	void Refuse (FStringView MountPath)
	{
		if (std::find(Out.Refused.begin(), Out.Refused.end(), MountPath) == Out.Refused.end())
		{
			Out.Refused.emplace_back(MountPath);
		}
	}

	void RefuseWith (FStringView MountPath, SDiagnostic Problem)
	{
		Out.Problems.push_back(std::move(Problem));
		Refuse(MountPath);
	}

	// The whole root refused before anything is planned: each of Paths named, with its problem, and why in Out.Error.
	template <typename FMessage>
	bool RefuseRoot (std::span<const FString> Paths, uint32 Code, FMessage&& Message, FString Why)
	{
		for (const FString& path : Paths)
		{
			RefuseWith(path, MakeProblem(*Context.Mounts, ESeverity::Error, Code, path, Message(path)));
		}
		Out.Error = FString::Format("migrate {}: {}; nothing in {} was written", Step, Why, Context.RootMountPath);
		return false;
	}

	// The plan cannot be carried out as one: the root is aborted before anything is written.
	bool Abort (FStringView Subject, FString Why)
	{
		Out.Error = FString::Format(
			"{}; nothing in {} was written (settle it by hand, then run FRT.bat assets migrate {}{} again)", Why,
			Context.RootMountPath, Step, EngineSwitch());
		(void)Subject;
		return false;
	}

	SMigrateResult Finish ()
	{
		Out.bComplete = Out.Refused.empty() && Out.Error.IsEmpty();
		if (!Out.Error.IsEmpty())
		{
			Out.Changed = 0u;
		}
		return std::move(Out);
	}

	const SMigrateContext& Context;
	const SSettingsSchema* Schema = nullptr;
	SMigrateResult Out;
	std::vector<graphics::SMaterialUse> Recorded;
	std::vector<SDocumentEntry> Documents;
	std::vector<STextureEntry> Textures;
	std::vector<SUse> Uses;
	uint32 ModelCount = 0u;   // the root's Model.Gltf records checked for slot uses (c)
	uint32 Foreign = 0u;      // uses of textures of other roots
};
}


SMigrateResult MigrateTextureColorSpaces (const SMigrateContext& Context)
{
	CTextureMigration migration(Context);
	if (!migration.Open() || !migration.CheckRoot())
	{
		return migration.Finish();
	}
	migration.ReadDocuments();
	migration.CollectFieldUses();
	migration.CollectDefaultUses();
	migration.CollectModelUses();
	migration.PrintScope();
	migration.Decide();
	if (!migration.PlanDocuments() || !migration.Check() || !migration.Write())
	{
		return migration.Finish();
	}
	migration.Report();
	return migration.Finish();
}

void SetTextureColorSpaceMismatchForTest (FStringView TextureMountPath)
{
	MismatchForTest = FString(TextureMountPath);
}
}

#endif
