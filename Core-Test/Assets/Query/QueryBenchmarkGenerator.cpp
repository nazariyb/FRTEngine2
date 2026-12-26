#include "QueryBenchmarkGenerator.h"

#include <iterator>
#include <optional>

#include "Assets/AssetId.h"
#include "Assets/AssetTypes.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/MetaTypes.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Platform/Timestamp.h"
#include "Reflect/ScopedTestTypes.h"
#include "Reflect/TypeRegistry.h"


// ---------------- The bench types ----------------


namespace frt::assets::query_bench
{
namespace
{
struct SBenchPadding
{
	int32 Value = 0;
};


bool ValidateBenchWeapon (const SBenchWeapon& Weapon, reflect::SValidateContext& Ctx)
{
	if (Weapon.Damage < 0.f)
	{
		Ctx.Message = "negative damage";
		return false;
	}
	return true;
}

bool ValidateBenchRowDeferred (const SBenchRowDeferred& Row, reflect::SValidateContext& Ctx)
{
	if (Row.Damage < 0)
	{
		Ctx.Message = "negative damage";
		return false;
	}
	return true;
}
}


double ComputeBenchDps (const SBenchWeapon& Weapon)
{
	return static_cast<double>(Weapon.Damage) * static_cast<double>(Weapon.Rate) / 60.0;
}

int64 ComputeBenchTagCount (const SBenchRowDeferred& Row)
{
	return static_cast<int64>(Row.Tags.GetSize());
}
}


FRT_DECLARE_TYPE(frt::assets::query_bench::SBenchPadding, "Bench.Padding");

// Its keys ship, so the runtime executor answers the same row queries (Catalog/CatalogQueryBenchmarkTest.cpp).
FRT_REFLECT_STRUCT(frt::assets::query_bench::SBenchRow, meta::TableRow, meta::CookRowTags)
	FRT_FIELD(MeshCount, meta::CookTag)
	FRT_FIELD(MaterialCount, meta::CookTag)
	FRT_FIELD(ImageCount, meta::CookTag)
	FRT_FIELD(VertexCount, meta::CookTag)
	FRT_FIELD(TriangleCount, meta::CookTag)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(frt::assets::query_bench::SBenchRichRow, meta::TableRow)
	FRT_FIELD(Kind)
	FRT_FIELD(Tier)
	FRT_FIELD(Weight)
	FRT_FIELD(Next)
	FRT_FIELD(Icon)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(
	frt::assets::query_bench::SBenchWeapon,
	meta::Primary("BenchWeapon"),
	meta::ComputedTag<&frt::assets::query_bench::ComputeBenchDps>("DPS"),
	meta::Validate<&frt::assets::query_bench::ValidateBenchWeapon>())
	FRT_FIELD(Damage)
	FRT_FIELD(Rate)
	FRT_FIELD(Modes)
	FRT_FIELD(Icon)
	FRT_FIELD(Ammo)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(
	frt::assets::query_bench::SBenchRowDeferred,
	meta::TableRow,
	meta::ComputedTag<&frt::assets::query_bench::ComputeBenchTagCount>("TagCount"),
	meta::Validate<&frt::assets::query_bench::ValidateBenchRowDeferred>())
	FRT_FIELD(Damage)
	FRT_FIELD(Tags)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(frt::assets::query_bench::SBenchPadding)
	FRT_FIELD(Value)
FRT_REFLECT_END()


namespace frt::assets::query_bench
{
struct CBenchTypes::SImpl
{
	explicit SImpl (bool bShifted)
	{
		if (bShifted)
		{
			Types.emplace(
				std::initializer_list<const reflect::STypeDesc*> {
					test::TypeDescOf<SBenchPadding>(), test::TypeDescOf<SBenchRow>(), test::TypeDescOf<SBenchRichRow>(),
					test::TypeDescOf<SBenchWeapon>(), test::TypeDescOf<SBenchRowDeferred>()
				},
				"Core-Test.Bench");
		}
		else
		{
			Types.emplace(
				std::initializer_list<const reflect::STypeDesc*> {
					test::TypeDescOf<SBenchRow>(), test::TypeDescOf<SBenchRichRow>(), test::TypeDescOf<SBenchWeapon>(),
					test::TypeDescOf<SBenchRowDeferred>()
				},
				"Core-Test.Bench");
		}
	}

	std::optional<test::CScopedTestTypes> Types;
};


CBenchTypes::CBenchTypes (bool bShifted)
	: Impl(std::make_unique<SImpl>(bShifted))
{
	Row = test::CScopedTestTypes::Find<SBenchRow>();
	RichRow = test::CScopedTestTypes::Find<SBenchRichRow>();
	Weapon = test::CScopedTestTypes::Find<SBenchWeapon>();
	RowDeferred = test::CScopedTestTypes::Find<SBenchRowDeferred>();
}

CBenchTypes::~CBenchTypes () = default;

bool CBenchTypes::IsRegistered () const noexcept
{
	return Impl->Types->IsRegistered();
}


namespace
{
constexpr uint32 RowsPerTable = 500u;
constexpr uint32 FilesPerFolder = 48u;

constexpr FStringLiteral Themes[] = { "Rock", "Sand", "Wood", "Metal", "Hero", "Foliage", "Brick", "Water" };
constexpr FStringLiteral Words[] = {
	"Albedo", "Normal", "Rough", "Mask", "Detail", "Base", "Worn", "Clean", "Dirty", "Large", "Small", "Tiled"
};
constexpr FStringLiteral Labels[] = { "Environment", "Hero", "Props", "UI", "Debug", "Prototype" };
constexpr uint32 ThemeCount = static_cast<uint32>(std::size(Themes));
constexpr uint32 WordCount = static_cast<uint32>(std::size(Words));
constexpr uint32 LabelCount = static_cast<uint32>(std::size(Labels));

enum class ECategory : uint8
{
	Texture,
	Material,
	Model,
	Action,
	Map,
	Raw,
	Table,
	DataAsset
};


// SplitMix64: one stream per record, seeded by (seed, category, index), so a record never depends on chunking.
struct SRandom
{
	uint64 State = 0u;

	SRandom (uint32 Seed, ECategory Category, uint32 Index) noexcept
		: State((static_cast<uint64>(Seed) << 32u) ^ (static_cast<uint64>(Category) << 56u) ^ Index)
	{}

	uint64 Next () noexcept
	{
		uint64 z = (State += 0x9E3779B97F4A7C15ull);
		z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ull;
		z = (z ^ (z >> 27u)) * 0x94D049BB133111EBull;
		return z ^ (z >> 31u);
	}

	uint32 Below (uint32 Count) noexcept { return Count == 0u ? 0u : static_cast<uint32>(Next() % Count); }
};


FStringView Theme (uint32 K) noexcept
{
	return Themes[K % ThemeCount];
}

FStringView Word (uint32 K) noexcept
{
	return Words[(K * 2654435761u >> 7u) % WordCount];
}

uint32 Folder (uint32 K) noexcept
{
	return K / ThemeCount / FilesPerFolder;
}

FString CategoryPath (FStringView Category, FStringView Prefix, uint32 K, FStringView Extension)
{
	return FString::Format(
		"/Project/{}/{}/S{}/{}_{}_{}_{}{}", Category, Theme(K), Folder(K), Prefix, Theme(K), Word(K), K, Extension);
}

FString ActionPath (uint32 K)
{
	return FString::Format("/Project/Input/Actions/S{}/IA_{}_{}.frtinputaction", K / FilesPerFolder, Word(K), K);
}

FString MapPath (uint32 K)
{
	return FString::Format("/Project/Input/Maps/S{}/IMC_{}_{}.frtinputmap", K / FilesPerFolder, Word(K), K);
}

FString RawPath (uint32 K)
{
	return CategoryPath("Audio", "A", K, ".wav");
}

FString TableName (uint32 K)
{
	return FString::Format("DT_{}_{}", Word(K), K);
}

FString TablePath (uint32 K)
{
	return FString::Format("/Project/Data/Tables/S{}/{}.frt", K / FilesPerFolder, TableName(K));
}

FString DataAssetName (uint32 K)
{
	return FString::Format("W_{}_{}", Word(K), K);
}

FString DataAssetPath (uint32 K)
{
	return FString::Format("/Project/Data/Weapons/S{}/{}.frt", K / FilesPerFolder, DataAssetName(K));
}

FString BinPath (uint32 K)
{
	return CategoryPath("Models", "SM", K, ".bin");
}

FString MissingTexturePath (uint32 K)
{
	return FString::Format("/Project/Textures/Missing/T_Missing_{}.png", K);
}

SFileUpsert MakeFile (FString Path, uint64 Size, EFileClass Class)
{
	SFileUpsert file;
	file.MountPath = std::move(Path);
	file.Size = Size;
	file.MTime = 1000;
	file.Class = Class;
	return file;
}

SRecordUpsert MakeRecord (const FString& Path, reflect::TypeId Type, FStringView Importer, SRandom& Random)
{
	SRecordUpsert record;
	record.FileMountPath = Path;
	record.Guid = MakeProvisionalGuid(Path.View());
	record.Type = Type;
	record.Importer = FString(Importer);
	record.ImportStatus = EImportStatus::Analyzed;
	const uint32 first = Random.Below(LabelCount);
	record.RuleLabels.push_back(FString(Labels[first]));
	const uint32 second = Random.Below(2u * LabelCount);
	if (second < LabelCount && second != first)
	{
		record.RuleLabels.push_back(FString(Labels[second]));
	}
	return record;
}

STagDecl Int (FStringView Key, int64 Value)
{
	return STagDecl { FString(Key), STagValue::FromInt64(Value) };
}

SEdgeDecl Edge (FString Target, EDepFlags Flags, FString FieldPath, uint64 FromSub = 0u)
{
	SEdgeDecl edge;
	edge.TargetPath = std::move(Target);
	edge.Flags = Flags;
	edge.FieldPath = std::move(FieldPath);
	edge.FromSub = FromSub;
	return edge;
}

// How many records of each category a spec makes (tables and data assets first, the rest shared out).
SGeneratorReport PlanCounts (const SGeneratorSpec& Spec)
{
	SGeneratorReport report;
	report.Tables = Spec.Rows > 0u ? (Spec.Rows + RowsPerTable - 1u) / RowsPerTable : 0u;
	report.Rows = Spec.Rows;
	report.DataAssets = Spec.DataAssets;
	const uint32 special = report.Tables + report.DataAssets;
	const uint32 assets = Spec.Assets > special ? Spec.Assets - special : 0u;
	report.Textures = assets / 2u;
	report.Materials = assets / 5u;
	report.Models = assets / 10u;
	report.Actions = assets / 25u;
	report.Maps = assets / 100u;
	report.Raws = assets - report.Textures - report.Materials - report.Models - report.Actions - report.Maps;
	return report;
}


// The bench types' TypeIds when they are registered and bound now (CBenchTypes); Row invalid: the stand-in.
struct SBenchTypeIds
{
	reflect::TypeId Row = reflect::InvalidTypeId;
	reflect::TypeId RichRow = reflect::InvalidTypeId;
	reflect::TypeId Weapon = reflect::InvalidTypeId;
	reflect::TypeId RowDeferred = reflect::InvalidTypeId;
};


reflect::TypeId FindBoundType (FStringView Name)
{
	const reflect::TypeId type = reflect::CTypeRegistry::Get().Find(Name).Type;
	return IsBoundRecordType(type) ? type : reflect::InvalidTypeId;
}

SBenchTypeIds FindBenchTypes ()
{
	return SBenchTypeIds {
		FindBoundType(reflect::TTypeTraits<SBenchRow>::Name), FindBoundType(reflect::TTypeTraits<SBenchRichRow>::Name),
		FindBoundType(reflect::TTypeTraits<SBenchWeapon>::Name),
		FindBoundType(reflect::TTypeTraits<SBenchRowDeferred>::Name)
	};
}

// A record's GUID as the generator gives it: the meta's (bMetas) or the provisional one.
SGuid GetGeneratedGuid (FStringView Path, bool bMetas)
{
	return bMetas ? MakeDerivedGuid(SGuid {}, "query-bench-meta", Path) : MakeProvisionalGuid(Path);
}

/**
 * Table K's record and its rows, drawing from Random exactly as M3's generator did (the file size first, by the caller,
 * then the labels, then per row its five values and its icon texture), so every row type and the stand-in see the same
 * values and CountGeneratedRows reproduces them. Visit (may be null) gets each row's values.
 */
SRecordUpsert BuildTable (
	uint32 K,
	uint32 Rows,
	SRandom& Random,
	uint32 TextureCount,
	const SBenchTypeIds& Types,
	EBenchRows RowType,
	const std::function<void(const SGeneratedRow&)>* Visit)
{
	const FString path = TablePath(K);
	const bool bReal = Types.Row != reflect::InvalidTypeId;
	SRecordUpsert record = MakeRecord(
		path, bReal ? reflect::core_types::Get().DataTable : reflect::core_types::Get().Unknown,
		bReal ? FStringView("Document") : FStringView(), Random);
	record.Flags = bReal ? ERecordFlags::Primary : ERecordFlags::Schemaless;
	reflect::TypeId rowType = reflect::core_types::Get().Model;
	if (bReal)
	{
		rowType = RowType == EBenchRows::RichRow
			? Types.RichRow
			: (RowType == EBenchRows::RowDeferred ? Types.RowDeferred : Types.Row);
	}
	record.SubEntries.reserve(Rows);
	for (uint32 row = 0u; row < Rows; ++row)
	{
		const FString key = FString::Format("Row_{}", row);
		const uint64 subId = MakeSubId(FString::Format("row:{}", key).View());
		SGeneratedRow values;
		values.MeshCount = Random.Below(9u);
		values.MaterialCount = Random.Below(5u);
		values.ImageCount = Random.Below(5u);
		values.VertexCount = Random.Below(100000u);
		values.TriangleCount = Random.Below(200000u);
		const FString texture = GetTexturePath(Random.Below(TextureCount));
		if (Visit != nullptr)
		{
			(*Visit)(values);
		}
		SSubEntryDecl sub { key, subId, rowType, bReal ? ERecordFlags::None : ERecordFlags::Schemaless, {} };
		SEdgeDecl icon = Edge(texture, EDepFlags::Schemaless, FString::Format("Rows.{}.Icon", key), subId);
		if (!bReal || RowType == EBenchRows::Row)
		{
			sub.Tags = {
				Int("MeshCount", values.MeshCount), Int("MaterialCount", values.MaterialCount),
				Int("ImageCount", values.ImageCount), Int("VertexCount", values.VertexCount),
				Int("TriangleCount", values.TriangleCount)
			};
		}
		else if (RowType == EBenchRows::RichRow)
		{
			STagValue kind;
			kind.Type = ETagType::Enum;
			kind.Bits = static_cast<uint64>(values.MeshCount % 4);
			sub.Tags = {
				STagDecl { "Kind", kind },
				STagDecl { "Tier", STagValue::FromString(FString::Format("L{}", values.MaterialCount)) },
				STagDecl { "Weight", STagValue::FromDouble(static_cast<double>(values.VertexCount) / 1000.0) }
			};
			// Next: a row reference to the next row (a name target, so it counts among that row's referrers); Icon declared.
			SEdgeDecl next;
			next.TargetName = FString::Format("DataTable:{}#Row_{}", TableName(K), (row + 1u) % Rows);
			next.Flags = EDepFlags::Row | EDepFlags::Declared;
			next.FieldPath = FString::Format("Rows.{}.Next", key);
			next.FromSub = subId;
			next.ExpectedType = Types.RichRow;
			record.Edges.push_back(std::move(next));
			icon.Flags = EDepFlags::Declared;
			icon.ExpectedType = reflect::core_types::Get().Texture;
		}
		else
		{
			sub.Tags = {
				Int("Damage", values.VertexCount), Int("Tags", values.MeshCount), Int("Tags", values.MaterialCount),
				Int("TagCount", 2)
			};
		}
		record.SubEntries.push_back(std::move(sub));
		record.Edges.push_back(std::move(icon));
	}
	return record;
}

SRecordUpsert BuildDataAsset (
	uint32 K,
	double Damage,
	SRandom& Random,
	uint32 TextureCount,
	uint32 Rows,
	const SBenchTypeIds& Types,
	bool bMetas)
{
	const FString path = DataAssetPath(K);
	SRecordUpsert record = MakeRecord(path, Types.Weapon, "Document", Random);
	record.Flags = ERecordFlags::Primary;
	const double rate = 300.0 + Random.Below(900u);
	const FString texture = GetTexturePath(Random.Below(TextureCount));
	STagValue icon;
	icon.Type = ETagType::AssetRef;
	icon.Bits = MakeAssetId64(SAssetId { GetGeneratedGuid(texture.View(), bMetas), 0u }).Value;
	record.Tags = {
		STagDecl { "Damage", STagValue::FromDouble(Damage) },
		STagDecl { "Rate", STagValue::FromDouble(rate) },
		Int("Modes", Random.Below(3u)),
		Int("Modes", 3 + Random.Below(3u)),
		STagDecl { "Icon", icon },
		STagDecl { "DPS", STagValue::FromDouble(Damage * rate / 60.0) }
	};
	SEdgeDecl iconEdge = Edge(texture, EDepFlags::Declared, "Icon");
	iconEdge.ExpectedType = reflect::core_types::Get().Texture;
	record.Edges.push_back(std::move(iconEdge));
	if (Rows > 0u)
	{
		// A row that exists: table t holds 500 rows but the last, which holds the rest.
		const uint32 tableCount = (Rows + RowsPerTable - 1u) / RowsPerTable;
		const uint32 table = Random.Below(tableCount);
		const uint32 rowsOfTable = table + 1u < tableCount ? RowsPerTable : Rows - table * RowsPerTable;
		SEdgeDecl ammo;
		ammo.TargetName = FString::Format("DataTable:{}#Row_{}", TableName(table), Random.Below(rowsOfTable));
		ammo.Flags = EDepFlags::Row | EDepFlags::Declared;
		ammo.FieldPath = "Ammo";
		ammo.ExpectedType = Types.Row;
		record.Edges.push_back(std::move(ammo));
	}
	return record;
}


class CGenerator
{
public:
	CGenerator (CRegistryStore& InStore, const SGeneratorSpec& InSpec)
		: Store(InStore)
		, Spec(InSpec)
		, Report(PlanCounts(InSpec))
		, Types(FindBenchTypes())
	{
		Report.bRealRows = Types.Row != reflect::InvalidTypeId;
		frt_assert(Report.DataAssets == 0u || Types.Weapon != reflect::InvalidTypeId);   // data assets need CBenchTypes
	}

	SGeneratorReport Run ()
	{
		Delta.Mounts.push_back(SMountUpsert { "Engine", false, EngineMountId });
		Delta.Mounts.push_back(SMountUpsert { "Project", false, ProjectMountId });
		const uint64 start = platform::ReadTimestamp();
		for (uint32 k = 0u; k < Report.Textures; ++k)
		{
			AddTexture(k);
		}
		for (uint32 k = 0u; k < Report.Raws; ++k)
		{
			AddRaw(k);
		}
		for (uint32 k = 0u; k < Report.Actions; ++k)
		{
			AddAction(k);
		}
		for (uint32 k = 0u; k < Report.Materials; ++k)
		{
			AddMaterial(k);
		}
		for (uint32 k = 0u; k < Report.Models; ++k)
		{
			AddModel(k);
		}
		for (uint32 k = 0u; k < Report.Maps; ++k)
		{
			AddMap(k);
		}
		uint32 rowsLeft = Spec.Rows;
		for (uint32 k = 0u; k < Report.Tables; ++k)
		{
			const uint32 rows = rowsLeft < RowsPerTable ? rowsLeft : RowsPerTable;
			AddTable(k, rows);
			rowsLeft -= rows;
		}
		if (Types.Weapon != reflect::InvalidTypeId)
		{
			for (uint32 k = 0u; k < Report.DataAssets; ++k)
			{
				AddDataAsset(k);
			}
		}
		Flush();
		Report.BuildMilliseconds =
			platform::TimestampToMilliseconds(platform::ReadTimestamp() - start) - Report.CommitMilliseconds;
		return Report;
	}

private:
	CRegistryStore& Store;
	const SGeneratorSpec& Spec;
	SGeneratorReport Report;
	SBenchTypeIds Types;
	SRegistryDelta Delta;
	uint32 Weight = 0u;

	void Add (SRecordUpsert&& Record)
	{
		if (Spec.bMetas)
		{
			AddMeta(Record);
		}
		Weight += 1u + static_cast<uint32>(Record.SubEntries.size());
		Delta.RecordUpserts.push_back(std::move(Record));
		if (Weight >= Spec.ChunkWeight)
		{
			Flush();
		}
	}

	void Flush ()
	{
		if (Delta.RecordUpserts.empty() && Delta.Mounts.empty())
		{
			return;
		}
		const uint64 start = platform::ReadTimestamp();
		Store.Commit(std::move(Delta));
		Report.CommitMilliseconds += platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
		++Report.Commits;
		Delta = SRegistryDelta {};
		Weight = 0u;
	}

	// The record's meta: its GUID, the source row's meta columns, the meta's own FILES row and its METAS copy.
	void AddMeta (SRecordUpsert& Record)
	{
		SAssetMeta meta;
		meta.Guid = MakeDerivedGuid(SGuid {}, "query-bench-meta", Record.FileMountPath);
		meta.Importer = Record.Importer;
		meta.Labels = Record.RuleLabels;
		FString text;
		if (!EmitMeta(meta, text))
		{
			return;
		}
		const uint64 hash = HashMetaBytes(text);
		const SFileMetaState columns { EMetaState::Paired, hash };
		for (auto it = Delta.FileUpserts.rbegin(); it != Delta.FileUpserts.rend(); ++it)
		{
			if (it->MountPath == Record.FileMountPath)
			{
				it->Meta = columns;
				break;
			}
		}
		SFileUpsert row = MakeFile(GetMetaPath(Record.FileMountPath), text.Len(), EFileClass::Meta);
		row.Meta = columns;
		Delta.FileUpserts.push_back(std::move(row));
		Record.Guid = meta.Guid;
		SMetaCopy copy;
		copy.Guid = meta.Guid;
		copy.Hash = hash;
		copy.Bytes.assign(text.AsBytes().begin(), text.AsBytes().end());
		copy.SourcePath = Record.FileMountPath;
		Report.MetaBytes += copy.Bytes.size();
		++Report.Metas;
		Delta.MetaCopies.push_back(std::move(copy));
	}

	[[nodiscard]] FString RandomTexture (SRandom& Random) const
	{
		return Random.Below(100u) == 0u
			? MissingTexturePath(Random.Below(1000u))
			: GetTexturePath(Random.Below(Report.Textures));
	}

	void AddTexture (uint32 K)
	{
		SRandom random(Spec.Seed, ECategory::Texture, K);
		const FString path = GetTexturePath(K);
		Delta.FileUpserts.push_back(MakeFile(path, 1024u + random.Below(16u << 20u), EFileClass::Asset));
		SRecordUpsert record = MakeRecord(path, reflect::core_types::Get().Texture, "Texture", random);
		const int64 width = int64(64) << random.Below(8u);
		const int64 height = int64(64) << random.Below(8u);
		const int64 channels = 3 + random.Below(2u);
		record.Tags = {
			Int("Width", width),
			Int("Height", height),
			Int("Channels", channels),
			STagDecl { "HasAlpha", STagValue::FromBool(channels == 4) }
		};
		if (random.Below(200u) == 0u)
		{
			SProblemsSet problem;
			problem.Subject = path;
			problem.Source = EProblemSource::Analyze;
			SDiagnostic warning;
			warning.Severity = ESeverity::Warning;
			warning.Subject = path;
			warning.Message = "generated warning";
			problem.Diagnostics.push_back(std::move(warning));
			Delta.Problems.push_back(std::move(problem));
		}
		Add(std::move(record));
	}

	void AddRaw (uint32 K)
	{
		SRandom random(Spec.Seed, ECategory::Raw, K);
		const FString path = RawPath(K);
		Delta.FileUpserts.push_back(MakeFile(path, 4096u + random.Below(4u << 20u), EFileClass::Raw));
		Add(MakeRecord(path, reflect::core_types::Get().Raw, "Raw", random));
	}

	void AddAction (uint32 K)
	{
		SRandom random(Spec.Seed, ECategory::Action, K);
		const FString path = ActionPath(K);
		Delta.FileUpserts.push_back(MakeFile(path, 64u + random.Below(512u), EFileClass::Asset));
		SRecordUpsert record = MakeRecord(path, reflect::core_types::Get().InputAction, "Input.Legacy", random);
		STagValue kind;
		kind.Type = ETagType::Enum;   // an input action's Kind: Button or Axis
		kind.Bits = random.Below(2u);
		record.Tags = { STagDecl { "Kind", kind } };
		for (uint32 j = 1u; j <= 3u; ++j)
		{
			record.Edges.push_back(
				Edge(ActionPath((K + j * 37u) % Report.Actions), EDepFlags::Path, FString::Format("actions[{}]", j)));
		}
		Add(std::move(record));
	}

	void AddMaterial (uint32 K)
	{
		SRandom random(Spec.Seed, ECategory::Material, K);
		const FString path = GetMaterialPath(K);
		Delta.FileUpserts.push_back(MakeFile(path, 256u + random.Below(2048u), EFileClass::Asset));
		SRecordUpsert record = MakeRecord(path, reflect::core_types::Get().Material, "Material.Legacy", random);
		if (random.Below(10u) < 3u)
		{
			record.Flags = ERecordFlags::LegacyReferences;
		}
		for (uint32 slot = 0u; slot < 14u; ++slot)
		{
			FString texture = slot == 0u && K % 20u == 0u ? GetTexturePath(0u) : RandomTexture(random);
			record.Edges.push_back(Edge(
				std::move(texture), EDepFlags::Build | EDepFlags::Path, FString::Format("slots[{}].texture", slot)));
		}
		Add(std::move(record));
	}

	void AddModel (uint32 K)
	{
		SRandom random(Spec.Seed, ECategory::Model, K);
		const FString path = GetModelPath(K);
		Delta.FileUpserts.push_back(MakeFile(path, 2048u + random.Below(1u << 20u), EFileClass::Asset));
		Delta.FileUpserts.push_back(MakeFile(BinPath(K), 65536u + random.Below(64u << 20u), EFileClass::Unclaimed));
		SRecordUpsert record = MakeRecord(path, reflect::core_types::Get().Model, "Model.Gltf", random);
		int64 vertices = 0;
		int64 triangles = 0;
		for (uint32 lod = 0u; lod < 2u; ++lod)
		{
			const int64 v = 100 + random.Below(100000u);
			const int64 t = v / 2 + random.Below(1000u);
			vertices += v;
			triangles += t;
			record.SubEntries.push_back(SSubEntryDecl {
				FString::Format("mesh:{}_{}_LOD{}", Theme(K), K, lod),
				0u,
				reflect::core_types::Get().Mesh,
				ERecordFlags::None,
				{ Int("VertexCount", v), Int("TriangleCount", t) }
			});
		}
		record.Edges.push_back(
			Edge(BinPath(K), EDepFlags::Build | EDepFlags::Path | EDepFlags::Declared, "buffers[0].uri"));
		for (uint32 m = 0u; m < 2u; ++m)
		{
			const FString label = FString::Format("material:{}{}", Theme(K), m);
			record.SubEntries.push_back(
				SSubEntryDecl { label, 0u, reflect::core_types::Get().Material, ERecordFlags::None, {} });
			record.Edges.push_back(Edge(
				GetMaterialPath(random.Below(Report.Materials)), EDepFlags::Hard, FString::Format("materials[{}]", m),
				MakeSubId(label.View())));
		}
		for (uint32 m = 0u; m < 8u; ++m)
		{
			record.Edges.push_back(Edge(
				GetMaterialPath(random.Below(Report.Materials)), EDepFlags::Hard, FString::Format("variants[{}]", m)));
		}
		record.Tags = {
			Int("MeshCount", 2), Int("MaterialCount", 2), Int("ImageCount", random.Below(4u)),
			Int("VertexCount", vertices), Int("TriangleCount", triangles)
		};
		record.Companions = { BinPath(K) };
		Add(std::move(record));
	}

	void AddMap (uint32 K)
	{
		SRandom random(Spec.Seed, ECategory::Map, K);
		const FString path = MapPath(K);
		Delta.FileUpserts.push_back(MakeFile(path, 128u + random.Below(1024u), EFileClass::Asset));
		SRecordUpsert record = MakeRecord(path, reflect::core_types::Get().InputActionMap, "Input.Legacy", random);
		record.Flags = ERecordFlags::Primary;
		record.PrimaryName = FString::Format("IMC_{}_{}", Word(K), K);
		for (uint32 j = 0u; j < 4u; ++j)
		{
			const uint32 action = Report.Actions != 0u ? random.Below(Report.Actions) : 0u;
			record.Tags.push_back(
				STagDecl { "Actions.Name", STagValue::FromName(FString::Format("{}_{}", Word(action), action)) });
			record.Edges.push_back(Edge(ActionPath(action), EDepFlags::Path, FString::Format("actions[{}]", j)));
		}
		Add(std::move(record));
	}

	void AddTable (uint32 K, uint32 Rows)
	{
		SRandom random(Spec.Seed, ECategory::Table, K);
		Delta.FileUpserts.push_back(MakeFile(TablePath(K), 64u * Rows + random.Below(4096u), EFileClass::Asset));
		Add(BuildTable(K, Rows, random, Report.Textures, Types, Spec.RowType, nullptr));
	}

	void AddDataAsset (uint32 K)
	{
		SRandom random(Spec.Seed, ECategory::DataAsset, K);
		Delta.FileUpserts.push_back(MakeFile(DataAssetPath(K), 256u + random.Below(1024u), EFileClass::Asset));
		Add(BuildDataAsset(K, 5.0 + random.Below(50u), random, Report.Textures, Report.Rows, Types, Spec.bMetas));
	}
};
}


FString GetTexturePath (uint32 K)
{
	return CategoryPath("Textures", "T", K, ".png");
}

FString GetMaterialPath (uint32 K)
{
	return CategoryPath("Materials", "M", K, ".frtmat.yml");
}

FString GetModelPath (uint32 K)
{
	return CategoryPath("Models", "SM", K, ".gltf");
}

FString GetTablePath (uint32 K)
{
	return TablePath(K);
}

FString GetDataAssetPath (uint32 K)
{
	return DataAssetPath(K);
}

FString GetTableName (uint32 K)
{
	return TableName(K);
}

FString GetDataAssetName (uint32 K)
{
	return DataAssetName(K);
}

SGeneratorReport Generate (CRegistryStore& Store, const SGeneratorSpec& Spec)
{
	CGenerator generator(Store, Spec);
	return generator.Run();
}

uint32 CountGeneratedRows (const SGeneratorSpec& Spec, const std::function<bool(const SGeneratedRow&)>& Predicate)
{
	const SGeneratorReport report = PlanCounts(Spec);
	uint32 count = 0u;
	const std::function<void(const SGeneratedRow&)> visit = [&] (const SGeneratedRow& Row)
	{
		count += Predicate(Row) ? 1u : 0u;
	};
	uint32 rowsLeft = Spec.Rows;
	for (uint32 k = 0u; k < report.Tables; ++k)
	{
		const uint32 rows = rowsLeft < RowsPerTable ? rowsLeft : RowsPerTable;
		SRandom random(Spec.Seed, ECategory::Table, k);
		(void)random.Below(4096u);   // the file size, drawn first
		(void)BuildTable(k, rows, random, report.Textures, SBenchTypeIds {}, EBenchRows::Row, &visit);
		rowsLeft -= rows;
	}
	return count;
}

SRecordUpsert MakeTableRecord (
	const CBenchTypes& Types,
	uint32 K,
	uint32 Rows,
	uint32 Seed,
	uint32 TextureCount,
	EBenchRows RowType)
{
	SRandom random(Seed, ECategory::Table, K);
	(void)random.Below(4096u);
	return BuildTable(
		K, Rows, random, TextureCount, SBenchTypeIds { Types.Row, Types.RichRow, Types.Weapon, Types.RowDeferred },
		RowType, nullptr);
}

SRecordUpsert MakeDataAssetRecord (
	const CBenchTypes& Types,
	uint32 K,
	double Damage,
	uint32 Seed,
	uint32 TextureCount,
	uint32 Rows)
{
	SRandom random(Seed, ECategory::DataAsset, K);
	(void)random.Below(1024u);
	(void)random.Below(50u);
	return BuildDataAsset(
		K, Damage, random, TextureCount, Rows,
		SBenchTypeIds { Types.Row, Types.RichRow, Types.Weapon, Types.RowDeferred }, false);
}
}
