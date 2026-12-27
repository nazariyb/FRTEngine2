#include "Assets/Pipeline/BuildServiceImpl.h"

#include <algorithm>
#include <cstring>

#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/BuildSystem.h"
#include "Assets/ByteStream.h"
#include "Assets/KeyWriter.h"
#include "Assets/MountPaths.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Pipeline/RecordBuildPlan.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryTables.h"


namespace frt::assets
{
namespace
{
using binary::CByteReader;

// The DDC bucket of every Translate step's values (§7.1).
constexpr FStringLiteral kIntermediateBucket = "Intermediate";

// The Translate value most steps of a model or a table are fed by: ModelIntermediateValue (Builders/ModelIntermediate.h), the
// CSV importer's tree. A model's names its model, so a step that keys it needs no record of its own in its key; a table's
// names nothing of its file (MakeKeyBlob's Declared).
constexpr FStringLiteral kTranslateIntermediateName = "Intermediate";

// The record of a KeyBlob that holds what tells two builds apart that nothing else in the key does, and its field for the
// nonce of the file's meta.
constexpr FStringLiteral kDiscriminatorsRecord = "Discriminators";
constexpr FStringLiteral kRebuildNonceField = "RebuildNonce";

// ---------------- A recorded KeyBlob's Settings record (M8 decision 25) ----------------

// Nesting a KeyBlob of a real builder never comes near; deeper is taken for damage.
constexpr uint32 kMaxKeyBlobDepth = 32u;

bool SkipKeyRecord (CByteReader& Reader, uint32 Depth);

// Skips one value of Type in Assets/KeyWriter.h's frozen format; false when it runs past the end, nests too deep or has a
// type the format does not have.
bool SkipKeyValue (CByteReader& Reader, uint8 Type, uint32 Depth)
{
	std::span<const uint8> bytes;
	switch (static_cast<EKeyFieldType>(Type))
	{
		case EKeyFieldType::Str:
		case EKeyFieldType::Enum:
		case EKeyFieldType::Bytes: return Reader.ReadSized(bytes);
		case EKeyFieldType::Guid: return Reader.ReadSpan(16u, bytes);
		case EKeyFieldType::Record: return SkipKeyRecord(Reader, Depth + 1u);
		case EKeyFieldType::Hash160: return Reader.ReadSpan(20u, bytes);
		case EKeyFieldType::U64:
		case EKeyFieldType::I64:
		case EKeyFieldType::F64: return Reader.ReadSpan(8u, bytes);
		case EKeyFieldType::Bool: return Reader.ReadSpan(1u, bytes);
		case EKeyFieldType::F32: return Reader.ReadSpan(4u, bytes);
	}
	return false;
}

bool SkipKeyRecord (CByteReader& Reader, uint32 Depth)
{
	uint64 count = 0u;
	if (Depth > kMaxKeyBlobDepth || !Reader.ReadVarint(count) || count > Reader.GetRemaining())
	{
		return false;
	}
	for (uint64 i = 0u; i < count; ++i)
	{
		uint8 type = 0u;
		std::span<const uint8> name;
		if (!Reader.ReadU8(type) || !Reader.ReadSized(name) || !SkipKeyValue(Reader, type, Depth))
		{
			return false;
		}
	}
	return true;
}

// Moves Reader from the start of a record (its field count, then its fields) to the value of its field Name of Type; false
// when it has no such field or does not parse.
bool SeekKeyField (CByteReader& Reader, FStringView Name, EKeyFieldType Type)
{
	uint64 count = 0u;
	if (!Reader.ReadVarint(count) || count > Reader.GetRemaining())
	{
		return false;
	}
	for (uint64 i = 0u; i < count; ++i)
	{
		uint8 type = 0u;
		std::span<const uint8> name;
		if (!Reader.ReadU8(type) || !Reader.ReadSized(name))
		{
			return false;
		}
		if (type == static_cast<uint8>(Type)
			&& FStringView(reinterpret_cast<const char*>(name.data()), static_cast<uint32>(name.size())) == Name)
		{
			return true;
		}
		if (!SkipKeyValue(Reader, type, 0u))
		{
			return false;
		}
	}
	return false;
}

hash::SContentHash ToHash (const platform::SCodeStamp& Stamp) noexcept
{
	hash::SContentHash hash;
	static_assert(sizeof(hash.Bytes) == sizeof(Stamp.Bytes));
	std::memcpy(hash.Bytes, Stamp.Bytes, sizeof(hash.Bytes));
	return hash;
}

/**
 * The resolved settings record of a Translate step (M9a decision 12; §7.4 "Settings"): one generic writer for any importer's
 * settings type. Every field whose value is not its C++ default (SSettingsField::Default, the text the rules engine
 * normalises values to) is written under its name - baseline-omitted, so a field added later keeps every old key - an enum by
 * its entry's name, a whole number, a floating-point value and a boolean typed; a value that does not read as its kind keys as
 * its text (the step fails on it, and a fixed text keeps that failure).
 */
void WriteResolvedSettings (const SResolvedSettings& Settings, CKeyWriter& Key)
{
	if (Settings.Table == nullptr)
	{
		return;
	}
	for (const SSettingValue& value : Settings.Values)
	{
		if (value.Field >= Settings.Table->Fields.size())
		{
			continue;
		}
		const SSettingsField& field = Settings.Table->Fields[value.Field];
		const FStringView text = value.Text;
		if (text == field.Default.View())
		{
			continue;
		}
		switch (field.Kind)
		{
			case ETagType::Enum: Key.WriteEnum(field.Name, text); break;
			case ETagType::Int64:
				if (const std::optional<int64> number = text.ToInt64())
				{
					Key.WriteI64(field.Name, *number);
				}
				else
				{
					Key.WriteStr(field.Name, text);
				}
				break;
			case ETagType::Double:
				if (const std::optional<double> number = text.ToDouble())
				{
					Key.WriteF64(field.Name, *number);
				}
				else
				{
					Key.WriteStr(field.Name, text);
				}
				break;
			case ETagType::Bool:
				if (const std::optional<bool> flag = text.TryParseBool())
				{
					Key.WriteBool(field.Name, *flag);
				}
				else
				{
					Key.WriteStr(field.Name, text);
				}
				break;
			default: Key.WriteStr(field.Name, text); break;
		}
	}
}
}


namespace build_service
{
std::optional<std::span<const uint8>> FindKeyBlobRecord (std::span<const uint8> Blob, FStringView Name)
{
	CByteReader reader(Blob);
	if (!SeekKeyField(reader, Name, EKeyFieldType::Record))
	{
		return std::nullopt;
	}
	const size_t start = reader.GetPosition();
	if (!SkipKeyRecord(reader, 0u))
	{
		return std::nullopt;
	}
	return Blob.subspan(start, reader.GetPosition() - start);
}

std::optional<FString> FindKeyRecordString (std::span<const uint8> Record, FStringView Name)
{
	CByteReader reader(Record);
	std::span<const uint8> text;
	if (!SeekKeyField(reader, Name, EKeyFieldType::Str) || !reader.ReadSized(text))
	{
		return std::nullopt;
	}
	return FString(FStringView(reinterpret_cast<const char*>(text.data()), static_cast<uint32>(text.size())));
}

std::optional<SGuid> FindKeyBlobNonce (std::span<const uint8> Blob)
{
	const std::optional<std::span<const uint8>> discriminators = FindKeyBlobRecord(Blob, kDiscriminatorsRecord);
	if (!discriminators)
	{
		return std::nullopt;
	}
	CByteReader reader(*discriminators);
	SGuid nonce;
	std::span<const uint8> bytes;
	if (!SeekKeyField(reader, kRebuildNonceField, EKeyFieldType::Guid) || !reader.ReadSpan(sizeof(nonce.Bytes), bytes))
	{
		return std::nullopt;
	}
	std::memcpy(nonce.Bytes, bytes.data(), sizeof(nonce.Bytes));
	return nonce;
}

std::optional<std::vector<uint8>> MakeKeyBlob (
	const SKeyParts& Parts,
	const IAssetBuilder* Builder,
	const SResolvedSettings& Settings,
	const hash::SContentHash* SourceHash,
	uint64 SourceSize,
	SBuilderKeyVersion& OutVersion,
	FString* OutError,
	std::optional<std::span<const uint8>> RecordedSettings,
	std::span<const SDeclaredValue> Declared,
	const SToolKey* Tool,
	const std::optional<SGuid>& RebuildNonce)
{
	CKeyWriter key;
	bool bDiscriminators = false;
	if (Parts.bTranslate)
	{
		// The fields WriteBuilderKeyHeader writes, with the version the Translate step's lookup gives.
		if (!FindTranslateKeyVersion(Parts.Builder, OutVersion, OutError))
		{
			return std::nullopt;
		}
		key.WriteStr("Builder", Parts.Builder);
		key.WriteGuid("Version", OutVersion.Version);
		key.WriteGuid("BuildSystem", BuildSystemVersion);
		bDiscriminators = OutVersion.bLocalOnly;
	}
	else if (Parts.Origin == EBuilderOrigin::Core)
	{
		OutVersion = WriteBuilderKeyHeader(key, Parts.Builder);
		bDiscriminators = OutVersion.bLocalOnly;
	}
	else
	{
		OutVersion = SBuilderKeyVersion {};
		OutVersion.Version = Parts.ModuleVersion;
		OutVersion.bLocalOnly = true;   // never shareable until a template ships the prebuild source hash (decision 55)
		key.WriteStr("Builder", Parts.Builder);
		key.WriteGuid("Version", Parts.ModuleVersion);
		key.WriteGuid("BuildSystem", BuildSystemVersion);
		bDiscriminators = true;
	}
	if (bDiscriminators || RebuildNonce)
	{
		key.BeginRecord(kDiscriminatorsRecord);
		if (bDiscriminators && Parts.Origin == EBuilderOrigin::Core)
		{
			WriteLocalSourceDiscriminator(key, OutVersion);
		}
		else if (bDiscriminators)
		{
			key.WriteHash160("ModuleCodeStamp", ToHash(Parts.CodeStamp));
		}
		if (RebuildNonce)
		{
			key.WriteGuid(kRebuildNonceField, *RebuildNonce);
		}
		key.EndRecord();
	}
	if (Parts.Facet == ETargetFacet::Rhi)
	{
		key.BeginRecord("Target");
		key.WriteStr("Rhi", Parts.TargetRhi);
		key.EndRecord();
	}
	else if (Parts.Facet == ETargetFacet::Platform)
	{
		key.BeginRecord("Target");
		key.WriteStr("Name", Parts.TargetName);
		key.EndRecord();
	}
	STargetView view;
	view.Rhi = Parts.TargetRhi;
	view.Name = Parts.TargetName;
	key.BeginRecord("Settings");
	if (!RecordedSettings)
	{
		if (Builder != nullptr)
		{
			Builder->WriteKeySettings(Settings, view, key);
		}
		else
		{
			WriteResolvedSettings(Settings, key);
		}
	}
	key.EndRecord();
	if (Tool != nullptr && Tool->Identity != nullptr)
	{
		key.BeginRecord("Tool");
		key.WriteStr("Name", Tool->Name);
		key.WriteStr("Version", Tool->Identity->Version);
		key.WriteStr("Host", GetTargetDesc(GetCurrentTarget()).Platform);
		key.WriteHash160("ScriptHash", Tool->Identity->ScriptHash);
		key.WriteGuid("BridgeVersion", Tool->Identity->BridgeVersion);
		key.EndRecord();
	}
	if (SourceHash != nullptr)
	{
		key.BeginRecord("Source");
		key.WriteHash160("Hash", *SourceHash);
		key.WriteU64("Size", SourceSize);
		key.EndRecord();
	}
	if (Parts.bTranslate)
	{
		key.WriteStr("Path", Parts.Path);   // where its source's relative names resolve, and the file its output may name (above)
	}
	const auto isIntermediate = [] (const SDeclaredValue& Value)
	{
		return Value.Name.View() == FStringView(kTranslateIntermediateName);
	};
	const bool bKeysRecord = Parts.DeclaredRecord.IsValid()
		&& (Parts.bSelfRelative || std::none_of(Declared.begin(), Declared.end(), isIntermediate));
	if (!Declared.empty() || bKeysRecord)
	{
		key.BeginRecord("Declared");
		if (bKeysRecord)
		{
			key.WriteU64("Record", Parts.DeclaredRecord.Value);
		}
		for (const SDeclaredValue& value : Declared)
		{
			key.BeginRecord(FString::Format("Translate:{}", value.Name).View());
			key.WriteHash160("Hash", value.Hash);
			key.WriteU64("Size", value.Size);
			key.EndRecord();
		}
		key.EndRecord();
	}
	if (!Parts.Label.IsEmpty())
	{
		key.WriteStr("Label", Parts.Label);
	}
	if (!Parts.Schema.empty())
	{
		key.BeginRecord("Schema");
		for (const SKeySchema& schema : Parts.Schema)
		{
			key.BeginRecord(schema.Name);
			key.WriteHash160("SchemaHash", schema.Record.SchemaHashCook);
			key.WriteHash160("DefaultsHash", schema.Record.DefaultsHash);
			key.WriteHash160("LayoutHash", schema.Record.LayoutHash);
			if (schema.ReadRules.IsValid())
			{
				key.WriteHash160("ReadRules", schema.ReadRules);
			}
			key.EndRecord();
		}
		key.EndRecord();
	}
	std::optional<std::vector<uint8>> blob = key.Finish(OutError);
	if (!blob || !RecordedSettings)
	{
		return blob;
	}
	// The empty Settings record written above, replaced by the recorded one.
	const std::optional<std::span<const uint8>> empty = FindKeyBlobRecord(*blob, "Settings");
	if (!empty)
	{
		if (OutError != nullptr)
		{
			*OutError = "the key has no Settings record to take the recorded one";
		}
		return std::nullopt;
	}
	const size_t at = static_cast<size_t>(empty->data() - blob->data());
	std::vector<uint8> spliced;
	spliced.reserve(blob->size() - empty->size() + RecordedSettings->size());
	spliced.insert(spliced.end(), blob->begin(), blob->begin() + static_cast<ptrdiff_t>(at));
	spliced.insert(spliced.end(), RecordedSettings->begin(), RecordedSettings->end());
	spliced.insert(spliced.end(), blob->begin() + static_cast<ptrdiff_t>(at + empty->size()), blob->end());
	return spliced;
}
}


CBuildService::SImpl::SPlanResult CBuildService::SImpl::MakePlan (
	SAssetId64 Id,
	EStepKind Kind,
	std::optional<EBuildPriority> Escalation)
{
	SPlanResult result;
	const CRegistryView& view = Desc.Registry->Live();
	const std::optional<SRecordId> record = view.Find(Id);
	SAssetData data;
	if (!record || !view.GetRecord(*record, data))
	{
		if (!Desc.Registry->IsInitialScanComplete())
		{
			result.bNotYet = true;
		}
		else
		{
			result.Failure = FString::Format("asset {} is not in the registry", ToHex64(Id.Value));
		}
		return result;
	}
	// The asset record whose file and importer the (sub)asset belongs to.
	const SRecordId owner = view.GetOwner(*record);
	SAssetData ownerData;
	if (!view.GetRecord(owner, ownerData))
	{
		result.Failure = FString::Format("{} has no asset record", data.MountPath);
		return result;
	}
	// The importer's builds, over its record as Analyze described it (M9c decision 37: the one plan of a record).
	SRecordBuildPlan recordPlan;
	const bool bPlanned = GetRecordBuildPlan(view, owner, ownerData, recordPlan);
	if ((bPlanned || recordPlan.bNotYet) && Escalation && HasAnyFlags(ownerData.Flags, ERecordFlags::LabelsPending)
		&& AreLabelsNotFound(view, owner, ownerData))
	{
		// The cross-piece review's N1: its export succeeded for the file and its inputs as they are, and its re-analysis did
		// not find the labels (a label index key the reader computes otherwise, a record evicted in between). Without labels,
		// waiting would wait for good (and plan the Translate again at every registry commit); with the labels it kept from
		// an earlier export (the XF3 review's Codex 4), those may name what the file no longer holds, and AssetTool would
		// build them as if current. Either way the plan fails, saying so, until the file, its inputs or its settings change,
		// or a Retry exports it again.
		result.Failure = FString::Format(
			"{}: its export succeeded but its labels were not found by its re-analysis", data.MountPath);
		result.bLabelsNotFound = true;
		return result;
	}
	if (!bPlanned)
	{
		result.Failure = FString::Format("{}: {}", data.MountPath, recordPlan.Failure);
		result.bNoBuild = recordPlan.bNoBuild;
		result.bNotYet = recordPlan.bNotYet;
		if (recordPlan.bNotYet && Escalation)
		{
			// Decision 30: the labels wait for the record's Translate step - asked for at the request's priority (inside the
			// scheduler's resolve EnsureTranslate defers the call to the next commit point, S0-8) - until it fails.
			const SAssetId64 recordId = ownerData.Id64;
			const FString mountPath = FString(data.MountPath);
			if (EnsureTranslate(recordId, *Escalation) == EEnsureResult::Failed)
			{
				const auto failure = UpstreamFailures.find(MakeTranslateKey(recordId));
				result.bNotYet = false;
				result.Failure = FString::Format(
					"{}: its labels waited for its Translate step, which failed{}{}", mountPath,
					failure != UpstreamFailures.end() ? ": " : "",
					failure != UpstreamFailures.end() ? failure->second.View() : FStringView());
			}
		}
		return result;
	}
	const SImporterDesc* const importer = recordPlan.Importer;
	const reflect::TypeId rowType =
		recordPlan.Analysis.SubEntries.empty() ? reflect::InvalidTypeId : recordPlan.Analysis.SubEntries.front().Type;
	const std::vector<SBuildRequest>& builds = recordPlan.Builds;
	const SBuildRequest* request = nullptr;
	for (const SBuildRequest& build : builds)
	{
		if (build.SubId == data.Id.SubId)
		{
			request = &build;
			break;
		}
	}
	if (request == nullptr)
	{
		result.Failure = FString::Format("{}: its importer {} names no build for it", data.MountPath, importer->Name);
		result.bNoBuild = true;
		return result;
	}
	const std::optional<SRegisteredBuilder> builder = CBuilderRegistry::Get().Find(request->Builder);
	if (!builder)
	{
		result.Failure = FString::Format("{}: no builder named '{}' is registered", data.MountPath, request->Builder);
		return result;
	}
	const SAssetBuilderInfo& info = builder->Builder->GetInfo();
	const STargetDesc& target = GetTargetDesc(Desc.Target);
	if (info.bNeedsRhi && FStringView(target.Rhi) == "None")
	{
		result.Failure = FString::Format(
			"{}: the {} builder needs an RHI, and target {} has none", data.MountPath, info.Name, target.Name);
		result.bNoBuild = true;
		return result;
	}

	auto run = std::make_shared<SStepRun>();
	SStepPlan& plan = run->Plan;
	plan.Kind = Kind;
	plan.Id = Id;
	plan.AssetMountPath = data.MountPath;
	plan.FileMountPath = ownerData.MountPath;
	plan.RecordType = ownerData.Type;
	plan.Builder = builder->Builder;
	plan.BuilderInfo = info;
	plan.Bucket = info.Bucket;
	const SSettingsSchema* const settingsSchema = importer->GetSettings();
	plan.bImporterHasSettings = settingsSchema != nullptr;
	plan.bAllAnalyzeRelevant = settingsSchema != nullptr && settingsSchema->bAllAnalyzeRelevant;
	plan.AnalyzeStamp = GetTables(view).Assets.AnalyzeStamp[owner.Value];
	plan.ImporterName = FString(importer->Name);
	plan.Rules = &Desc.Registry->GetRules();
	plan.Mounts = &Desc.Registry->GetMounts();
	plan.View = Desc.Registry->Acquire();
	plan.Stamp = Desc.Registry->GetRevision();
	plan.bScanComplete = Desc.Registry->IsInitialScanComplete();
	plan.Ddc = Desc.Ddc;
	plan.Heap = &GetHeap();
	plan.Journal = bLogsOpen && !bQuiesced ? &Journal : nullptr;
	plan.DamagedUpstreams = &DamagedUpstreams;
	plan.VerifyPercent = Desc.VerifyPercent;
	plan.ReadSourceHook = &ReadSourceHook;
	plan.UpstreamCommits = &UpstreamCommits;
	plan.BuilderName = FString(info.Name);
	plan.RecordId = ownerData.Id64;
	if (const FString translateBuilder = GetTranslateBuilder(*importer); !translateBuilder.IsEmpty())
	{
		// M9a decision 12: the record has a Translate step, whose intermediate feeds its steps (§7.4: no Source record).
		plan.TranslateKey = MakeTranslateKey(ownerData.Id64);
		plan.TranslateStepText =
			SBuildStepId { ownerData.Id.Guid.ToString(), translateBuilder, FString(), FString() }.ToString();
		plan.bKeySource = false;
	}

	plan.Asset.Id = data.Id;
	plan.Asset.Id64 = Id;
	plan.Asset.AssetType = data.AssetType;
	plan.Asset.Type = data.Type;
	plan.Asset.RowType = ownerData.AssetType == EAssetTypeIndex::DataTable ? rowType : reflect::InvalidTypeId;

	SKeyParts& parts = plan.KeyParts;
	parts.Builder = info.Name;
	parts.Origin = builder->Origin;
	parts.ModuleVersion = info.Version;
	parts.CodeStamp = builder->CodeStamp;
	parts.Facet = info.Facet;
	const STargetView targetView = MakeTargetView(Desc.Target, info.Facet);
	parts.TargetRhi = targetView.Rhi;
	parts.TargetName = targetView.Name;
	if (data.Id.SubId != 0u)
	{
		parts.Label = data.Name;
	}
	if (!plan.TranslateKey.IsEmpty())
	{
		parts.DeclaredRecord = ownerData.Id64;   // keyed when it keys no intermediate (MakeKeyBlob's Declared)
	}
	if (IsDataAssetKind(ownerData.AssetType) || ownerData.AssetType == EAssetTypeIndex::DataTable)
	{
		parts.DeclaredRecord = ownerData.Id64;
		parts.bSelfRelative = true;
		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		const reflect::TypeId schemaTypes[] = {
			IsDataAssetKind(ownerData.AssetType) ? ownerData.Type : reflect::InvalidTypeId,
			plan.Asset.RowType
		};
		for (const reflect::TypeId type : schemaTypes)
		{
			if (const reflect::STypeInfo* const typeInfo = type != reflect::InvalidTypeId ? types.Get(type) : nullptr)
			{
				parts.Schema.push_back(
					SKeySchema { FString(typeInfo->Name), typeInfo->Schema, HashReadRules(types, *typeInfo) });
			}
		}
	}

	// The step (§7.4 "BuildState storage"): one per (sub)asset, builder, label and facet value.
	plan.Step.Asset = data.Id.Guid.ToString();
	if (data.Id.SubId != 0u)
	{
		plan.Step.Asset.AppendFormat("#{}", ToHex64(data.Id.SubId));
	}
	plan.Step.Builder = info.Name;
	plan.Step.Label = parts.Label;
	plan.Step.Target = info.Facet == ETargetFacet::Rhi ? parts.TargetRhi
		: info.Facet == ETargetFacet::Platform ? parts.TargetName
		: FString();
	plan.StepText = plan.Step.ToString();
	plan.Asset.MountPath = plan.AssetMountPath;

	// The source file, as the registry knows it.
	if (const std::optional<uint32> fileRow = view.FindFileExact(ownerData.MountPath))
	{
		SFileData file;
		if (view.GetFile(*fileRow, file))
		{
			plan.FileSize = file.Size;
			plan.FileTime = file.MTime;
			plan.FileIdentity = file.Identity;
		}
	}
	if (const std::optional<std::filesystem::path> path = Desc.Registry->GetMounts().FromMountPath(ownerData.MountPath))
	{
		plan.SourcePath = *path;
	}
	else
	{
		result.Failure = FString::Format("{}: its file is in no mount", ownerData.MountPath);
		return result;
	}

	if (const auto entry = Entries.find(plan.StepText); entry != Entries.end())
	{
		plan.Previous = entry->second;
	}
	if (const auto crashed = Crashed.find(plan.StepText); crashed != Crashed.end())
	{
		plan.bCrashed = true;
		plan.CrashedKey = crashed->second;
	}
	result.Run = std::move(run);
	return result;
}

CBuildService::SImpl::SPlanResult CBuildService::SImpl::MakeTranslatePlan (SAssetId64 RecordId)
{
	SPlanResult result;
	const CRegistryView& view = Desc.Registry->Live();
	const std::optional<SRecordId> record = view.Find(RecordId);
	SAssetData data;
	if (!record || !view.GetRecord(*record, data) || data.Id.SubId != 0u)
	{
		result.bNotYet = !Desc.Registry->IsInitialScanComplete();
		result.Failure = FString::Format("record {} is not in the registry", ToHex64(RecordId.Value));
		return result;
	}
	const FStringView importerName = view.GetImporterName(*record);
	const SImporterDesc* const importer = FindImporter(importerName);
	const IAssetImporter* const implementation = importer != nullptr ? FindImporterImplementation(*importer) : nullptr;
	const FString translateBuilder = importer != nullptr ? GetTranslateBuilder(*importer) : FString();
	if (implementation == nullptr || translateBuilder.IsEmpty())
	{
		result.Failure = FString::Format("{}: its importer '{}' has no Translate step", data.MountPath, importerName);
		result.bNoBuild = true;
		return result;
	}

	auto run = std::make_shared<SStepRun>();
	SStepPlan& plan = run->Plan;
	plan.Kind = EStepKind::Store;
	plan.Id = RecordId;
	plan.RecordId = RecordId;
	plan.AssetMountPath = data.MountPath;
	plan.FileMountPath = data.MountPath;
	plan.RecordType = data.Type;
	plan.Translator = implementation;
	plan.BuilderName = translateBuilder;
	plan.Bucket = kIntermediateBucket;
	plan.ToolName = FString(GetExternalTool(*importer));   // M9c decision 51: the one reader of the tool column
	plan.ToolSettings = ToolSettingsGiven;
	plan.ToolsInFlight = &ToolsInFlight;
	plan.ToolsAborted = &bToolsAborted;
	plan.ToolsHeld = &bToolsHeld;
	const SSettingsSchema* const settingsSchema = importer->GetSettings();
	plan.bImporterHasSettings = settingsSchema != nullptr;
	plan.bAllAnalyzeRelevant = settingsSchema != nullptr && settingsSchema->bAllAnalyzeRelevant;
	plan.AnalyzeStamp = GetTables(view).Assets.AnalyzeStamp[record->Value];
	plan.ImporterName = FString(importer->Name);
	plan.Rules = &Desc.Registry->GetRules();
	plan.Mounts = &Desc.Registry->GetMounts();
	plan.View = Desc.Registry->Acquire();
	plan.Stamp = Desc.Registry->GetRevision();
	plan.bScanComplete = Desc.Registry->IsInitialScanComplete();
	plan.Ddc = Desc.Ddc;
	plan.Heap = &GetHeap();
	plan.Journal = bLogsOpen && !bQuiesced ? &Journal : nullptr;
	plan.DamagedUpstreams = &DamagedUpstreams;
	plan.VerifyPercent = VerifiedTranslates.contains(RecordId) ? 0.0f : Desc.VerifyPercent;
	plan.ReadSourceHook = &ReadSourceHook;
	plan.UpstreamCommits = &UpstreamCommits;

	plan.Asset.Id = data.Id;
	plan.Asset.Id64 = RecordId;
	plan.Asset.AssetType = data.AssetType;
	plan.Asset.Type = data.Type;
	plan.Asset.MountPath = plan.AssetMountPath;

	SKeyParts& parts = plan.KeyParts;
	parts.Builder = translateBuilder;
	parts.bTranslate = true;
	parts.Origin = EBuilderOrigin::Core;
	parts.Facet = ETargetFacet::None;   // a Translate step's outputs never depend on the cook target (§7.13)
	parts.Path = data.MountPath;        // its relative names resolve in its folder, and its output may name the file (MakeKeyBlob)

	plan.Step.Asset = data.Id.Guid.ToString();
	plan.Step.Builder = translateBuilder;
	plan.StepText = plan.Step.ToString();

	if (const std::optional<uint32> fileRow = view.FindFileExact(data.MountPath))
	{
		SFileData file;
		if (view.GetFile(*fileRow, file))
		{
			plan.FileSize = file.Size;
			plan.FileTime = file.MTime;
			plan.FileIdentity = file.Identity;
		}
	}
	if (const std::optional<std::filesystem::path> path = Desc.Registry->GetMounts().FromMountPath(data.MountPath))
	{
		plan.SourcePath = *path;
	}
	else
	{
		result.Failure = FString::Format("{}: its file is in no mount", data.MountPath);
		return result;
	}
	if (const auto entry = Entries.find(plan.StepText); entry != Entries.end())
	{
		plan.Previous = entry->second;
	}
	if (const auto crashed = Crashed.find(plan.StepText); crashed != Crashed.end())
	{
		plan.bCrashed = true;
		plan.CrashedKey = crashed->second;
		if (const auto why = CrashedWhy.find(plan.StepText); why != CrashedWhy.end())
		{
			plan.CrashedWhy = why->second;
		}
	}
	if (const auto state = Translates.find(RecordId); state != Translates.end())
	{
		plan.bRetry = state->second.Retry == ETranslateRetry::Armed || state->second.Retry == ETranslateRetry::Running;
		plan.bBypass = state->second.bBypass;
		plan.bDeleteRecord = state->second.bDeleteRecord;
		plan.DeleteBucket = state->second.DeleteBucket;
		plan.DeleteKey = state->second.DeleteKey;
		plan.Repair = state->second.Repair;
	}
	result.Run = std::move(run);
	return result;
}
}
