#include "Reflect/SchemaLock.h"

#include <algorithm>
#include <optional>
#include <span>
#include <utility>

#include "Enum.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TypeRegistry.h"


namespace frt::reflect
{
namespace
{
constexpr FStringLiteral RootKeys[] = { "FormatVersion", "Module", "Types" };
constexpr FStringLiteral TypeKeys[] = {
	"Kind", "Role", "Version", "Base", "FormerNames", "Entries", "EntryFormerNames", "Fields"
};
// The module name of Core's types (CTypeRegistry's): its lock is written with `schema-lock --update --engine`.
constexpr FStringLiteral CoreLockModule = "Core";
constexpr FStringLiteral FieldKeys[] = { "Kind", "Elements", "Keyed", "Type", "FormerNames" };

constexpr SEmitRule LockRules[] = {
	{ .Path = "", .KeyOrder = RootKeys, .bKeyOrderOnly = true },
	{ .Path = "Types", .bSortKeys = true },
	{ .Path = "Types.*", .KeyOrder = TypeKeys, .bKeyOrderOnly = true },
	{ .Path = "Types.*.FormerNames", .bFlow = true },
	{ .Path = "Types.*.Entries", .bFlow = true },
	{ .Path = "Types.*.EntryFormerNames", .bSortKeys = true },
	{ .Path = "Types.*.EntryFormerNames.*", .bFlow = true },
	{ .Path = "Types.*.Fields", .bSortKeys = true },
	{ .Path = "Types.*.Fields.*", .KeyOrder = FieldKeys, .bFlow = true, .bKeyOrderOnly = true },
};

[[nodiscard]] bool IsNamedKind (EKind Kind) noexcept
{
	return Kind == EKind::Struct || Kind == EKind::Enum || Kind == EKind::Flags || Kind == EKind::Custom;
}

// A document names a type of these roles in `$type` or `$rowType`: its name is serialized.
[[nodiscard]] bool IsDocumentNamedRole (ETypeRole Role) noexcept
{
	return Role == ETypeRole::DataAsset || Role == ETypeRole::TableRow;
}

[[nodiscard]] bool Contains (const std::vector<FString>& Names, FStringView Name) noexcept
{
	return std::any_of(Names.begin(), Names.end(), [&] (const FString& Each) { return Each.View() == Name; });
}


// ---- Building the live lock ----

void AppendFields (
	const CTypeRegistry& Registry,
	const STypeInfo& Info,
	uint32 Depth,
	std::vector<SSchemaLockField>& Out)
{
	// A base chain longer than the registry has types is a cycle the registry refused; never loop on one.
	if (Info.Base != InvalidTypeId && Depth < CTypeRegistry::MaxTypes)
	{
		if (const STypeInfo* base = Registry.Get(Info.Base))
		{
			AppendFields(Registry, *base, Depth + 1u, Out);
		}
	}
	for (const SFieldInfo& field : Info.Fields)
	{
		if (HasAnyFlags(field.Flags, EFieldFlags::Transient) || field.Type == InvalidTypeId)
		{
			continue;
		}
		SSchemaLockField entry;
		entry.Name = FString(field.Name);
		entry.Keyed = FString(field.KeyField);
		for (const FStringView former : field.FormerNames)
		{
			entry.FormerNames.emplace_back(former);
		}
		const STypeInfo* type = Registry.Get(field.Type);
		if (type != nullptr)
		{
			entry.Type = FString(type->Name);
		}
		for (uint32 level = 0u; type != nullptr && level < CTypeRegistry::MaxTypes; ++level)
		{
			entry.Kinds.push_back(type->Kind);
			if (!detail::IsContainerKind(type->Kind))
			{
				break;
			}
			type = Registry.Get(type->Element);
		}
		if (entry.Kinds.empty())
		{
			entry.Kinds.push_back(EKind::Struct);
		}
		Out.push_back(std::move(entry));
	}
}

void SortFields (std::vector<SSchemaLockField>& Fields)
{
	std::stable_sort(
		Fields.begin(), Fields.end(),
		[] (const SSchemaLockField& A, const SSchemaLockField& B) { return A.Name.View() < B.Name.View(); });
}

void SortNames (std::vector<FString>& Names)
{
	std::sort(Names.begin(), Names.end(), [] (const FString& A, const FString& B) { return A.View() < B.View(); });
}

void SortEntryFormerNames (std::vector<SSchemaLockEntryFormerNames>& Entries)
{
	std::stable_sort(
		Entries.begin(), Entries.end(), [] (const SSchemaLockEntryFormerNames& A, const SSchemaLockEntryFormerNames& B)
	{
		return A.Entry.View() < B.Entry.View();
	});
}

// The former names a lock holds for an entry of Type (empty for none).
[[nodiscard]] std::span<const FString> GetEntryFormerNames (const SSchemaLockType& Type, FStringView Entry) noexcept
{
	for (const SSchemaLockEntryFormerNames& entry : Type.EntryFormerNames)
	{
		if (entry.Entry.View() == Entry)
		{
			return entry.FormerNames;
		}
	}
	return {};
}

// The entry of Type a text names: the entry of that name, else the entry that lists it among its former names (FindEnumEntry's
// order); empty when none does.
[[nodiscard]] FStringView MatchEntry (const SSchemaLockType& Type, FStringView Text) noexcept
{
	for (const FString& entry : Type.Entries)
	{
		if (entry.View() == Text)
		{
			return entry.View();
		}
	}
	for (const SSchemaLockEntryFormerNames& entry : Type.EntryFormerNames)
	{
		if (std::any_of(
			entry.FormerNames.begin(), entry.FormerNames.end(), [Text] (const FString& F) { return F.View() == Text; }))
		{
			return entry.Entry.View();
		}
	}
	return {};
}


// ---- Writing ----

void AddText (CDataTreeBuilder& Builder, FStringView Text)
{
	// Quoted in, so a name that spells a number stays text; the emitter drops quotes nothing needs.
	Builder.Scalar(Text, EScalarStyle::DoubleQuoted, 0u, 0u);
}

void AddNumber (CDataTreeBuilder& Builder, uint32 Value)
{
	FString text;
	AppendCanonicalNumber(text, Value);
	Builder.Scalar(text.View(), EScalarStyle::Plain, 0u, 0u);
}

void AddNames (CDataTreeBuilder& Builder, FStringView Key, const std::vector<FString>& Names)
{
	if (Names.empty())
	{
		return;
	}
	Builder.Key(Key, 0u, 0u);
	Builder.BeginSequence(0u, 0u);
	for (const FString& name : Names)
	{
		AddText(Builder, name.View());
	}
	Builder.End();
}


// ---- Reading ----


struct SReader
{
	SDiagnostic* Error = nullptr;

	bool Fail (HDataNode Node, FStringView Message) const
	{
		if (Error != nullptr)
		{
			*Error = SDiagnostic {};
			Error->Severity = ESeverity::Error;
			Error->Code = assets::Type002;
			Error->Line = Node.GetLine();
			Error->Column = Node.GetColumn();
			Error->Message = FString::Format("the schema lock cannot be read: {}", Message);
		}
		return false;
	}

	bool ReadText (HDataNode Node, FStringView What, FString& Out) const
	{
		const std::optional<FStringView> text = Node.IsScalar() ? Node.AsText() : std::nullopt;
		if (!text.has_value() || text->IsEmpty())
		{
			return Fail(Node, FString::Format("{} is not a name", What));
		}
		Out = FString(*text);
		return true;
	}

	bool ReadVersion (HDataNode Node, FStringView What, uint32& Out) const
	{
		const std::optional<int64> value = Node.AsInt64();
		if (!value.has_value() || *value < 1 || *value > static_cast<int64>(UINT32_MAX))
		{
			return Fail(Node, FString::Format("{} is not a version (a whole number from 1)", What));
		}
		Out = static_cast<uint32>(*value);
		return true;
	}

	template <typename E>
	bool ReadEnum (HDataNode Node, FStringView What, E& Out) const
	{
		const std::optional<FStringView> text = Node.IsScalar() ? Node.AsText() : std::nullopt;
		if (!text.has_value() || !enum_::TryParse(*text, &Out, false))
		{
			return Fail(Node, FString::Format("{} is not a known name", What));
		}
		return true;
	}

	bool ReadNames (HDataNode Node, FStringView What, std::vector<FString>& Out) const
	{
		if (!Node.IsValid() || Node.IsNull())
		{
			return true;
		}
		if (!Node.IsSequence())
		{
			return Fail(Node, FString::Format("{} is not a list of names", What));
		}
		for (const SDataChild& item : Node.GetChildren())
		{
			FString name;
			if (!ReadText(item.Value, What, name))
			{
				return false;
			}
			Out.push_back(std::move(name));
		}
		return true;
	}

	bool ReadField (FStringView TypeName, const SDataChild& Child, SSchemaLockField& Out) const
	{
		const FString where = FString::Format("field {}.{}", TypeName, Child.Key);
		if (!Child.Value.IsMap())
		{
			return Fail(Child.Value, FString::Format("{} is not a map", where));
		}
		Out.Name = FString(Child.Key);
		EKind kind = EKind::Struct;
		const HDataNode kindNode = Child.Value.FindChild("Kind");
		if (!kindNode.IsValid())
		{
			return Fail(Child.Value, FString::Format("{} has no Kind", where));
		}
		if (!ReadEnum(kindNode, FString::Format("the Kind of {}", where), kind))
		{
			return false;
		}
		Out.Kinds.push_back(kind);
		const HDataNode elements = Child.Value.FindChild("Elements");
		if (elements.IsValid() && !elements.IsNull())
		{
			if (!elements.IsSequence())
			{
				return Fail(elements, FString::Format("the Elements of {} are not a list of kinds", where));
			}
			for (const SDataChild& item : elements.GetChildren())
			{
				if (!ReadEnum(item.Value, FString::Format("an element kind of {}", where), kind))
				{
					return false;
				}
				Out.Kinds.push_back(kind);
			}
		}
		const HDataNode keyed = Child.Value.FindChild("Keyed");
		if (keyed.IsValid() && !ReadText(keyed, FString::Format("the key field of {}", where), Out.Keyed))
		{
			return false;
		}
		const HDataNode type = Child.Value.FindChild("Type");
		if (type.IsValid() && !ReadText(type, FString::Format("the Type of {}", where), Out.Type))
		{
			return false;
		}
		return ReadNames(
			Child.Value.FindChild("FormerNames"), FString::Format("the FormerNames of {}", where), Out.FormerNames);
	}

	bool ReadType (const SDataChild& Child, SSchemaLockType& Out) const
	{
		const FString where = FString::Format("type {}", Child.Key);
		if (!Child.Value.IsMap())
		{
			return Fail(Child.Value, FString::Format("{} is not a map", where));
		}
		Out.Name = FString(Child.Key);
		const HDataNode kind = Child.Value.FindChild("Kind");
		if (kind.IsValid() && !ReadEnum(kind, FString::Format("the Kind of {}", where), Out.Kind))
		{
			return false;
		}
		const HDataNode role = Child.Value.FindChild("Role");
		if (role.IsValid() && !ReadEnum(role, FString::Format("the Role of {}", where), Out.Role))
		{
			return false;
		}
		const HDataNode version = Child.Value.FindChild("Version");
		if (version.IsValid() && !ReadVersion(version, FString::Format("the Version of {}", where), Out.Version))
		{
			return false;
		}
		const HDataNode base = Child.Value.FindChild("Base");
		if (base.IsValid() && !ReadText(base, FString::Format("the Base of {}", where), Out.Base))
		{
			return false;
		}
		if (!ReadNames(
			Child.Value.FindChild("FormerNames"), FString::Format("the FormerNames of {}", where), Out.FormerNames))
		{
			return false;
		}
		if (!ReadNames(Child.Value.FindChild("Entries"), FString::Format("the Entries of {}", where), Out.Entries))
		{
			return false;
		}
		SortNames(Out.Entries);
		// FormatVersion 3: the former names of the entries that have some.
		const HDataNode entryFormerNames = Child.Value.FindChild("EntryFormerNames");
		if (entryFormerNames.IsValid() && !entryFormerNames.IsNull())
		{
			if (!entryFormerNames.IsMap())
			{
				return Fail(entryFormerNames, FString::Format("the EntryFormerNames of {} are not a map", where));
			}
			for (const SDataChild& entry : entryFormerNames.GetChildren())
			{
				SSchemaLockEntryFormerNames names;
				names.Entry = FString(entry.Key);
				if (!ReadNames(
					entry.Value, FString::Format("the former names of entry {}.{}", Out.Name, entry.Key),
					names.FormerNames))
				{
					return false;
				}
				if (!names.FormerNames.empty())
				{
					Out.EntryFormerNames.push_back(std::move(names));
				}
			}
			SortEntryFormerNames(Out.EntryFormerNames);
		}
		const HDataNode fields = Child.Value.FindChild("Fields");
		if (!fields.IsValid() || fields.IsNull())
		{
			return true;
		}
		if (!fields.IsMap())
		{
			return Fail(fields, FString::Format("the Fields of {} are not a map", where));
		}
		for (const SDataChild& field : fields.GetChildren())
		{
			SSchemaLockField entry;
			if (!ReadField(Out.Name.View(), field, entry))
			{
				return false;
			}
			Out.Fields.push_back(std::move(entry));
		}
		SortFields(Out.Fields);
		return true;
	}
};


// ---- Checking ----

// A field's kinds without std::optional, which is written as its value (or absent): what decides its text form.
[[nodiscard]] std::vector<EKind> GetTextKinds (const SSchemaLockField& Field)
{
	std::vector<EKind> kinds;
	for (const EKind kind : Field.Kinds)
	{
		if (kind != EKind::Optional)
		{
			kinds.push_back(kind);
		}
	}
	return kinds;
}

// bKeyRenamed: To's key field is From's renamed (CheckFields' IsKeyRenamed).
[[nodiscard]] bool AreKindsConvertible (const SSchemaLockField& From, const SSchemaLockField& To, bool bKeyRenamed)
{
	// A keyed array is a map in text, a plain one a sequence, and the key field names the elements' keys: no conversion
	// between a keyed and a plain array, or between two keys, unless the key field itself was renamed (the map keys of
	// existing files fill the renamed field).
	if (From.Keyed != To.Keyed && !bKeyRenamed)
	{
		return false;
	}
	const std::vector<EKind> from = GetTextKinds(From);
	const std::vector<EKind> to = GetTextKinds(To);
	if (from.size() != to.size())
	{
		return false;
	}
	for (size_t i = 0u; i < from.size(); ++i)
	{
		if (!IsBuiltinConversion(from[i], to[i]))
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] FString FormatKinds (const SSchemaLockField& Field)
{
	FString text;
	for (size_t i = 0u; i < Field.Kinds.size(); ++i)
	{
		if (i != 0u)
		{
			text += '<';
		}
		text += enum_::ToString(Field.Kinds[i]);
	}
	for (size_t i = 1u; i < Field.Kinds.size(); ++i)
	{
		text += '>';
	}
	if (!Field.Keyed.IsEmpty())
	{
		text += FString::Format(" keyed by {}", Field.Keyed);
	}
	return text;
}

[[nodiscard]] const SSchemaLockType* FindType (const SSchemaLock& Lock, FStringView Name) noexcept
{
	for (const SSchemaLockType& type : Lock.Types)
	{
		if (type.Name.View() == Name)
		{
			return &type;
		}
	}
	return nullptr;
}

// The live type a locked type continues as: the one of that name, else one that lists the name in its FormerTypeNames.
[[nodiscard]] const SSchemaLockType* MatchType (const SSchemaLock& Live, FStringView Name) noexcept
{
	if (const SSchemaLockType* type = FindType(Live, Name))
	{
		return type;
	}
	for (const SSchemaLockType& type : Live.Types)
	{
		if (Contains(type.FormerNames, Name))
		{
			return &type;
		}
	}
	return nullptr;
}

[[nodiscard]] const SSchemaLockField* FindField (const SSchemaLockType& Type, FStringView Name) noexcept
{
	for (const SSchemaLockField& field : Type.Fields)
	{
		if (field.Name.View() == Name)
		{
			return &field;
		}
	}
	return nullptr;
}

[[nodiscard]] const SSchemaLockField* MatchField (const SSchemaLockType& Type, FStringView Name) noexcept
{
	if (const SSchemaLockField* field = FindField(Type, Name))
	{
		return field;
	}
	for (const SSchemaLockField& field : Type.Fields)
	{
		if (Contains(field.FormerNames, Name))
		{
			return &field;
		}
	}
	return nullptr;
}

// The leaf type's name of a field: its Type with the container wrappers (Array<...>, StringMap<...>, Optional<...>)
// taken off, as many as its kind chain has containers.
[[nodiscard]] FStringView GetLeafTypeName (const SSchemaLockField& Field) noexcept
{
	FStringView name = Field.Type.View();
	for (size_t i = 0u; i + 1u < Field.Kinds.size(); ++i)
	{
		const FStringView prefix = Field.Kinds[i] == EKind::Array ? FStringView("Array<")
			: Field.Kinds[i] == EKind::StringMap ? FStringView("StringMap<")
			: FStringView("Optional<");
		if (!name.StartsWith(prefix) || !name.EndsWith('>'))
		{
			return {};
		}
		name = name.Mid(prefix.Len(), name.Len() - prefix.Len() - 1u);
	}
	return name;
}

// The roles whose types are the roots of what files hold: a document's `$type` or `$rowType`, a meta's importer settings
// and (from the gameplay milestone) a component map. A Plain struct or enum is held only under the fields of a root.
[[nodiscard]] bool IsRootRole (ETypeRole Role) noexcept
{
	return Role != ETypeRole::Plain;
}


// What excuses a change to a type's serialized names: its Version went up, and an upgrader runs on files of the locked
// version. Only a document type's upgraders run (RunUpgraders runs the document type's, or a table's row type's, over
// the whole tree), so only a DataAsset or TableRow type has an excuse; registration refuses a Version or an upgrader on
// any other role (on Component and ImporterSettings until their own upgraders exist: component maps' in the gameplay
// milestone, settings upgraders driven by a .meta's SettingsVersion later). A Plain struct's or enum's change is judged through the fields that lead to it, with the excuse of the
// document type that owns them (SChecker::CheckLeaf).
//
// bUpgraded assumes that an upgrader whose FromVersion lies in [locked, live) is the one that rewrites a removed field
// or entry: a file of the locked version passes every registered step from its version up (RunUpgraders), and a version
// step without an upgrader is the identity, so it cannot have removed anything. Which upgrader handles which name is not
// known to the lock; a removed name no upgrader rewrites stays in the file as an unknown key (TYPE003, preserved).
struct SVersionExcuse
{
	bool bBumped = false;
	bool bUpgraded = false;

	[[nodiscard]] static SVersionExcuse Of (const SSchemaLockType& Locked, const SSchemaLockType& Live)
	{
		SVersionExcuse excuse;
		if (!IsDocumentNamedRole(Live.Role))
		{
			return excuse;
		}
		excuse.bBumped = Live.Version > Locked.Version;
		excuse.bUpgraded = excuse.bBumped
			&& std::any_of(Live.UpgradeVersions.begin(), Live.UpgradeVersions.end(),
				[&] (uint32 From) { return From >= Locked.Version && From < Live.Version; });
		return excuse;
	}
};


struct SChecker
{
	// The root type whose files hold what is compared: its name, its locked version and whether its version and
	// upgraders can convert them (a document type).
	struct SOwner
	{
		FStringView Name;
		uint32 LockedVersion = 1u;
		bool bUpgradable = false;
	};


	// Where a nested comparison runs: the field that leads to a Plain struct or enum ("Game.Weapon.FireModes"), its
	// owner, and whether the field's leaf type changed (another type, or a nested type renamed without FormerTypeNames)
	// or is the same type, compared with its locked self.
	struct SNested
	{
		FStringView Path;
		SOwner Owner;
		bool bChangedType = false;
	};


	const SSchemaLock& LockFile;   // the committed lock
	const SSchemaLock& LiveLock;   // the module's types now
	FStringView Subject;
	std::vector<SDiagnostic>& Out;
	// The leaf type pairs (locked name, live name) compared below the fields of the root being checked: each once per
	// root, which also ends the walk of a recursive type.
	std::vector<std::pair<FStringView, FStringView>> Visited;
	// The locked Plain structs and enums that a locked root's fields (or base chain) lead to, at any depth.
	std::vector<FStringView> Reached;
	FString UpdateCommand;   // "FRT.bat assets schema-lock --update", with --engine for Core's lock

	void Report (FStringView FieldPath, FString Message) const
	{
		SDiagnostic diagnostic;
		diagnostic.Severity = ESeverity::Error;
		diagnostic.Code = assets::Type002;
		diagnostic.Subject = FString(Subject);
		diagnostic.FieldPath = FString(FieldPath);
		diagnostic.Message = std::move(Message);
		Out.push_back(std::move(diagnostic));
	}

	// The second way out of a removal, after a FormerName: the owner's version bump and upgrader, where it has one.
	[[nodiscard]] FString UpgradeHint (const SOwner& Owner) const
	{
		if (Owner.bUpgradable)
		{
			return FString::Format(
				", or bump the meta::Version of {} and add an upgrader (meta::Upgrade) from version {} "
				"that rewrites it",
				Owner.Name, Owner.LockedVersion);
		}
		return FString::Format(" ({} is no document type: no upgrader converts its files)", Owner.Name);
	}

	void Reach (const SSchemaLockType& Type)
	{
		const auto visit = [this] (FStringView Name)
		{
			const SSchemaLockType* type = FindType(LockFile, Name);
			if (type != nullptr && !IsRootRole(type->Role)
				&& std::find(Reached.begin(), Reached.end(), type->Name.View()) == Reached.end())
			{
				Reached.push_back(type->Name.View());
				Reach(*type);
			}
		};
		if (!Type.Base.IsEmpty())
		{
			visit(Type.Base.View());
		}
		else if (LockFile.FormatVersion < 2u)
		{
			// A FormatVersion 1 lock wrote no Base. Its root types' fields include their bases' (flattened), so the base
			// is judged through them as at version 2; the live type says which base that is until --update rewrites the lock.
			if (const SSchemaLockType* live = MatchType(LiveLock, Type.Name.View());
				live != nullptr && !live->Base.IsEmpty())
			{
				visit(live->Base.View());
				if (const SSchemaLockType* liveBase = FindType(LiveLock, live->Base.View()))
				{
					for (const FString& former : liveBase->FormerNames)
					{
						visit(former.View());   // a base renamed since: the lock holds it under its old name
					}
				}
			}
		}
		for (const SSchemaLockField& field : Type.Fields)
		{
			const EKind leaf = field.Kinds.empty() ? EKind::Struct : field.Kinds.back();
			if (leaf == EKind::Struct || leaf == EKind::Enum || leaf == EKind::Flags)
			{
				visit(GetLeafTypeName(field));
			}
		}
	}

	// Locked's entries against Live's: one enum by itself (Nested null: no field of the module leads to it), or the leaf
	// enums of one field, the same enum or another one. An entry renamed with its old name among its former names
	// (FRT_ENUM_FORMER_NAMES, M6 decision 8) is still there; a former name the lock holds for an entry, now another
	// entry's name or former name, is reported whatever the excuse, as a field's is.
	void CheckEntries (
		const SSchemaLockType& Locked,
		const SSchemaLockType& Live,
		const SVersionExcuse& Excuse,
		const SNested* Nested) const
	{
		for (const SSchemaLockEntryFormerNames& locked : Locked.EntryFormerNames)
		{
			const FStringView continued = MatchEntry(Live, locked.Entry.View());
			for (const FString& former : locked.FormerNames)
			{
				const FStringView user = MatchEntry(Live, former.View());
				if (!user.IsEmpty() && user != continued)
				{
					Report(
						Nested != nullptr ? Nested->Path : FString::Format("{}.{}", Live.Name, former).View(),
						FString::Format(
							"entry '{}' of {} takes '{}', a former name of entry '{}': files that still say '{}' "
							"would be read as the new entry; give the new entry another name or former name",
							user, Live.Name, former, locked.Entry, former));
				}
			}
		}
		if (Excuse.bUpgraded)
		{
			return;
		}
		for (const FString& entry : Locked.Entries)
		{
			if (!MatchEntry(Live, entry.View()).IsEmpty())
			{
				continue;
			}
			if (Nested == nullptr)
			{
				Report(
					FString::Format("{}.{}", Live.Name, entry).View(),
					FString::Format(
						"entry '{}' of {} is gone, but "
						"files may still say '{}': keep the entry, or name it in FRT_ENUM_FORMER_NAMES of the entry that replaces "
						"it (no field of this module holds {}, so the documents that may say it are other modules', whose types' "
						"meta::Version and upgraders must rewrite it otherwise); if no file can say it, run {}",
						entry, Live.Name, entry, Live.Name, UpdateCommand));
			}
			else if (Nested->bChangedType)
			{
				Report(
					Nested->Path,
					FString::Format(
						"{} now holds a {} instead of a {}, which has no entry '{}' (nor an "
						"entry with that former name), but files may still say '{}' there: add the entry to {}, or name it in "
						"FRT_ENUM_FORMER_NAMES of the entry that replaces it{}; if no file can say it, run {}",
						Nested->Path, Live.Name, Locked.Name, entry, entry, Live.Name, UpgradeHint(Nested->Owner),
						UpdateCommand));
			}
			else
			{
				Report(
					Nested->Path,
					FString::Format(
						"entry '{}' of {} is gone, but files of {} may still say '{}' in {}: "
						"keep the entry, or name it in FRT_ENUM_FORMER_NAMES of the entry that replaces it{}; if no file can say "
						"it, run {}",
						entry, Live.Name, Nested->Owner.Name, entry, Nested->Path, UpgradeHint(Nested->Owner),
						UpdateCommand));
			}
		}
	}

	// Locked's fields against Live's: a root type, a Plain type no field of the module leads to (Nested null), or the
	// leaf structs of one field, the same struct or another one.
	void CheckFields (
		const SSchemaLockType& Locked,
		const SSchemaLockType& Live,
		const SVersionExcuse& Excuse,
		const SNested* Nested)
	{
		const FStringView prefix = Nested != nullptr ? Nested->Path : Live.Name.View();
		const SOwner owner = Nested != nullptr
			? Nested->Owner
			: SOwner { Live.Name.View(), Locked.Version, IsDocumentNamedRole(Live.Role) };
		for (const SSchemaLockField& field : Locked.Fields)
		{
			const FString path = FString::Format("{}.{}", prefix, field.Name);
			const SSchemaLockField* live = MatchField(Live, field.Name.View());
			if (live == nullptr)
			{
				if (Excuse.bUpgraded)
				{
					// An upgrader converts the files of the locked version.
				}
				else if (Nested == nullptr)
				{
					Report(
						path.View(),
						FString::Format(
							"field '{}' of {} is gone, but files may still hold it: add "
							"meta::FormerNames(\"{}\") to the field that replaces it{}; if no file can hold it, run {}",
							field.Name, Live.Name, field.Name,
							IsRootRole(Live.Role)
								? UpgradeHint(owner)
								: FString::Format(
									" (no field of this module holds {}, so the files that may hold it are other "
									"modules', whose types' meta::Version and upgraders must rewrite it)",
									Live.Name),
							UpdateCommand));
				}
				else if (Nested->bChangedType)
				{
					Report(
						path.View(),
						FString::Format(
							"{} now holds a {} instead of a {}, which has no field '{}' (nor a "
							"field with that former name), but files may still hold {}: add meta::FormerNames(\"{}\") to the "
							"field of {} that replaces it{}; if no file can hold it, run {}",
							Nested->Path, Live.Name, Locked.Name, field.Name, path, field.Name, Live.Name,
							UpgradeHint(owner), UpdateCommand));
				}
				else
				{
					Report(
						path.View(),
						FString::Format(
							"field '{}' of {} is gone, but files of {} may still hold {}: add "
							"meta::FormerNames(\"{}\") to the field of {} that replaces it{}; if no file can hold it, run {}",
							field.Name, Live.Name, owner.Name, path, field.Name, Live.Name, UpgradeHint(owner),
							UpdateCommand));
				}
			}
			else if (!AreKindsConvertible(field, *live, IsKeyRenamed(field, *live)))
			{
				if (!Excuse.bBumped)
				{
					Report(
						path.View(),
						FString::Format(
							"field '{}' of {} changed its kind from {} to {}, which files {}"
							"cannot be read as without an upgrader: {}",
							live->Name, Live.Name, FormatKinds(field), FormatKinds(*live),
							Nested != nullptr ? FString::Format("of {} ", owner.Name) : FString(),
							owner.bUpgradable
								? FString::Format(
									"bump the meta::Version of {} and add an upgrader (meta::Upgrade)", owner.Name)
								: FString::Format("keep the kind ({} has no upgraders of its own)", owner.Name)));
				}
			}
			else if (!Excuse.bUpgraded)
			{
				CheckLeaf(field, *live, path.View(), owner, Excuse);
			}
			// A former name the lock holds for this field, now the name or a former name of another field of the type.
			for (const FString& former : field.FormerNames)
			{
				const SSchemaLockField* user = MatchField(Live, former.View());
				if (user != nullptr && user != live)
				{
					Report(
						FString::Format("{}.{}", prefix, former).View(),
						FString::Format(
							"field '{}' of {} takes '{}', "
							"a former name of field '{}': files that still say '{}' would be read into the new field; give the "
							"new field another name or former name",
							user->Name, Live.Name, former, field.Name, former));
				}
			}
		}
	}

	// A keyed array whose key changed only because the key field was renamed: the live element type's key field lists the
	// locked key among its meta::FormerNames. Files hold the keys as map keys (the key field is not repeated inside an
	// entry), which fill the renamed field the same way.
	[[nodiscard]] bool IsKeyRenamed (const SSchemaLockField& Locked, const SSchemaLockField& Live) const
	{
		if (Locked.Keyed.IsEmpty() || Live.Keyed.IsEmpty() || Locked.Keyed == Live.Keyed)
		{
			return false;
		}
		const SSchemaLockType* element = FindType(LiveLock, GetLeafTypeName(Live));
		const SSchemaLockField* key = element != nullptr ? FindField(*element, Live.Keyed.View()) : nullptr;
		return key != nullptr && Contains(key->FormerNames, Locked.Keyed.View());
	}

	// A field that kept its kinds and leads to a struct or enum of the module: files hold that type's names under the
	// field, so the locked leaf type is compared with the live one (the same type, the type it was renamed to through
	// FormerTypeNames, or another type the field now points at) with the owner's excuse, and reported under the field's
	// path.
	void CheckLeaf (
		const SSchemaLockField& Locked,
		const SSchemaLockField& Live,
		FStringView Path,
		const SOwner& Owner,
		const SVersionExcuse& Excuse)
	{
		const EKind kind = Locked.Kinds.back();
		if (kind != Live.Kinds.back() || (kind != EKind::Struct && kind != EKind::Enum && kind != EKind::Flags))
		{
			return;
		}
		const FStringView lockedName = GetLeafTypeName(Locked);
		const FStringView liveName = GetLeafTypeName(Live);
		const SSchemaLockType* lockedType = lockedName.IsEmpty() ? nullptr : FindType(LockFile, lockedName);
		const SSchemaLockType* liveType = liveName.IsEmpty() ? nullptr : FindType(LiveLock, liveName);
		if (lockedType == nullptr || liveType == nullptr || IsRootRole(lockedType->Role))
		{
			return;   // another module's type, or a root type, which CheckLocked compares by itself
		}
		const std::pair<FStringView, FStringView> pair { lockedName, liveName };
		if (std::find(Visited.begin(), Visited.end(), pair) != Visited.end())
		{
			return;
		}
		Visited.push_back(pair);
		const SNested nested { Path, Owner, MatchType(LiveLock, lockedName) != liveType };
		if (kind == EKind::Struct)
		{
			CheckFields(*lockedType, *liveType, Excuse, &nested);
		}
		else
		{
			CheckEntries(*lockedType, *liveType, Excuse, &nested);
		}
	}

	void CheckLocked ()
	{
		for (const SSchemaLockType& locked : LockFile.Types)
		{
			if (IsRootRole(locked.Role))
			{
				Reach(locked);
			}
		}
		for (const SSchemaLockType& locked : LockFile.Types)
		{
			const bool bReached = !IsRootRole(locked.Role)
				&& std::find(Reached.begin(), Reached.end(), locked.Name.View()) != Reached.end();
			const SSchemaLockType* live = MatchType(LiveLock, locked.Name.View());
			if (live == nullptr)
			{
				if (IsDocumentNamedRole(locked.Role))
				{
					Report(
						locked.Name.View(),
						FString::Format(
							"type {} is gone, but documents may still name it in "
							"{}: add meta::FormerTypeNames(\"{}\") to the type that replaces it; if no document can name it, "
							"run {}",
							locked.Name, locked.Role == ETypeRole::TableRow ? "$rowType" : "$type", locked.Name,
							UpdateCommand));
				}
				else if (!bReached)
				{
					// A Plain struct or enum a locked field leads to is checked through that field (gone, or now of
					// another type). One no field of the module leads to may be held by other modules' documents; an
					// importer-settings type is a meta's Settings, a component a world's component map.
					Report(
						locked.Name.View(),
						FString::Format(
							"{} {} is gone, but {}: add meta::FormerTypeNames(\"{}\") to "
							"the type that replaces it; if no file can hold it, run {}",
							enum_::ToString(locked.Kind), locked.Name,
							locked.Role == ETypeRole::ImporterSettings ? "metas may still hold its settings"
								: locked.Role == ETypeRole::Component ? "documents may still hold its component maps"
								: "no field of this module leads to it, so other modules' documents may still hold its names",
							locked.Name, UpdateCommand));
				}
				continue;
			}
			if (IsDocumentNamedRole(locked.Role) && live->Role != locked.Role)
			{
				Report(
					locked.Name.View(),
					FString::Format(
						"type {} changed its role from {} to {}, but documents may still "
						"name it in {} and would no longer load: keep the role, or give the new type another name; if no "
						"document can name it, run {}",
						locked.Name, enum_::ToString(locked.Role), enum_::ToString(live->Role),
						locked.Role == ETypeRole::TableRow ? "$rowType" : "$type", UpdateCommand));
			}
			// A former name the lock holds for this type, now the name or a former name of another live type.
			for (const FString& former : locked.FormerNames)
			{
				const SSchemaLockType* user = MatchType(LiveLock, former.View());
				if (user != nullptr && user != live)
				{
					Report(
						former.View(),
						FString::Format(
							"type {} takes '{}', a former name of {}: documents that still "
							"say '{}' would be read as the new type; give the new type another name or former name",
							user->Name, former, live->Name, former));
				}
			}
			if (bReached)
			{
				continue;   // judged through the fields that lead to it, with their owner's excuse (CheckLeaf)
			}
			Visited.clear();
			const SVersionExcuse excuse = SVersionExcuse::Of(locked, *live);
			CheckFields(locked, *live, excuse, nullptr);
			CheckEntries(locked, *live, excuse, nullptr);
		}
	}

	void CheckLive () const
	{
		for (size_t t = 0u; t < LiveLock.Types.size(); ++t)
		{
			const SSchemaLockType& type = LiveLock.Types[t];
			for (const FString& former : type.FormerNames)
			{
				if (FindType(LiveLock, former.View()) != nullptr)
				{
					Report(
						type.Name.View(),
						FString::Format(
							"{} lists '{}' in meta::FormerTypeNames, but a type of that "
							"name exists: documents that say '{}' cannot mean both; remove the former name or rename the type",
							type.Name, former, former));
				}
				for (size_t o = 0u; o < t; ++o)
				{
					if (Contains(LiveLock.Types[o].FormerNames, former.View()))
					{
						Report(
							type.Name.View(),
							FString::Format(
								"{} and {} both list '{}' in meta::FormerTypeNames: "
								"documents that say '{}' cannot mean both",
								LiveLock.Types[o].Name, type.Name, former, former));
					}
				}
			}
			// The same of an enum's entries (registration refuses these, so only a lock written by hand holds one).
			for (size_t e = 0u; e < type.EntryFormerNames.size(); ++e)
			{
				const SSchemaLockEntryFormerNames& entry = type.EntryFormerNames[e];
				const FString path = FString::Format("{}.{}", type.Name, entry.Entry);
				for (const FString& former : entry.FormerNames)
				{
					if (Contains(type.Entries, former.View()))
					{
						Report(
							path.View(),
							FString::Format(
								"entry '{}' of {} lists '{}' among its former names, but an entry of "
								"that name exists: a value '{}' cannot mean both; remove the former name or rename the entry",
								entry.Entry, type.Name, former, former));
					}
					for (size_t o = 0u; o < e; ++o)
					{
						if (Contains(type.EntryFormerNames[o].FormerNames, former.View()))
						{
							Report(
								path.View(),
								FString::Format(
									"entries '{}' and '{}' of {} both list '{}' among their former "
									"names: a value '{}' cannot mean both",
									type.EntryFormerNames[o].Entry, entry.Entry, type.Name, former, former));
						}
					}
				}
			}
			for (size_t f = 0u; f < type.Fields.size(); ++f)
			{
				const SSchemaLockField& field = type.Fields[f];
				const FString path = FString::Format("{}.{}", type.Name, field.Name);
				for (const FString& former : field.FormerNames)
				{
					if (FindField(type, former.View()) != nullptr)
					{
						Report(
							path.View(),
							FString::Format(
								"field '{}' of {} lists '{}' in meta::FormerNames, but a field "
								"of that name exists: a key '{}' cannot mean both; remove the former name or rename the field",
								field.Name, type.Name, former, former));
					}
					for (size_t o = 0u; o < f; ++o)
					{
						if (Contains(type.Fields[o].FormerNames, former.View()))
						{
							Report(
								path.View(),
								FString::Format(
									"fields '{}' and '{}' of {} both list '{}' in "
									"meta::FormerNames: a key '{}' cannot mean both",
									type.Fields[o].Name, field.Name, type.Name, former, former));
						}
					}
				}
			}
		}
	}
};
}


FString GetSchemaLockPath (FStringView Module)
{
	return FString::Format("Schemas/{}.types.lock.yml", Module);
}

SSchemaLock BuildSchemaLock (const CTypeRegistry& Registry, FStringView Module)
{
	SSchemaLock lock;
	lock.Module = FString(Module);
	const uint32 count = Registry.GetCount();
	for (uint32 i = 0u; i < count; ++i)
	{
		const STypeInfo* info = Registry.Get(static_cast<TypeId>(i));
		if (info == nullptr || !info->bBound || info->bRefused || info->Module != Module || !IsNamedKind(info->Kind)
			|| info->Name.IsEmpty() || info->Name.StartsWith('$'))
		{
			continue;
		}
		SSchemaLockType type;
		type.Name = FString(info->Name);
		type.Kind = info->Kind;
		type.Role = info->Role;
		type.Version = info->Version;
		if (const STypeInfo* base = info->Base != InvalidTypeId ? Registry.Get(info->Base) : nullptr)
		{
			type.Base = FString(base->Name);
		}
		for (const FStringView former : info->FormerTypeNames)
		{
			type.FormerNames.emplace_back(former);
		}
		type.UpgradeVersions.assign(info->UpgradeVersions.begin(), info->UpgradeVersions.end());
		for (const SEnumEntryInfo& entry : info->EnumEntries)
		{
			type.Entries.emplace_back(entry.Name);
			if (!entry.FormerNames.empty())
			{
				SSchemaLockEntryFormerNames& names = type.EntryFormerNames.emplace_back();
				names.Entry = FString(entry.Name);
				for (const FStringView former : entry.FormerNames)
				{
					names.FormerNames.emplace_back(former);
				}
			}
		}
		SortNames(type.Entries);
		SortEntryFormerNames(type.EntryFormerNames);
		if (info->Kind == EKind::Struct)
		{
			AppendFields(Registry, *info, 0u, type.Fields);
			SortFields(type.Fields);
		}
		lock.Types.push_back(std::move(type));
	}
	std::sort(
		lock.Types.begin(), lock.Types.end(),
		[] (const SSchemaLockType& A, const SSchemaLockType& B) { return A.Name.View() < B.Name.View(); });
	return lock;
}

bool EmitSchemaLock (const SSchemaLock& Lock, FString& Out, SDiagnostic* OutError)
{
	Out.Clear();
	CDataTreeBuilder builder;
	builder.BeginMap(0u, 0u);
	builder.Key("FormatVersion", 0u, 0u);
	AddNumber(builder, Lock.FormatVersion);
	builder.Key("Module", 0u, 0u);
	AddText(builder, Lock.Module.View());
	builder.Key("Types", 0u, 0u);
	builder.BeginMap(0u, 0u);
	for (const SSchemaLockType& type : Lock.Types)
	{
		builder.Key(type.Name.View(), 0u, 0u);
		builder.BeginMap(0u, 0u);
		builder.Key("Kind", 0u, 0u);
		AddText(builder, enum_::ToString(type.Kind));
		builder.Key("Role", 0u, 0u);
		AddText(builder, enum_::ToString(type.Role));
		builder.Key("Version", 0u, 0u);
		AddNumber(builder, type.Version);
		if (!type.Base.IsEmpty())
		{
			builder.Key("Base", 0u, 0u);
			AddText(builder, type.Base.View());
		}
		AddNames(builder, "FormerNames", type.FormerNames);
		std::vector<FString> entries = type.Entries;
		SortNames(entries);
		AddNames(builder, "Entries", entries);
		if (std::any_of(
			type.EntryFormerNames.begin(), type.EntryFormerNames.end(),
			[] (const SSchemaLockEntryFormerNames& Entry) { return !Entry.FormerNames.empty(); }))
		{
			builder.Key("EntryFormerNames", 0u, 0u);
			builder.BeginMap(0u, 0u);
			for (const SSchemaLockEntryFormerNames& entry : type.EntryFormerNames)
			{
				if (!entry.FormerNames.empty())
				{
					AddNames(builder, entry.Entry.View(), entry.FormerNames);
				}
			}
			builder.End();
		}
		if (!type.Fields.empty())
		{
			builder.Key("Fields", 0u, 0u);
			builder.BeginMap(0u, 0u);
			for (const SSchemaLockField& field : type.Fields)
			{
				builder.Key(field.Name.View(), 0u, 0u);
				builder.BeginMap(0u, 0u);
				builder.Key("Kind", 0u, 0u);
				AddText(
					builder,
					field.Kinds.empty() ? FStringView("Struct") : FStringView(enum_::ToString(field.Kinds[0])));
				if (field.Kinds.size() > 1u)
				{
					builder.Key("Elements", 0u, 0u);
					builder.BeginSequence(0u, 0u);
					for (size_t i = 1u; i < field.Kinds.size(); ++i)
					{
						AddText(builder, enum_::ToString(field.Kinds[i]));
					}
					builder.End();
				}
				if (!field.Keyed.IsEmpty())
				{
					builder.Key("Keyed", 0u, 0u);
					AddText(builder, field.Keyed.View());
				}
				if (!field.Type.IsEmpty())
				{
					builder.Key("Type", 0u, 0u);
					AddText(builder, field.Type.View());
				}
				AddNames(builder, "FormerNames", field.FormerNames);
				builder.End();
			}
			builder.End();
		}
		builder.End();
	}
	builder.End();
	builder.End();

	CDataTree tree;
	if (!builder.Finish(tree, OutError))
	{
		return false;
	}
	const SEmitPolicy policy { .Rules = LockRules };
	return EmitCanonical(tree, policy, Out, OutError);
}

bool ParseSchemaLock (FStringView Text, SSchemaLock& Out, SDiagnostic* OutError)
{
	Out = SSchemaLock {};
	const SReader reader { OutError };
	CDataTree tree;
	SDiagnostic parseError;
	if (!ParseYaml(Text, tree, &parseError))
	{
		if (OutError != nullptr)
		{
			*OutError = parseError;
			OutError->Code = assets::Type002;
			OutError->Message = FString::Format("the schema lock cannot be read: {}", parseError.Message);
		}
		return false;
	}
	const HDataNode root = tree.GetRoot();
	if (!root.IsMap())
	{
		return reader.Fail(root, "it holds no map");
	}
	const HDataNode version = root.FindChild("FormatVersion");
	const std::optional<int64> number = version.IsValid() ? version.AsInt64() : std::nullopt;
	if (!number.has_value() || *number < 1)
	{
		return reader.Fail(version.IsValid() ? version : root, "it has no FormatVersion");
	}
	if (*number > static_cast<int64>(SchemaLockFormatVersion))
	{
		return reader.Fail(
			version,
			FString::Format(
				"it is FormatVersion {}, newer than this engine's {}: written by a newer "
				"engine",
				*number, SchemaLockFormatVersion));
	}
	Out.FormatVersion = static_cast<uint32>(*number);
	const HDataNode module = root.FindChild("Module");
	if (module.IsValid() && !reader.ReadText(module, "Module", Out.Module))
	{
		return false;
	}
	const HDataNode types = root.FindChild("Types");
	if (!types.IsValid() || types.IsNull())
	{
		return true;
	}
	if (!types.IsMap())
	{
		return reader.Fail(types, "Types is not a map");
	}
	for (const SDataChild& child : types.GetChildren())
	{
		SSchemaLockType type;
		if (!reader.ReadType(child, type))
		{
			return false;
		}
		Out.Types.push_back(std::move(type));
	}
	std::sort(
		Out.Types.begin(), Out.Types.end(),
		[] (const SSchemaLockType& A, const SSchemaLockType& B) { return A.Name.View() < B.Name.View(); });
	return true;
}

void CheckSchemaLock (
	const SSchemaLock& Lock,
	const SSchemaLock& Live,
	FStringView Subject,
	std::vector<SDiagnostic>& Out)
{
	SChecker checker { Lock, Live, Subject, Out, {}, {}, FString("FRT.bat assets schema-lock --update") };
	if ((Lock.Module.IsEmpty() ? Live.Module : Lock.Module) == CoreLockModule)
	{
		checker.UpdateCommand += " --engine";
	}
	checker.CheckLocked();
	checker.CheckLive();
}
}
