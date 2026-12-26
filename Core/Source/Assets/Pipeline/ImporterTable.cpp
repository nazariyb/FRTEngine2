#include "Assets/Pipeline/ImporterTable.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <memory>
#include <new>
#include <type_traits>
#include <vector>

#include "Asserts.h"
#include "Assets/AssetTypes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Types/TextureTypes.h"
#include "Platform/ModuleImage.h"
#include "Hash/StableHash.h"
#include "Log/Log.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"


/**
 * The importers' settings types (§7.5; M5 decision 8): plain reflected structs of role ImporterSettings, registered as
 * Core types after every other one (RegisterImporterSettingsTypes). Field order, names, defaults and enum entry names are
 * M3's settings tables; frt.CsvTableSettings is new with DataTable.Csv (M5 decision 7), and its four fields are
 * Analyze-relevant: they decide how the CSV is read and which row type gathers it.
 *
 * frt.GltfSettings since M9a (decision 11): every field is Analyze-relevant, so a rule or meta edit of Hierarchy, Tangents
 * or ScaleFactor changes the record's AnalyzeStamp, re-analyzes the file (a JSON parse) and reaches the catalog's
 * InputsOf, and the build service may take the steps of a Model.Gltf record on its main-thread fast path
 * (SSettingsSchema::bAllAnalyzeRelevant) instead of reading and hashing the source on a worker per step. Model.Gltf's
 * AnalyzeVersion is new with them and with Analyze's reserved labels (decisions 9, 10: mesh:#flat and material:#default,
 * declared first), again with the NoBuild flag (decision 10), with the record's Hard edges to what the model imports
 * (decision 21; the G1 amendment) and with both spellings of a URI whose escapes decode to another path declared as
 * companions (the cross-piece review's G1-2), and its Translate step is keyed by the Translate:Model.Gltf row (decision 12;
 * ImporterRows below).
 *
 * frt.TextureSettings since M8 (decisions 21, 25, 26): ColorSpace is the one colour-space enum (assets::ETextureColorSpace,
 * Assets/Types/TextureTypes.h, still reflected as frt.TextureColorSpace with its entry names), every field is
 * Analyze-relevant - so a rule or meta edit of any of them changes the record's AnalyzeStamp, re-analyzes the file (a
 * header prefix read) and reaches the catalog's InputsOf, and the build service may take a texture step's main-thread
 * fast path (SSettingsSchema::bAllAnalyzeRelevant) - and Variants is appended: the space-separated colour spaces the
 * file is also built in, each a `variant:<Space>` sub-asset (ParseTextureVariants).
 *
 * frt.BlenderSettings since M9c (decision 31): Model.Blender's settings derive from Model.Gltf's (§7.12 "Settings"), its
 * base frt.GltfSettings by name (meta::Base: a single non-virtual base), so the schema lays out the three inherited fields
 * first, at frt.GltfSettings' indices (BuildSchema), and a rule's or preset's field index means the same field in both
 * tables. It adds Scene (empty: the file's active scene), Collection (empty: the whole scene), ApplyModifiers and
 * IncludeHidden, which the export script maps to the exporter's arguments (decision 21). Every field is Analyze-relevant:
 * they change the labels. It is registered last of Core's types, so no TypeId moves.
 */
namespace frt::assets::importer_settings
{
enum class ETextureMips : uint8
{
	Box,
	None
};

enum class ETextureCompression : uint8
{
	None
};

enum class EGltfHierarchy : uint8
{
	Flatten,
	Preserve
};

enum class EGltfTangents : uint8
{
	Generate,
	Import
};


struct STextureSettings
{
	ETextureColorSpace ColorSpace = ETextureColorSpace::Srgb;
	ETextureMips Mips = ETextureMips::Box;
	ETextureCompression Compression = ETextureCompression::None;
	int64 MaxSize = 0;   // 0: the source's size
	FString Variants;    // space-separated colour spaces besides ColorSpace (M8 decision 26); empty: none
};


struct SGltfSettings
{
	EGltfHierarchy Hierarchy = EGltfHierarchy::Flatten;
	EGltfTangents Tangents = EGltfTangents::Generate;
	double ScaleFactor = 1.0;
};


// Model.Blender's (M9c decision 31): Model.Gltf's, and how Blender exports the file.
struct SBlenderSettings : SGltfSettings
{
	FString Scene;                // the scene exported; empty: the file's active scene
	FString Collection;           // the collection exported; empty: the whole scene
	bool ApplyModifiers = true;   // modifiers applied to the exported meshes
	bool IncludeHidden = false;   // hidden objects exported too
};


// How DataTable.Csv reads a CSV table (§3.6): one character each for the delimiter and the decimal separator ('.' or
// ','), the key column's name (empty: the first column), and the row type (a reflected TableRow type's name).
struct SCsvTableSettings
{
	FString Delimiter = FString(",");
	FString DecimalSeparator = FString(".");
	FString KeyColumn;
	FString RowType;
};
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::ETextureColorSpace,
	FRT_ENUM_ENTRY(frt::assets::ETextureColorSpace, Srgb),
	FRT_ENUM_ENTRY(frt::assets::ETextureColorSpace, Linear),
	FRT_ENUM_ENTRY(frt::assets::ETextureColorSpace, Normal));
FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::importer_settings::ETextureMips,
	FRT_ENUM_ENTRY(frt::assets::importer_settings::ETextureMips, Box),
	FRT_ENUM_ENTRY(frt::assets::importer_settings::ETextureMips, None));
FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::importer_settings::ETextureCompression,
	FRT_ENUM_ENTRY(frt::assets::importer_settings::ETextureCompression, None));
FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::importer_settings::EGltfHierarchy,
	FRT_ENUM_ENTRY(frt::assets::importer_settings::EGltfHierarchy, Flatten),
	FRT_ENUM_ENTRY(frt::assets::importer_settings::EGltfHierarchy, Preserve));
FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::importer_settings::EGltfTangents,
	FRT_ENUM_ENTRY(frt::assets::importer_settings::EGltfTangents, Generate),
	FRT_ENUM_ENTRY(frt::assets::importer_settings::EGltfTangents, Import));

FRT_DECLARE_TYPE(frt::assets::ETextureColorSpace, "frt.TextureColorSpace");
FRT_DECLARE_TYPE(frt::assets::importer_settings::ETextureMips, "frt.TextureMips");
FRT_DECLARE_TYPE(frt::assets::importer_settings::ETextureCompression, "frt.TextureCompression");
FRT_DECLARE_TYPE(frt::assets::importer_settings::EGltfHierarchy, "frt.GltfHierarchy");
FRT_DECLARE_TYPE(frt::assets::importer_settings::EGltfTangents, "frt.GltfTangents");
FRT_DECLARE_TYPE(frt::assets::importer_settings::STextureSettings, "frt.TextureSettings");
FRT_DECLARE_TYPE(frt::assets::importer_settings::SGltfSettings, "frt.GltfSettings");
FRT_DECLARE_TYPE(frt::assets::importer_settings::SCsvTableSettings, "frt.CsvTableSettings");
FRT_DECLARE_TYPE(frt::assets::importer_settings::SBlenderSettings, "frt.BlenderSettings");

FRT_REFLECT_STRUCT(frt::assets::importer_settings::STextureSettings, meta::ImporterSettings)
	FRT_FIELD(ColorSpace, meta::AnalyzeRelevant)
	FRT_FIELD(Mips, meta::AnalyzeRelevant)
	FRT_FIELD(Compression, meta::AnalyzeRelevant)
	FRT_FIELD(MaxSize, meta::AnalyzeRelevant)
	FRT_FIELD(Variants, meta::AnalyzeRelevant)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::assets::importer_settings::SGltfSettings, meta::ImporterSettings)
	FRT_FIELD(Hierarchy, meta::AnalyzeRelevant)
	FRT_FIELD(Tangents, meta::AnalyzeRelevant)
	FRT_FIELD(ScaleFactor, meta::AnalyzeRelevant)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::assets::importer_settings::SCsvTableSettings, meta::ImporterSettings)
	FRT_FIELD(Delimiter, meta::AnalyzeRelevant)
	FRT_FIELD(DecimalSeparator, meta::AnalyzeRelevant)
	FRT_FIELD(KeyColumn, meta::AnalyzeRelevant)
	FRT_FIELD(RowType, meta::AnalyzeRelevant)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	frt::assets::importer_settings::SBlenderSettings,
	meta::ImporterSettings,
	meta::Base<frt::assets::importer_settings::SGltfSettings>())
	FRT_FIELD(Scene, meta::AnalyzeRelevant)
	FRT_FIELD(Collection, meta::AnalyzeRelevant)
	FRT_FIELD(ApplyModifiers, meta::AnalyzeRelevant)
	FRT_FIELD(IncludeHidden, meta::AnalyzeRelevant)
FRT_REFLECT_END()


namespace frt::assets
{
namespace
{
// Reaching it during constant evaluation is the compile error: an AnalyzeVersion below that is not 32 hex
// digits, or is all zero.
inline void InvalidAnalyzeVersion () noexcept {}

consteval uint8 HexDigitValue (char C) noexcept
{
	if (C >= '0' && C <= '9')
	{
		return static_cast<uint8>(C - '0');
	}
	if (C >= 'a' && C <= 'f')
	{
		return static_cast<uint8>(C - 'a' + 10);
	}
	InvalidAnalyzeVersion();
	return 0u;
}

// 32 lowercase hex digits, as `FRT.bat assets newguid` prints them.
consteval SGuid VersionGuid (FStringLiteral Text) noexcept
{
	SGuid guid;
	if (Text.Len() != SGuid::TextLength)
	{
		InvalidAnalyzeVersion();
		return guid;
	}
	for (uint32 i = 0u; i < SGuid::Size; ++i)
	{
		guid.Bytes[i] = static_cast<uint8>(
			HexDigitValue(Text.GetData()[2u * i]) << 4u | HexDigitValue(Text.GetData()[2u * i + 1u]));
	}
	if (!guid.IsValid())
	{
		InvalidAnalyzeVersion();
	}
	return guid;
}


// ---- Importers ----

constexpr FStringLiteral TextureExtensions[] = { ".png", ".jpg", ".jpeg", ".tga", ".bmp" };
constexpr FStringLiteral GltfExtensions[] = { ".gltf", ".glb" };
constexpr FStringLiteral MaterialLegacyExtensions[] = { ".frtmat.yml" };
constexpr FStringLiteral InputLegacyExtensions[] = { ".frtinputmap", ".frtinputaction" };
constexpr FStringLiteral DocumentExtensions[] = { ".frt" };
constexpr FStringLiteral PsdExtensions[] = { ".psd" };
constexpr FStringLiteral KritaExtensions[] = { ".kra", ".ora" };
constexpr FStringLiteral BlenderExtensions[] = { ".blend" };

constexpr FStringLiteral TextureSettings = "frt.TextureSettings";
constexpr FStringLiteral GltfSettings = "frt.GltfSettings";
constexpr FStringLiteral CsvTableSettings = "frt.CsvTableSettings";
constexpr FStringLiteral BlenderSettings = "frt.BlenderSettings";
static_assert(
	FStringView(TextureSettings) == FStringView(reflect::TTypeTraits<importer_settings::STextureSettings>::Name));
static_assert(FStringView(GltfSettings) == FStringView(reflect::TTypeTraits<importer_settings::SGltfSettings>::Name));
static_assert(
	FStringView(CsvTableSettings) == FStringView(reflect::TTypeTraits<importer_settings::SCsvTableSettings>::Name));
static_assert(
	FStringView(BlenderSettings) == FStringView(reflect::TTypeTraits<importer_settings::SBlenderSettings>::Name));
static_assert(
	std::is_base_of_v<importer_settings::SGltfSettings, importer_settings::SBlenderSettings>,
	"Model.Blender's settings derive from Model.Gltf's (M9c decision 31); BuildSettingsStore checks the schema's prefix");

// Available ones first (§7.11, M3; Document and DataTable.Csv M5; Texture.Psd, Texture.Krita and Model.Blender M9c), then any
// v1 importer a later milestone implements (none since M9c). DataTable.Csv claims nothing: CSV is a table only where a rule or
// a meta's Importer: says so (§3.5.3, §3.6). Document's main type comes from the document's $type (its row says
// frt.Unknown, which the importer replaces: DocumentImporter.h). MainType is an
// asset type (EAssetTypeIndex, fixed for Core's types); the record's reflected type is that asset type's own
// (GetReflectedTypeOf, which resolves to core_types for every Core asset type but frt.DataAsset).
constexpr SImporterDesc Importers[] = {
	{
		"Texture", TextureExtensions, VersionGuid("99f8af0eb39542119d481c8a22ad29f5"), EAssetTypeIndex::Texture,
		TextureSettings, true
	},
	{
		"Model.Gltf", GltfExtensions, VersionGuid("02a3d75ba6dc45959e787747ffbe5f56"), EAssetTypeIndex::Model,
		GltfSettings, true
	},
	{
		"Material.Legacy", MaterialLegacyExtensions, VersionGuid("cab1f5e01864459ebad2bf6a511b0a38"),
		EAssetTypeIndex::Material, {}, true
	},
	{
		"Input.Legacy", InputLegacyExtensions, VersionGuid("0299491ea5284da1bfa6b0dd9f1932d4"),
		EAssetTypeIndex::InputActionMap, {}, true
	},
	{ "Raw", {}, VersionGuid("6c57da72c3fa4affbf0b88647adac4ca"), EAssetTypeIndex::Raw, {}, true },
	{
		"Document", DocumentExtensions, VersionGuid("3966b195a6fd41618a43ff09d91c5e73"), EAssetTypeIndex::Unknown, {},
		true
	},
	{
		"DataTable.Csv", {}, VersionGuid("4630b304c9eb4939a869b6556789f1ad"), EAssetTypeIndex::DataTable,
		CsvTableSettings, true
	},

	{
		"Texture.Psd", PsdExtensions, VersionGuid("d4a7a5ac819d4b1792a7dae803f84c90"), EAssetTypeIndex::Texture,
		TextureSettings, true
	},

	{
		"Texture.Krita", KritaExtensions, VersionGuid("2cd46a83a72b4462ad99763fb8c220dc"), EAssetTypeIndex::Texture,
		TextureSettings, true
	},

	{
		"Model.Blender", BlenderExtensions, VersionGuid("9f5bf486b32142f5a4f2dcad1ea48340"), EAssetTypeIndex::Model,
		BlenderSettings, true
	},
};

// The rows' columns beyond SImporterDesc (ImporterTable.h's SImporterTableRow), row for row in Importers' order: a Translate
// step's builder name (M9a decision 12) and the external tool its Translate runs (M9c decision 51).
constexpr SImporterTableRow ImporterRows[] = {
	{ "Texture", {}, {} },
	{ "Model.Gltf", "Translate:Model.Gltf", {} },
	{ "Material.Legacy", {}, {} },
	{ "Input.Legacy", {}, {} },
	{ "Raw", {}, {} },
	{ "Document", {}, {} },
	{ "DataTable.Csv", "Translate:DataTable.Csv", {} },

	{ "Texture.Psd", {}, {} },

	{ "Texture.Krita", "Translate:Texture.Krita", {} },

	{ "Model.Blender", "Translate:Model.Blender", "Blender" },
};

consteval bool AreImporterRowsAligned () noexcept
{
	if (std::size(ImporterRows) != std::size(Importers))
	{
		return false;
	}
	for (size_t i = 0u; i < std::size(Importers); ++i)
	{
		if (FStringView(ImporterRows[i].Importer) != FStringView(Importers[i].Name))
		{
			return false;
		}
	}
	return true;
}
static_assert(AreImporterRowsAligned(), "ImporterRows names Importers' rows in their order");


// Extensions whose main type differs from their importer's MainType.
struct SExtensionType
{
	FStringLiteral Extension;
	EAssetTypeIndex Type;
};


constexpr SExtensionType ExtensionTypes[] = {
	{ ".frtinputmap", EAssetTypeIndex::InputActionMap },
	{ ".frtinputaction", EAssetTypeIndex::InputAction },
};

// The longest of Extensions that FileName ends with (portable fold), with something before it; or -1.
int32 FindClaimedExtension (std::span<const FStringLiteral> Extensions, FStringView FileName) noexcept
{
	int32 best = -1;
	for (uint32 i = 0u; i < Extensions.size(); ++i)
	{
		FStringView stem = FileName;
		if (stem.RemoveFromEnd<ESearchCase::IgnoreCase>(Extensions[i]) && !stem.IsEmpty() && !stem.EndsWith('/')
			&& (best < 0 || Extensions[i].Len() > Extensions[static_cast<uint32>(best)].Len()))
		{
			best = static_cast<int32>(i);
		}
	}
	return best;
}


// ---- Game importers (M6 decision 2) ----


/**
 * The game's importers, appended after Core's rows: fixed storage, published by an atomic count so the lookups above read
 * it on any thread without a lock. Registrations (a module's load) and releases (its barrier) run on the main thread when
 * no worker analyzes - before a host starts its registry, or after the barrier drained the pool - so a release, which
 * compacts the array, never races a reader.
 */
struct SGameImporterEntry
{
	std::atomic<const IAssetImporter*> Importer { nullptr };
	platform::SModuleImage Image;   // main thread only
	FString ModuleName;             // main thread only
};


constexpr uint32 GameImporterCapacity = 32u;
SGameImporterEntry GameImporters[GameImporterCapacity];
std::atomic<uint32> GameImporterCount { 0u };


// ---- Settings schemas (GetSettings) ----


// Every settings type's schema, derived from the type registry once, by RegisterImporterSettingsTypes on the main thread,
// and never changed or freed afterwards (Core's types are never released; the store is leaked on purpose, so no reader
// on a worker races its teardown at exit). Fields and EnumValues are separate allocations the schemas' spans point into.
struct SSettingsStore
{
	std::vector<SSettingsSchema> Schemas;
	std::vector<std::vector<SSettingsField>> Fields;
	std::vector<std::vector<FStringView>> EnumValues;
	FString ImporterName;   // SetSettingsTypeForTest's store: what its schema's Name views
};


std::atomic<const SSettingsStore*> PublishedSettings { nullptr };
// SetSettingsTypeForTest's store: one test settings type's schema, replaced and freed on the main thread while nothing
// reads settings.
std::atomic<const SSettingsStore*> TestSettings { nullptr };

const SSettingsSchema* FindSchema (const std::atomic<const SSettingsStore*>& Published, FStringView TypeName) noexcept
{
	const SSettingsStore* store = Published.load(std::memory_order_acquire);
	if (store == nullptr)
	{
		return nullptr;
	}
	for (const SSettingsSchema& schema : store->Schemas)
	{
		if (schema.TypeName == TypeName)
		{
			return &schema;
		}
	}
	return nullptr;
}

// A settings type the rules engine cannot read is a bug in Core's declarations, fatal in every build: without it every
// importer of the type would silently have no settings, and the rules semantics hash would change with it.
[[noreturn]] void FailSettingsType (FStringView TypeName, FStringView Why)
{
	const FString message =
		FString::Format("FATAL: the importer settings type {} cannot be read by the rules engine: {}\n", TypeName, Why);
	std::fputs(message.CStr(), stderr);
	std::fflush(stderr);
	frt_assert(false);
	std::abort();
}

// The value of an integer field of Kind (any integer kind but UInt64) at Address, widened.
int64 ReadInteger (reflect::EKind Kind, const void* Address) noexcept
{
	switch (Kind)
	{
		case reflect::EKind::Int8: return *static_cast<const int8*>(Address);
		case reflect::EKind::Int16: return *static_cast<const int16*>(Address);
		case reflect::EKind::Int32: return *static_cast<const int32*>(Address);
		case reflect::EKind::UInt8: return *static_cast<const uint8*>(Address);
		case reflect::EKind::UInt16: return *static_cast<const uint16*>(Address);
		case reflect::EKind::UInt32: return *static_cast<const uint32*>(Address);
		default: return *static_cast<const int64*>(Address);
	}
}

// The enum value at Address (an enum of UnderlyingSize bytes), sign-extended when the enum is signed.
int64 ReadEnumValue (const reflect::STypeInfo& Enum, const void* Address) noexcept
{
	switch (Enum.EnumUnderlyingSize)
	{
		case 1u: return Enum.bEnumSigned ? *static_cast<const int8*>(Address) : *static_cast<const uint8*>(Address);
		case 2u: return Enum.bEnumSigned ? *static_cast<const int16*>(Address) : *static_cast<const uint16*>(Address);
		case 4u: return Enum.bEnumSigned ? *static_cast<const int32*>(Address) : *static_cast<const uint32*>(Address);
		default: return *static_cast<const int64*>(Address);
	}
}

// How the rules engine reads and writes a setting of Kind (FormatSettingDefault decides which kinds a setting can have).
ETagType GetSettingKind (reflect::EKind Kind) noexcept
{
	switch (Kind)
	{
		case reflect::EKind::Enum: return ETagType::Enum;
		case reflect::EKind::Bool: return ETagType::Bool;
		case reflect::EKind::Float:
		case reflect::EKind::Double: return ETagType::Double;
		case reflect::EKind::String: return ETagType::String;
		default: return ETagType::Int64;
	}
}

/**
 * One settings field of the default instance Object: its kind, its default as rule-file text (FormatSettingDefault) and
 * an Enum's entry names and enum type (whose entries' former names the rules engine reads too). False for a kind no
 * setting can have.
 */
bool DescribeSettingsField (
	const reflect::CTypeRegistry& Registry,
	const reflect::SFieldInfo& Field,
	const uint8* Object,
	SSettingsField& Out,
	std::vector<FStringView>& OutEnumValues)
{
	const reflect::STypeInfo* type = Registry.Get(Field.Type);
	if (type == nullptr)
	{
		return false;
	}
	std::optional<FString> text = FormatSettingDefault(*type, Object + Field.Offset);
	if (!text.has_value())
	{
		return false;
	}
	Out.Name = Field.Name;
	Out.Kind = GetSettingKind(type->Kind);
	Out.Default = std::move(*text);
	Out.bAnalyzeRelevant = reflect::HasAnyFlags(Field.Flags, reflect::EFieldFlags::AnalyzeRelevant);
	if (type->Kind == reflect::EKind::Enum)
	{
		Out.EnumType = type->Id;
		for (const reflect::SEnumEntryInfo& entry : type->EnumEntries)
		{
			OutEnumValues.push_back(entry.Name);
		}
	}
	return true;
}

/**
 * The registered type TypeName's chain of struct levels, its outermost base first and the type itself last: a derived
 * settings type's base by its descriptor's BaseName (the registry resolves Base only when it finalizes, and the schemas are
 * built before that). Fatal when a level is not a registered struct of role ImporterSettings.
 */
std::vector<const reflect::STypeInfo*> GetSettingsLevels (const reflect::CTypeRegistry& Registry, FStringView TypeName)
{
	std::vector<const reflect::STypeInfo*> levels;
	for (FStringView name = TypeName; !name.IsEmpty() && levels.size() <= reflect::CTypeRegistry::MaxTypes;)
	{
		const reflect::STypeInfo* info = Registry.Get(Registry.Find(name).Type);
		if (info == nullptr || !info->bBound || info->bRefused || info->Desc == nullptr
			|| info->Desc->Construct == nullptr || info->Role != reflect::ETypeRole::ImporterSettings
			|| info->Kind != reflect::EKind::Struct)
		{
			FailSettingsType(
				TypeName,
				name == TypeName
					? FStringView("it is not registered as a constructible struct of role ImporterSettings")
					: FString::Format(
						"its base {} is not registered as a constructible struct of role ImporterSettings", name)
						.View());
		}
		levels.push_back(info);
		name = info->Desc->BaseName;
	}
	std::reverse(levels.begin(), levels.end());
	return levels;
}

/**
 * The schema of the settings type TypeName into Store (its fields and enum names appended there; spans set by the
 * caller): the registry's fields - a base's first, at the indices they have in the base's own schema (M9c decision 31),
 * then each level's in declaration order - with defaults read from an instance its descriptor constructs and destroys
 * here (zeroed first, as the registry builds its own: settings types hold numbers, enums and FStrings, which use the CRT
 * heap). A single non-virtual base lies at offset 0, so a base's field offsets hold in the derived instance. Fatal when
 * the type is not registered or holds a field no setting can be.
 */
void BuildSchema (FStringView TypeName, FStringView ImporterName, SSettingsStore& Store)
{
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	const std::vector<const reflect::STypeInfo*> levels = GetSettingsLevels(registry, TypeName);
	const reflect::STypeInfo* const info = levels.back();
	const std::align_val_t alignment { (std::max)(info->Alignment, 1u) };
	uint8* object = static_cast<uint8*>(::operator new((std::max)(info->Size, 1u), alignment));
	std::memset(object, 0, (std::max)(info->Size, 1u));
	info->Desc->Construct(object);

	std::vector<SSettingsField> fields;
	for (const reflect::STypeInfo* const level : levels)
	{
		for (const reflect::SFieldInfo& field : level->Fields)
		{
			if (reflect::HasAnyFlags(field.Flags, reflect::EFieldFlags::Transient))
			{
				continue;
			}
			std::vector<FStringView> enumValues;
			SSettingsField& out = fields.emplace_back();
			if (!DescribeSettingsField(registry, field, object, out, enumValues))
			{
				FailSettingsType(
					TypeName,
					FString::Format("its field {} holds no number (UInt64 excluded), enum, bool or string", field.Name)
						.View());
			}
			Store.EnumValues.push_back(std::move(enumValues));
			out.EnumValues =
				std::span<const FStringView>(Store.EnumValues.back().data(), Store.EnumValues.back().size());
		}
	}

	if (info->Desc->Destruct != nullptr)
	{
		info->Desc->Destruct(object);
	}
	::operator delete(object, alignment);
	SSettingsSchema& schema = Store.Schemas.emplace_back();
	schema.Name = ImporterName;
	schema.TypeName = info->Name;
	schema.Type = info->Id;
	schema.bAllAnalyzeRelevant =
		std::all_of(fields.begin(), fields.end(), [] (const SSettingsField& Field) { return Field.bAnalyzeRelevant; });
	Store.Fields.push_back(std::move(fields));
}

/**
 * M9c decision 31's check, fatal in every build: a derived settings type's schema starts with its base's schema - each
 * inherited field at the index it has there, with the same name and kind - so a rule's or a preset's field index of the
 * base means the same field in the derived table (frt.BlenderSettings' first three are frt.GltfSettings'). Every schema of
 * Store whose type has a base that is a schema of Store too.
 */
void CheckDerivedSettingsLayouts (const SSettingsStore& Store)
{
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	for (const SSettingsSchema& schema : Store.Schemas)
	{
		const reflect::STypeInfo* const info = registry.Get(schema.Type);
		const FStringView baseName =
			info != nullptr && info->Desc != nullptr ? FStringView(info->Desc->BaseName) : FStringView();
		const auto base = std::find_if(
			Store.Schemas.begin(), Store.Schemas.end(),
			[baseName] (const SSettingsSchema& Other) { return !baseName.IsEmpty() && Other.TypeName == baseName; });
		if (base == Store.Schemas.end())
		{
			continue;
		}
		bool bPrefix = base->Fields.size() <= schema.Fields.size();
		for (size_t i = 0u; bPrefix && i < base->Fields.size(); ++i)
		{
			bPrefix = schema.Fields[i].Name == base->Fields[i].Name && schema.Fields[i].Kind == base->Fields[i].Kind;
		}
		if (!bPrefix)
		{
			FailSettingsType(
				schema.TypeName,
				FString::Format("its fields do not start with its base {}'s, at their indices", baseName).View());
		}
	}
}

// Every settings type the table names, once each (leaked: SSettingsStore).
const SSettingsStore* BuildSettingsStore ()
{
	SSettingsStore* const store = new SSettingsStore();
	for (const SImporterDesc& importer : Importers)
	{
		const FStringView type = importer.SettingsType;
		const bool bKnown = std::any_of(
			store->Schemas.begin(), store->Schemas.end(),
			[type] (const SSettingsSchema& Schema) { return Schema.TypeName == type; });
		if (!type.IsEmpty() && !bKnown)
		{
			BuildSchema(type, importer.Name, *store);
		}
	}
	for (size_t i = 0u; i < store->Schemas.size(); ++i)
	{
		store->Schemas[i].Fields = std::span<const SSettingsField>(store->Fields[i].data(), store->Fields[i].size());
	}
	CheckDerivedSettingsLayouts(*store);
	return store;
}
}


std::optional<FString> FormatSettingDefault (const reflect::STypeInfo& Type, const void* Address)
{
	switch (Type.Kind)
	{
		case reflect::EKind::Enum:
		{
			const int64 value = ReadEnumValue(Type, Address);
			for (const reflect::SEnumEntryInfo& entry : Type.EnumEntries)
			{
				if (entry.Value == value)
				{
					return FString(entry.Name);
				}
			}
			return std::nullopt;   // a default no entry names cannot be written in a rule file
		}
		case reflect::EKind::Bool: return FString(*static_cast<const bool*>(Address) ? "true" : "false");
		case reflect::EKind::Int8:
		case reflect::EKind::Int16:
		case reflect::EKind::Int32:
		case reflect::EKind::Int64:
		case reflect::EKind::UInt8:
		case reflect::EKind::UInt16:
		case reflect::EKind::UInt32: return FString::FromNumber(ReadInteger(Type.Kind, Address));
		case reflect::EKind::Float:
			// The float's own shortest spelling ("0.1" for 0.1f), which a rule's "0.1" normalises to as well; widened to
			// double first it would be "0.10000000149011612", and an explicit value equal to the default would hash apart.
			return FString::FromNumber(*static_cast<const float*>(Address));
		case reflect::EKind::Double: return FString::FromNumber(*static_cast<const double*>(Address));
		case reflect::EKind::String: return *reinterpret_cast<const FString*>(Address);   // a reflected String field, as CookedWriter reads one
		default: return std::nullopt;                                                     // UInt64 (a rule's whole number is an int64), containers, structs, references, custom values
	}
}

const SSettingsSchema* SImporterDesc::GetSettings () const noexcept
{
	const FStringView type = SettingsType;
	if (type.IsEmpty())
	{
		return nullptr;
	}
	const SSettingsSchema* const schema = FindSchema(PublishedSettings, type);
	return schema != nullptr ? schema : FindSchema(TestSettings, type);
}

void SetSettingsTypeForTest (FStringView TypeName, FStringView ImporterName)
{
	delete TestSettings.exchange(nullptr, std::memory_order_acq_rel);
	if (TypeName.IsEmpty())
	{
		return;
	}
	SSettingsStore* const store = new SSettingsStore();
	store->ImporterName = FString(ImporterName.IsEmpty() ? TypeName : ImporterName);
	BuildSchema(TypeName, store->ImporterName.View(), *store);
	store->Schemas.back().Fields =
		std::span<const SSettingsField>(store->Fields.back().data(), store->Fields.back().size());
	TestSettings.store(store, std::memory_order_release);
}

void RegisterImporterSettingsTypes ()
{
	reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	const reflect::STypeDesc* const types[] = {
		&reflect::TTypeTraits<importer_settings::STextureSettings>::Desc,
		&reflect::TTypeTraits<importer_settings::SGltfSettings>::Desc,
		&reflect::TTypeTraits<importer_settings::SCsvTableSettings>::Desc,
		&reflect::TTypeTraits<importer_settings::SBlenderSettings>::Desc,   // M9c: last, after its base
	};
	for (const reflect::STypeDesc* type : types)
	{
		const reflect::TypeId id = registry.RegisterCore(*type);
		frt_assert(id != reflect::InvalidTypeId);
		(void)id;
	}
	// The schemas, here on the main thread before any worker reads them: GetSettings is then a plain read, no lock.
	if (PublishedSettings.load(std::memory_order_acquire) == nullptr)
	{
		PublishedSettings.store(BuildSettingsStore(), std::memory_order_release);
	}
}

EAssetTypeIndex SImporterDesc::GetMainType (FStringView FileName) const noexcept
{
	const int32 extension = FindClaimedExtension(Extensions, FileName);
	if (extension >= 0)
	{
		const SStringEqualIgnoreCase equal;
		for (const SExtensionType& entry : ExtensionTypes)
		{
			if (equal(entry.Extension, Extensions[static_cast<uint32>(extension)]))
			{
				return entry.Type;
			}
		}
	}
	return MainType;
}

std::span<const SImporterDesc> GetImporters () noexcept
{
	return Importers;
}

const SImporterTableRow* FindImporterTableRow (FStringView Importer) noexcept
{
	const SStringEqualIgnoreCase equal;
	for (const SImporterTableRow& row : ImporterRows)
	{
		if (equal(Importer, row.Importer))
		{
			return &row;
		}
	}
	return nullptr;
}

const SImporterDesc* FindImporter (FStringView Name) noexcept
{
	const SStringEqualIgnoreCase equal;
	for (const SImporterDesc& importer : Importers)
	{
		if (equal(Name, importer.Name))
		{
			return &importer;
		}
	}
	// Then the game's (M6), appended after Core's.
	const uint32 count = GameImporterCount.load(std::memory_order_acquire);
	for (uint32 i = 0u; i < count; ++i)
	{
		const IAssetImporter* const importer = GameImporters[i].Importer.load(std::memory_order_acquire);
		if (importer != nullptr && equal(Name, importer->GetInfo().Name))
		{
			return &importer->GetInfo();
		}
	}
	return nullptr;
}

const SImporterDesc* FindImporterForFile (FStringView FileName) noexcept
{
	const SImporterDesc* best = nullptr;
	uint32 bestLength = 0u;
	const auto consider = [&] (const SImporterDesc& Importer)
	{
		if (!Importer.bAvailable)
		{
			return;
		}
		const int32 extension = FindClaimedExtension(Importer.Extensions, FileName);
		if (extension >= 0 && Importer.Extensions[static_cast<uint32>(extension)].Len() > bestLength)
		{
			best = &Importer;
			bestLength = Importer.Extensions[static_cast<uint32>(extension)].Len();
		}
	};
	for (const SImporterDesc& importer : Importers)
	{
		consider(importer);
	}
	// The game's claims count like rows appended after Core's: a longer claim wins, Core's wins a tie.
	const uint32 count = GameImporterCount.load(std::memory_order_acquire);
	for (uint32 i = 0u; i < count; ++i)
	{
		if (const IAssetImporter* const importer = GameImporters[i].Importer.load(std::memory_order_acquire))
		{
			consider(importer->GetInfo());
		}
	}
	return best;
}

FStringView GetAssetStem (FStringView LeafName) noexcept
{
	uint32 start = 0u;
	while (start < LeafName.Len() && LeafName[start] == '.')
	{
		++start;
	}
	for (uint32 i = start; i < LeafName.Len(); ++i)
	{
		if (LeafName[i] == '.')
		{
			return LeafName.Left(i);
		}
	}
	return LeafName;
}

int32 FindSettingsField (const SSettingsSchema& Schema, FStringView Name) noexcept
{
	const SStringEqualIgnoreCase equal;
	for (uint32 i = 0u; i < Schema.Fields.size(); ++i)
	{
		if (equal(Name, Schema.Fields[i].Name))
		{
			return static_cast<int32>(i);
		}
	}
	return -1;
}

FStringView FindSettingValue (const SResolvedSettings& Settings, FStringView Name) noexcept
{
	if (Settings.Table == nullptr)
	{
		return FStringView();
	}
	const int32 field = FindSettingsField(*Settings.Table, Name);
	if (field < 0)
	{
		return FStringView();
	}
	for (const SSettingValue& value : Settings.Values)
	{
		if (value.Field == static_cast<uint16>(field))
		{
			return value.Text;
		}
	}
	return FStringView();
}

#if FRT_WITH_DEV_TOOLS
namespace
{
// SetTranslateRowForTest's seam: replaced on the main thread while nothing builds. A replaced seam is retired, never freed
// (RetiredTranslateSeams): a reader on another thread - a registry worker's GetExternalTool for a record's stamp, a build
// worker's GetTranslateBuilder - may still hold it, and GetExternalTool's view borrows its storage. Tests make few.
struct STranslateSeam
{
	FString Importer;
	FString TranslateBuilder;
	SBuilderKeyVersion Version;
	FString ExternalTool;   // M9c decision 51: GetExternalTool's answer for Importer; empty: none
};


std::atomic<const STranslateSeam*> TranslateSeam { nullptr };

std::vector<std::unique_ptr<const STranslateSeam>>& RetiredTranslateSeams ()
{
	static std::vector<std::unique_ptr<const STranslateSeam>> retired;   // the main thread's alone (the seam's rule)
	return retired;
}
}


void SetTranslateRowForTest (
	FStringView Importer,
	FStringView TranslateBuilder,
	const SBuilderKeyVersion& Version,
	FStringView ExternalTool)
{
	if (const STranslateSeam* const replaced = TranslateSeam.exchange(nullptr, std::memory_order_acq_rel))
	{
		RetiredTranslateSeams().emplace_back(replaced);
	}
	if (Importer.IsEmpty())
	{
		return;
	}
	TranslateSeam.store(
		new STranslateSeam { FString(Importer), FString(TranslateBuilder), Version, FString(ExternalTool) },
		std::memory_order_release);
}

bool FindTranslateRowForTest (FStringView TranslateBuilder, SBuilderKeyVersion& Out)
{
	const STranslateSeam* const seam = TranslateSeam.load(std::memory_order_acquire);
	if (seam == nullptr || seam->TranslateBuilder != TranslateBuilder)
	{
		return false;
	}
	Out = seam->Version;
	return true;
}

CScopedTranslateRowForTest::~CScopedTranslateRowForTest ()
{
	SetTranslateRowForTest(FStringView(), FStringView(), SBuilderKeyVersion {});
}
#endif

FString GetTranslateBuilder (const SImporterDesc& Importer)
{
	const SImporterDesc* const first = std::data(Importers);
	const std::less<const SImporterDesc*> before;
	if (!before(&Importer, first) && before(&Importer, first + std::size(Importers)))
	{
		const FStringView builder = ImporterRows[static_cast<size_t>(&Importer - first)].TranslateBuilder;
		if (!builder.IsEmpty())
		{
			return FString(builder);
		}
	}
#if FRT_WITH_DEV_TOOLS
	if (const STranslateSeam* const seam = TranslateSeam.load(std::memory_order_acquire);
		seam != nullptr && SStringEqualIgnoreCase()(FStringView(seam->Importer), FStringView(Importer.Name)))
	{
		return seam->TranslateBuilder;
	}
#endif
	return FString();
}

FStringView GetExternalTool (const SImporterDesc& Importer)
{
	const SImporterDesc* const first = std::data(Importers);
	const std::less<const SImporterDesc*> before;
	if (!before(&Importer, first) && before(&Importer, first + std::size(Importers)))
	{
		const FStringView tool = ImporterRows[static_cast<size_t>(&Importer - first)].ExternalTool;
		if (!tool.IsEmpty())
		{
			return tool;
		}
	}
#if FRT_WITH_DEV_TOOLS
	if (const STranslateSeam* const seam = TranslateSeam.load(std::memory_order_acquire);
		seam != nullptr && SStringEqualIgnoreCase()(FStringView(seam->Importer), FStringView(Importer.Name)))
	{
		return seam->ExternalTool.View();
	}
#endif
	return FStringView();
}

uint64 MakeAnalyzeStamp (const SGuid& AnalyzeVersion, uint64 AnalyzeHash, uint64 ToolTerm) noexcept
{
	uint8 bytes[SGuid::Size + 16u] = {};
	for (uint32 i = 0u; i < SGuid::Size; ++i)
	{
		bytes[i] = AnalyzeVersion.Bytes[i];
	}
	for (uint32 i = 0u; i < 8u; ++i)
	{
		bytes[SGuid::Size + i] = static_cast<uint8>(AnalyzeHash >> (8u * i));
		bytes[SGuid::Size + 8u + i] = static_cast<uint8>(ToolTerm >> (8u * i));
	}
	// ToolTerm 0 hashes the 24 bytes it always did (M9c decision 38), so no stamp without a tool term moves.
	return hash::Xxh3_64(std::span<const uint8>(bytes, ToolTerm == 0u ? SGuid::Size + 8u : sizeof(bytes)));
}

uint64 MakeRecordAnalyzeStamp (const SImporterDesc& Importer, uint64 AnalyzeHash)
{
	// M9c decision 38: an importer without an external tool has ToolTerm 0, the stamp of before M9c exactly; one with a tool
	// has the tool's availability on this machine (1 available), never its version, so a scan analyzes its files again when
	// the tool appears or goes, and no other file. Unavailable, the term is 2 for the plain "not found" (an empty Reason) and
	// 2 plus half a hash of the Reason otherwise (the cross-piece review's unavailable-2): IMP010's text is
	// DescribeToolUnavailable's of the status, so a scan that finds the tool missing for another reason (another missing
	// path, a Reconfigure from one bad location to another, a too-old Blender replaced by another) analyzes its files again
	// and their IMP010 follows; the term never wraps to 0 or 1. GetStatus locates the tool on its first call (a few stats,
	// never a start): only a host that meets a file of such an importer ever asks.
	const FStringView tool = GetExternalTool(Importer);
	uint64 toolTerm = 0u;
	if (!tool.IsEmpty())
	{
		const SToolStatus status = CExternalTools::Get().GetStatus(tool);
		toolTerm = status.bAvailable ? 1u
			: status.Reason.IsEmpty() ? 2u
			: 2u + (hash::Xxh3_64(status.Reason.View()) >> 1u);
	}
	return MakeAnalyzeStamp(Importer.AnalyzeVersion, AnalyzeHash, toolTerm);
}
}


// ---- Game importers (M6 decision 2): SGameTypeRegistrar::Importers ----


namespace frt::assets
{
namespace
{
bool RegisterGameImporterThunk (void* Context, const IAssetImporter* Importer)
{
	const reflect::SRegisterContext& context = *static_cast<const reflect::SRegisterContext*>(Context);
	if (Importer == nullptr)
	{
		log::Warning(log::Assets, "{}: a null game importer was offered and refused", context.ModuleName);
		return false;
	}
	return RegisterGameImporter(*Importer, context);
}

// Removes entry Index, keeping the order of the others (main thread, no reader: see SGameImporterEntry).
void RemoveGameImporter (uint32 Index)
{
	const uint32 count = GameImporterCount.load(std::memory_order_relaxed);
	for (uint32 i = Index; i + 1u < count; ++i)
	{
		GameImporters[i].Importer.store(
			GameImporters[i + 1u].Importer.load(std::memory_order_relaxed), std::memory_order_relaxed);
		GameImporters[i].Image = GameImporters[i + 1u].Image;
		GameImporters[i].ModuleName = std::move(GameImporters[i + 1u].ModuleName);
	}
	GameImporters[count - 1u].Importer.store(nullptr, std::memory_order_relaxed);
	GameImporters[count - 1u].Image = platform::SModuleImage {};
	GameImporters[count - 1u].ModuleName = FString();
	GameImporterCount.store(count - 1u, std::memory_order_release);
}

int32 FindGameImporterIndex (const IAssetImporter& Importer) noexcept
{
	const uint32 count = GameImporterCount.load(std::memory_order_acquire);
	for (uint32 i = 0u; i < count; ++i)
	{
		if (GameImporters[i].Importer.load(std::memory_order_acquire) == &Importer)
		{
			return static_cast<int32>(i);
		}
	}
	return -1;
}
}


bool RegisterGameImporter (const IAssetImporter& Importer, const reflect::SRegisterContext& Context)
{
	const SImporterDesc& desc = Importer.GetInfo();
	const auto refuse = [&] (FStringView Why)
	{
		log::Warning(log::Assets, "{}: game importer '{}' refused: {}", Context.ModuleName, desc.Name, Why);
		return false;
	};
	if (FStringView(desc.Name).IsEmpty())
	{
		return refuse("it has no name");
	}
	if (!desc.AnalyzeVersion.IsValid())
	{
		return refuse("its AnalyzeVersion is all zero");
	}
	for (const FStringLiteral extension : desc.Extensions)
	{
		if (extension.Len() < 2u || extension[0] != '.')
		{
			return refuse(FString::Format("its extension '{}' does not start with '.'", extension).View());
		}
	}
	if (FindGameImporterIndex(Importer) >= 0)
	{
		return true;
	}
	if (const SImporterDesc* const existing = FindImporter(desc.Name))
	{
		// The same module loaded again without its release reaching the table (a host without the core release listener):
		// its old object went with its image.
		bool bReplaced = false;
		const uint32 count = GameImporterCount.load(std::memory_order_relaxed);
		for (uint32 i = 0u; i < count; ++i)
		{
			const IAssetImporter* const other = GameImporters[i].Importer.load(std::memory_order_relaxed);
			if (other != nullptr && &other->GetInfo() == existing && GameImporters[i].ModuleName == Context.ModuleName)
			{
				RemoveGameImporter(i);
				bReplaced = true;
				break;
			}
		}
		if (!bReplaced)
		{
			return refuse("the name is taken");
		}
	}
	const uint32 count = GameImporterCount.load(std::memory_order_relaxed);
	if (count == GameImporterCapacity)
	{
		return refuse(
			FString::Format("the importer table takes {} game importers at most", GameImporterCapacity).View());
	}
	GameImporters[count].Image = Context.Image;
	GameImporters[count].ModuleName = Context.ModuleName;
	GameImporters[count].Importer.store(&Importer, std::memory_order_relaxed);
	GameImporterCount.store(count + 1u, std::memory_order_release);
	return true;
}

bool UnregisterGameImporter (const IAssetImporter& Importer)
{
	const int32 index = FindGameImporterIndex(Importer);
	if (index < 0)
	{
		return false;
	}
	RemoveGameImporter(static_cast<uint32>(index));
	return true;
}

const IAssetImporter* FindGameImporter (const SImporterDesc& Desc) noexcept
{
	const uint32 count = GameImporterCount.load(std::memory_order_acquire);
	for (uint32 i = 0u; i < count; ++i)
	{
		const IAssetImporter* const importer = GameImporters[i].Importer.load(std::memory_order_acquire);
		if (importer != nullptr && &importer->GetInfo() == &Desc)
		{
			return importer;
		}
	}
	return nullptr;
}

uint32 GetGameImporterCount () noexcept
{
	return GameImporterCount.load(std::memory_order_acquire);
}

const IAssetImporter* FindImporterImplementation (const SImporterDesc& Desc) noexcept
{
	if (const IAssetImporter* const game = FindGameImporter(Desc))
	{
		return game;
	}
	return FindAssetImporter(Desc);
}

void GetImporterBuilds (const SImporterDesc& Importer, const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out)
{
	// Every importer names its own builds, Core's as game ones (M7 decision 21); one that names none has none.
	if (const IAssetImporter* const implementation = FindImporterImplementation(Importer))
	{
		implementation->GetBuilds(Analysis, Out);
	}
}

SImporterRegistrar MakeImporterRegistrar (const reflect::SRegisterContext& Context)
{
	return SImporterRegistrar { const_cast<reflect::SRegisterContext*>(&Context), &RegisterGameImporterThunk };
}

void ReleaseGameImporters (const platform::SModuleImage& Image)
{
	if (Image.Begin == Image.End)
	{
		return;   // a barrier that unloads no code (GameModule.h)
	}
	for (uint32 i = GameImporterCount.load(std::memory_order_relaxed); i-- > 0u;)
	{
		const SGameImporterEntry& entry = GameImporters[i];
		const bool bSameImage = entry.Image.Begin == Image.Begin && entry.Image.End == Image.End;
		if (bSameImage || Image.Contains(entry.Importer.load(std::memory_order_relaxed)))
		{
			RemoveGameImporter(i);
		}
	}
}
}
