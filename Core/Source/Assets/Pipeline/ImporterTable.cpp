#include "Assets/Pipeline/ImporterTable.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <new>

#include "Asserts.h"
#include "Assets/AssetTypes.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Hash/StableHash.h"
#include "Log/Log.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"


/**
 * The importers' settings types (§7.5; M5 decision 8): plain reflected structs of role ImporterSettings, registered as
 * Core types after every other one (RegisterImporterSettingsTypes). Field order, names, defaults and enum entry names are
 * M3's settings tables exactly, so every AnalyzeHash, AnalyzeStamp, RulesHash and the settings part of the rules
 * semantics hash stay what they were; frt.CsvTableSettings is new with DataTable.Csv (M5 decision 7), and its four
 * fields are Analyze-relevant: they decide how the CSV is read and which row type gathers it.
 */
namespace frt::assets::importer_settings
{
enum class ETextureColorSpace : uint8 { Srgb, Linear, Normal };
enum class ETextureMips : uint8 { Box, None };
enum class ETextureCompression : uint8 { None };
enum class EGltfHierarchy : uint8 { Flatten, Preserve };
enum class EGltfTangents : uint8 { Generate, Import };

struct STextureSettings
{
	ETextureColorSpace ColorSpace = ETextureColorSpace::Srgb;
	ETextureMips Mips = ETextureMips::Box;
	ETextureCompression Compression = ETextureCompression::None;
	int64 MaxSize = 0;                     // 0: the source's size
};

struct SGltfSettings
{
	EGltfHierarchy Hierarchy = EGltfHierarchy::Flatten;
	EGltfTangents Tangents = EGltfTangents::Generate;
	double ScaleFactor = 1.0;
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

FRT_DECLARE_ENUM_REFLECTION(frt::assets::importer_settings::ETextureColorSpace,
	FRT_ENUM_ENTRY(frt::assets::importer_settings::ETextureColorSpace, Srgb),
	FRT_ENUM_ENTRY(frt::assets::importer_settings::ETextureColorSpace, Linear),
	FRT_ENUM_ENTRY(frt::assets::importer_settings::ETextureColorSpace, Normal));
FRT_DECLARE_ENUM_REFLECTION(frt::assets::importer_settings::ETextureMips,
	FRT_ENUM_ENTRY(frt::assets::importer_settings::ETextureMips, Box),
	FRT_ENUM_ENTRY(frt::assets::importer_settings::ETextureMips, None));
FRT_DECLARE_ENUM_REFLECTION(frt::assets::importer_settings::ETextureCompression,
	FRT_ENUM_ENTRY(frt::assets::importer_settings::ETextureCompression, None));
FRT_DECLARE_ENUM_REFLECTION(frt::assets::importer_settings::EGltfHierarchy,
	FRT_ENUM_ENTRY(frt::assets::importer_settings::EGltfHierarchy, Flatten),
	FRT_ENUM_ENTRY(frt::assets::importer_settings::EGltfHierarchy, Preserve));
FRT_DECLARE_ENUM_REFLECTION(frt::assets::importer_settings::EGltfTangents,
	FRT_ENUM_ENTRY(frt::assets::importer_settings::EGltfTangents, Generate),
	FRT_ENUM_ENTRY(frt::assets::importer_settings::EGltfTangents, Import));

FRT_DECLARE_TYPE(frt::assets::importer_settings::ETextureColorSpace, "frt.TextureColorSpace");
FRT_DECLARE_TYPE(frt::assets::importer_settings::ETextureMips, "frt.TextureMips");
FRT_DECLARE_TYPE(frt::assets::importer_settings::ETextureCompression, "frt.TextureCompression");
FRT_DECLARE_TYPE(frt::assets::importer_settings::EGltfHierarchy, "frt.GltfHierarchy");
FRT_DECLARE_TYPE(frt::assets::importer_settings::EGltfTangents, "frt.GltfTangents");
FRT_DECLARE_TYPE(frt::assets::importer_settings::STextureSettings, "frt.TextureSettings");
FRT_DECLARE_TYPE(frt::assets::importer_settings::SGltfSettings, "frt.GltfSettings");
FRT_DECLARE_TYPE(frt::assets::importer_settings::SCsvTableSettings, "frt.CsvTableSettings");

FRT_REFLECT_STRUCT(frt::assets::importer_settings::STextureSettings, meta::ImporterSettings)
	FRT_FIELD(ColorSpace)
	FRT_FIELD(Mips)
	FRT_FIELD(Compression)
	FRT_FIELD(MaxSize)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::assets::importer_settings::SGltfSettings, meta::ImporterSettings)
	FRT_FIELD(Hierarchy)
	FRT_FIELD(Tangents)
	FRT_FIELD(ScaleFactor)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::assets::importer_settings::SCsvTableSettings, meta::ImporterSettings)
	FRT_FIELD(Delimiter, meta::AnalyzeRelevant)
	FRT_FIELD(DecimalSeparator, meta::AnalyzeRelevant)
	FRT_FIELD(KeyColumn, meta::AnalyzeRelevant)
	FRT_FIELD(RowType, meta::AnalyzeRelevant)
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
		guid.Bytes[i] = static_cast<uint8>(HexDigitValue(Text.GetData()[2u * i]) << 4u | HexDigitValue(Text.GetData()[2u * i + 1u]));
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
static_assert(FStringView(TextureSettings) == FStringView(reflect::TTypeTraits<importer_settings::STextureSettings>::Name));
static_assert(FStringView(GltfSettings) == FStringView(reflect::TTypeTraits<importer_settings::SGltfSettings>::Name));
static_assert(FStringView(CsvTableSettings) == FStringView(reflect::TTypeTraits<importer_settings::SCsvTableSettings>::Name));

// Available ones first (§7.11, M3; Document and DataTable.Csv M5), then the v1 importers that later milestones implement
// (Texture.Psd / Texture.Krita / Model.Blender M9c). DataTable.Csv claims nothing: CSV is a table only where a rule or
// a meta's Importer: says so (§3.5.3, §3.6). Document's main type comes from the document's $type (its row says
// frt.Unknown, which the importer replaces: DocumentImporter.h). MainType is an
// asset type (EAssetTypeIndex, fixed for Core's types); the record's reflected type is that asset type's own
// (GetReflectedTypeOf, which resolves to core_types for every Core asset type but frt.DataAsset).
constexpr SImporterDesc Importers[] = {
	{ "Texture", TextureExtensions, VersionGuid("8615e3393e8f45ea9aa1ba548b0997ef"), EAssetTypeIndex::Texture, TextureSettings, true },
	{ "Model.Gltf", GltfExtensions, VersionGuid("2e2fa2692148404ebbc0546488623604"), EAssetTypeIndex::Model, GltfSettings, true },
	{ "Material.Legacy", MaterialLegacyExtensions, VersionGuid("cd98a4dbb01140988fb79078522d0abf"), EAssetTypeIndex::Material, {}, true },
	{ "Input.Legacy", InputLegacyExtensions, VersionGuid("35d327fabae74e13bb20019f0b971488"), EAssetTypeIndex::InputActionMap, {}, true },
	{ "Raw", {}, VersionGuid("6c57da72c3fa4affbf0b88647adac4ca"), EAssetTypeIndex::Raw, {}, true },
	{ "Document", DocumentExtensions, VersionGuid("453fcaa4f06547e88e4e5bfc91020ff8"), EAssetTypeIndex::Unknown, {}, true },
	{ "DataTable.Csv", {}, VersionGuid("4630b304c9eb4939a869b6556789f1ad"), EAssetTypeIndex::DataTable, CsvTableSettings, true },
	{ "Texture.Psd", PsdExtensions, VersionGuid("d4a7a5ac819d4b1792a7dae803f84c90"), EAssetTypeIndex::Texture, TextureSettings, false },
	{ "Texture.Krita", KritaExtensions, VersionGuid("2cd46a83a72b4462ad99763fb8c220dc"), EAssetTypeIndex::Texture, TextureSettings, false },
	{ "Model.Blender", BlenderExtensions, VersionGuid("9f5bf486b32142f5a4f2dcad1ea48340"), EAssetTypeIndex::Model, GltfSettings, false },
};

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


// ---- Settings schemas (GetSettings) ----

// Every settings type's schema, derived from the type registry once, by RegisterImporterSettingsTypes on the main thread,
// and never changed or freed afterwards (Core's types are never released; the store is leaked on purpose, so no reader
// on a worker races its teardown at exit). Fields and EnumValues are separate allocations the schemas' spans point into.
struct SSettingsStore
{
	std::vector<SSettingsSchema> Schemas;
	std::vector<std::vector<SSettingsField>> Fields;
	std::vector<std::vector<FStringView>> EnumValues;
};

std::atomic<const SSettingsStore*> PublishedSettings { nullptr };

// A settings type the rules engine cannot read is a bug in Core's declarations, fatal in every build: without it every
// importer of the type would silently have no settings, and the rules semantics hash would change with it.
[[noreturn]] void FailSettingsType (FStringView TypeName, FStringView Why)
{
	const FString message = FString::Format("FATAL: the importer settings type {} cannot be read by the rules engine: {}\n", TypeName, Why);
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
	case reflect::EKind::Float: case reflect::EKind::Double: return ETagType::Double;
	case reflect::EKind::String: return ETagType::String;
	default: return ETagType::Int64;
	}
}

/**
 * One settings field of the default instance Object: its kind, its default as rule-file text (FormatSettingDefault) and
 * an Enum's entry names. False for a kind no setting can have.
 */
bool DescribeSettingsField (const reflect::CTypeRegistry& Registry, const reflect::SFieldInfo& Field, const uint8* Object, SSettingsField& Out,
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
		for (const reflect::SEnumEntryInfo& entry : type->EnumEntries)
		{
			OutEnumValues.push_back(entry.Name);
		}
	}
	return true;
}

/**
 * The schema of the settings type TypeName into Store (its fields and enum names appended there; spans set by the
 * caller): the registry's fields in declaration order, defaults read from an instance its descriptor constructs and
 * destroys here (zeroed first, as the registry builds its own: settings types hold numbers, enums and FStrings, which
 * use the CRT heap). Fatal when the type is not registered or holds a field no setting can be.
 */
void BuildSchema (FStringView TypeName, FStringView ImporterName, SSettingsStore& Store)
{
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	const reflect::STypeLookup lookup = registry.Find(TypeName);
	const reflect::STypeInfo* info = registry.Get(lookup.Type);
	if (info == nullptr || !info->bBound || info->bRefused || info->Desc == nullptr || info->Desc->Construct == nullptr
		|| info->Role != reflect::ETypeRole::ImporterSettings || info->Kind != reflect::EKind::Struct)
	{
		FailSettingsType(TypeName, "it is not registered as a constructible struct of role ImporterSettings");
	}
	const std::align_val_t alignment { (std::max)(info->Alignment, 1u) };
	uint8* object = static_cast<uint8*>(::operator new((std::max)(info->Size, 1u), alignment));
	std::memset(object, 0, (std::max)(info->Size, 1u));
	info->Desc->Construct(object);

	std::vector<SSettingsField> fields;
	for (const reflect::SFieldInfo& field : info->Fields)
	{
		if (reflect::HasAnyFlags(field.Flags, reflect::EFieldFlags::Transient))
		{
			continue;
		}
		std::vector<FStringView> enumValues;
		SSettingsField& out = fields.emplace_back();
		if (!DescribeSettingsField(registry, field, object, out, enumValues))
		{
			FailSettingsType(TypeName, FString::Format("its field {} holds no number (UInt64 excluded), enum, bool or string", field.Name).View());
		}
		Store.EnumValues.push_back(std::move(enumValues));
		out.EnumValues = std::span<const FStringView>(Store.EnumValues.back().data(), Store.EnumValues.back().size());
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
	Store.Fields.push_back(std::move(fields));
}

// Every settings type the table names, once each (leaked: SSettingsStore).
const SSettingsStore* BuildSettingsStore ()
{
	SSettingsStore* const store = new SSettingsStore();
	for (const SImporterDesc& importer : Importers)
	{
		const FStringView type = importer.SettingsType;
		const bool bKnown = std::any_of(store->Schemas.begin(), store->Schemas.end(), [type] (const SSettingsSchema& Schema) { return Schema.TypeName == type; });
		if (!type.IsEmpty() && !bKnown)
		{
			BuildSchema(type, importer.Name, *store);
		}
	}
	for (size_t i = 0u; i < store->Schemas.size(); ++i)
	{
		store->Schemas[i].Fields = std::span<const SSettingsField>(store->Fields[i].data(), store->Fields[i].size());
	}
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
	case reflect::EKind::Bool:
		return FString(*static_cast<const bool*>(Address) ? "true" : "false");
	case reflect::EKind::Int8: case reflect::EKind::Int16: case reflect::EKind::Int32: case reflect::EKind::Int64:
	case reflect::EKind::UInt8: case reflect::EKind::UInt16: case reflect::EKind::UInt32:
		return FString::FromNumber(ReadInteger(Type.Kind, Address));
	case reflect::EKind::Float:
		// The float's own shortest spelling ("0.1" for 0.1f), which a rule's "0.1" normalises to as well; widened to
		// double first it would be "0.10000000149011612", and an explicit value equal to the default would hash apart.
		return FString::FromNumber(*static_cast<const float*>(Address));
	case reflect::EKind::Double:
		return FString::FromNumber(*static_cast<const double*>(Address));
	case reflect::EKind::String:
		return *reinterpret_cast<const FString*>(Address);   // a reflected String field, as CookedWriter reads one
	default:
		return std::nullopt;   // UInt64 (a rule's whole number is an int64), containers, structs, references, custom values
	}
}

const SSettingsSchema* SImporterDesc::GetSettings () const noexcept
{
	const FStringView type = SettingsType;
	if (type.IsEmpty())
	{
		return nullptr;
	}
	const SSettingsStore* store = PublishedSettings.load(std::memory_order_acquire);
	if (store == nullptr)
	{
		return nullptr;
	}
	for (const SSettingsSchema& schema : store->Schemas)
	{
		if (schema.TypeName == type)
		{
			return &schema;
		}
	}
	return nullptr;
}

void RegisterImporterSettingsTypes ()
{
	reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	const reflect::STypeDesc* const types[] = {
		&reflect::TTypeTraits<importer_settings::STextureSettings>::Desc,
		&reflect::TTypeTraits<importer_settings::SGltfSettings>::Desc,
		&reflect::TTypeTraits<importer_settings::SCsvTableSettings>::Desc,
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
	return nullptr;
}

const SImporterDesc* FindImporterForFile (FStringView FileName) noexcept
{
	const SImporterDesc* best = nullptr;
	uint32 bestLength = 0u;
	for (const SImporterDesc& importer : Importers)
	{
		if (!importer.bAvailable)
		{
			continue;
		}
		const int32 extension = FindClaimedExtension(importer.Extensions, FileName);
		if (extension >= 0 && importer.Extensions[static_cast<uint32>(extension)].Len() > bestLength)
		{
			best = &importer;
			bestLength = importer.Extensions[static_cast<uint32>(extension)].Len();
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

uint64 MakeAnalyzeStamp (const SGuid& AnalyzeVersion, uint64 AnalyzeHash) noexcept
{
	uint8 bytes[SGuid::Size + 8u] = {};
	for (uint32 i = 0u; i < SGuid::Size; ++i)
	{
		bytes[i] = AnalyzeVersion.Bytes[i];
	}
	for (uint32 i = 0u; i < 8u; ++i)
	{
		bytes[SGuid::Size + i] = static_cast<uint8>(AnalyzeHash >> (8u * i));
	}
	return hash::Xxh3_64(bytes);
}
}


// ---- Game importers (M6 decision 2): SGameTypeRegistrar::Importers ----

// Stage-0 stub (design M6 brief, S0 item 8): the table takes no game importer yet - every registration is refused with
// one Verbose line (never fatal: CGameModule counts it; Verbose, so the many test loads of Core-TestGame print
// nothing), and a release has nothing to forget. Piece C6 replaces this part with game importers appended after Core's,
// claimed like rows and released at the barrier.
namespace frt::assets
{
namespace
{
bool RefuseGameImporter (void* Context, const IAssetImporter* Importer)
{
	const reflect::SRegisterContext& context = *static_cast<const reflect::SRegisterContext*>(Context);
	log::Verbose(log::Assets, "{}: game importer '{}' refused: the importer table takes game importers from M6 piece C6",
		context.ModuleName, Importer != nullptr ? FStringView(Importer->GetInfo().Name) : FStringView());
	return false;
}
}

SImporterRegistrar MakeImporterRegistrar (const reflect::SRegisterContext& Context)
{
	return SImporterRegistrar { const_cast<reflect::SRegisterContext*>(&Context), &RefuseGameImporter };
}

void ReleaseGameImporters (const platform::SModuleImage& /*Image*/)
{
}
}
