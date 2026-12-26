#include "Assets/Validation/DataValidator.h"

#include <array>
#include <mutex>
#include <optional>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/DataValidation.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Log/Log.h"
#include "Reflect/TypeRegistry.h"


/**
 * The cross-asset validator registry and its run (design §6.8 layer 3; M6 decision 30; piece V6).
 *
 * Fixed storage (ValidatorCapacity entries, no heap, like the module-release listener list), in registration order: Core's
 * validators (no image, never released) and each game module's, registered through SGameTypeRegistrar::Validators while
 * its FrtRegisterGameTypes runs, which CGameModule does behind the barrier's drain. ReleaseDataValidators forgets a
 * module's in the barrier's ReleaseModule phase (the core release listener, Engine.cpp), while its image is still mapped.
 *
 * Threads: registration and release on the main thread; a run on the main thread or on a worker of the pool the barrier
 * drains (the editor's Asset problems panel runs `validate` on one). A run copies the list under the mutex and calls the
 * validators without it, so a validator may itself use the registry's read functions; the barrier's drain is what keeps
 * a module's validator from being released under a run that copied it, as for every other job running module code.
 */
namespace frt::assets
{
namespace
{
constexpr uint32 ValidatorCapacity = 64u;


struct SRegisteredValidator
{
	const IDataValidator* Validator = nullptr;
	platform::SModuleImage Image;   // the registering module's; empty: Core's, never released
	FString Owner;                  // "Core" or the module's name, for messages
};


struct SValidatorRegistry
{
	std::mutex Mutex;
	std::array<SRegisteredValidator, ValidatorCapacity> Entries;
	uint32 Count = 0u;

	[[nodiscard]] std::optional<uint32> IndexOfLocked (const IDataValidator& Validator) const noexcept
	{
		for (uint32 i = 0u; i < Count; ++i)
		{
			if (Entries[i].Validator == &Validator)
			{
				return i;
			}
		}
		return std::nullopt;
	}

	[[nodiscard]] std::optional<uint32> IndexOfLocked (FStringView Name) const noexcept
	{
		for (uint32 i = 0u; i < Count; ++i)
		{
			if (FStringView(Entries[i].Validator->GetInfo().Name) == Name)
			{
				return i;
			}
		}
		return std::nullopt;
	}

	// Removes entry Index, keeping the others' order (the order a run calls them in).
	void RemoveLocked (uint32 Index)
	{
		for (uint32 i = Index; i + 1u < Count; ++i)
		{
			Entries[i] = std::move(Entries[i + 1u]);
		}
		--Count;
		Entries[Count] = SRegisteredValidator {};
	}
};


SValidatorRegistry& GetRegistry ()
{
	static SValidatorRegistry registry;
	return registry;
}

[[nodiscard]] bool IsSameImage (const platform::SModuleImage& A, const platform::SModuleImage& B) noexcept
{
	return A.Begin == B.Begin && A.End == B.End;
}

// The registration both entry points share: Owner names the registering module in the refusal's log line.
bool Register (const IDataValidator& Validator, const platform::SModuleImage* Image, FStringView Owner)
{
	const SDataValidatorInfo info = Validator.GetInfo();
	const FStringView name(info.Name);
	FString refusal;
	{
		SValidatorRegistry& registry = GetRegistry();
		const std::lock_guard lock(registry.Mutex);
		if (name.IsEmpty())
		{
			refusal = FString("it has no name, and DATA010 names the validator");
		}
		else if (FStringView(info.TypeName).IsEmpty())
		{
			refusal = FString("it names no type to validate");
		}
		else if (registry.IndexOfLocked(Validator).has_value())
		{
			refusal = FString("it is registered already");
		}
		else if (const std::optional<uint32> taken = registry.IndexOfLocked(name); taken.has_value())
		{
			refusal = FString::Format("the name is {}'s already", registry.Entries[*taken].Owner);
		}
		else if (registry.Count == ValidatorCapacity)
		{
			refusal = FString::Format("the validator registry holds {} validators at most", ValidatorCapacity);
		}
		else
		{
			SRegisteredValidator& entry = registry.Entries[registry.Count++];
			entry.Validator = &Validator;
			entry.Image = Image != nullptr ? *Image : platform::SModuleImage {};
			entry.Owner = FString(Owner);
			return true;
		}
	}
	// Logged without the lock: a log sink may take locks of its own.
	log::Warning(
		log::Assets, "{}: validator '{}' refused: {}", Owner, name.IsEmpty() ? FStringView("(no name)") : name,
		refusal);
	return false;
}

// SValidatorRegistrar::Register for the module SRegisterContext names (MakeValidatorRegistrar).
bool RegisterGameValidator (void* Context, const IDataValidator* Validator)
{
	const reflect::SRegisterContext& context = *static_cast<const reflect::SRegisterContext*>(Context);
	if (Validator == nullptr)
	{
		log::Warning(log::Assets, "{}: a null validator was offered and refused", context.ModuleName);
		return false;
	}
	return Register(
		*Validator, &context.Image, context.ModuleName.IsEmpty() ? FStringView("a game module") : context.ModuleName);
}


// ---- The lookup a validator reads through (SDataValidatorLookup), over one view ----

const CRegistryView& ViewOf (void* Context) noexcept
{
	return *static_cast<const CRegistryView*>(Context);
}

// The AssetId64 of a record or of a sub-entry row.
[[nodiscard]] SAssetId64 GetId64 (const SRegistryTables& Tables, SRecordId Record) noexcept
{
	return SAssetId64 {
		Record.IsSubEntry()
			? Tables.SubEntries.AssetId64[Record.Value & ~SubEntryBit]
			: Tables.Assets.AssetId64[Record.Value]
	};
}

// CRegistryView::RunText: the matches in the query's result order (the view's stable order), each by its AssetId64.
bool QueryIds (void* Context, FStringView Text, void* User, void (*OnId)(void* User, SAssetId64 Asset))
{
	const CRegistryView& view = ViewOf(Context);
	std::vector<SRecordId> records;
	if (!view.RunText(Text, records).has_value())
	{
		return false;
	}
	if (OnId != nullptr)
	{
		const SRegistryTables& tables = GetTables(view);
		for (const SRecordId record : records)
		{
			OnId(User, GetId64(tables, record));
		}
	}
	return true;
}

// The mount path of the asset or row ("<file>#<key>") that GetTag reads for the same id, a retired one too; else of the one that has
// the id now: QueryIds gives the rows of both of two files with one GUID, and a reference leads into the preferred one alone.
bool GetMountPath (void* Context, SAssetId64 Asset, FString* OutPath)
{
	const CRegistryView& view = ViewOf(Context);
	std::optional<SRecordId> record = validation::FindLookedUp(view, Asset);
	if (!record.has_value())
	{
		record = view.Find(Asset);
	}
	SAssetData data;
	if (!record.has_value() || !view.GetRecord(*record, data))
	{
		return false;
	}
	if (OutPath != nullptr)
	{
		*OutPath = std::move(data.MountPath);
	}
	return true;
}

// Layer 2's lookups (the same functions, the same view), plus the text query and the mount paths.
[[nodiscard]] SDataValidatorLookup MakeLookup (const CRegistryView& View) noexcept
{
	const reflect::SValidateLookup layer2 = validation::MakeViewLookup(View);
	SDataValidatorLookup lookup;
	lookup.Context = layer2.Context;
	lookup.FindPrimary = layer2.FindPrimary;
	lookup.FindRow = layer2.FindRow;
	lookup.GetTag = layer2.GetTag;
	lookup.Query = &QueryIds;
	lookup.GetMountPath = &GetMountPath;
	return lookup;
}


// ---- Reports: one DATA010 each ----


struct SRun
{
	const CRegistryView& View;
	FStringView ValidatorName;
	TFunctionRef<void(const SDiagnostic&)> Sink;
	uint32 Reported = 0u;
};


// Subject the record's mount path; a report about an id the view does not hold keeps an empty Subject and says which id
// in its message (the caller decides where to show it). A severity no ESeverity names is an error.
void ReportResult (void* Context, ESeverity Severity, SAssetId64 Subject, FStringView FieldPath, FStringView Message)
{
	SRun& run = *static_cast<SRun*>(Context);
	SDiagnostic result;
	result.Severity =
		static_cast<uint8>(Severity) <= static_cast<uint8>(ESeverity::Error) ? Severity : ESeverity::Error;
	result.Code = Data010;
	result.FieldPath = FString(FieldPath);
	FString path;
	if (GetMountPath(const_cast<CRegistryView*>(&run.View), Subject, &path))
	{
		result.Subject = std::move(path);
		result.Message = FString::Format("{}: {}", run.ValidatorName, Message);
	}
	else
	{
		result.Message = FString::Format(
			"{}: {} (reported on asset {:016x}, which the registry does not hold)", run.ValidatorName, Message,
			Subject.Value);
	}
	run.Sink(result);
	++run.Reported;
}
}


bool RegisterDataValidator (const IDataValidator& Validator, const platform::SModuleImage* Image)
{
	return Register(Validator, Image, Image != nullptr ? FStringView("a module") : FStringView("Core"));
}

SValidatorRegistrar MakeValidatorRegistrar (const reflect::SRegisterContext& Context)
{
	return SValidatorRegistrar { const_cast<reflect::SRegisterContext*>(&Context), &RegisterGameValidator };
}

void ReleaseDataValidators (const platform::SModuleImage& Image)
{
	if (Image.Begin == Image.End)
	{
		return;   // a barrier that unloads no code (GameModule.h)
	}
	SValidatorRegistry& registry = GetRegistry();
	const std::lock_guard lock(registry.Mutex);
	for (uint32 i = registry.Count; i-- > 0u;)
	{
		const SRegisteredValidator& entry = registry.Entries[i];
		const bool bCore = entry.Image.Begin == entry.Image.End;
		if (!bCore && (IsSameImage(entry.Image, Image) || Image.Contains(entry.Validator)))
		{
			registry.RemoveLocked(i);
		}
	}
}

uint32 GetDataValidatorCount () noexcept
{
	SValidatorRegistry& registry = GetRegistry();
	const std::lock_guard lock(registry.Mutex);
	return registry.Count;
}

uint32 RunDataValidators (const CRegistryView& View, TFunctionRef<void(const SDiagnostic&)> Sink)
{
	std::array<const IDataValidator*, ValidatorCapacity> validators {};
	uint32 count = 0u;
	{
		SValidatorRegistry& registry = GetRegistry();
		const std::lock_guard lock(registry.Mutex);
		for (; count < registry.Count; ++count)
		{
			validators[count] = registry.Entries[count].Validator;
		}
	}
	const SDataValidatorLookup lookup = MakeLookup(View);
	uint32 reported = 0u;
	for (uint32 i = 0u; i < count; ++i)
	{
		const SDataValidatorInfo info = validators[i]->GetInfo();
		SRun run { View, FStringView(info.Name), Sink };
		SDataValidateContext context;
		context.Context = &run;
		context.ReportFn = &ReportResult;
		validators[i]->Validate(lookup, context);
		reported += run.Reported;
	}
	return reported;
}
}
