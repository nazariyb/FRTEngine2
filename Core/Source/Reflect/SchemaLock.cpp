#include "Reflect/SchemaLock.h"

#include <algorithm>
#include <optional>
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
constexpr FStringLiteral TypeKeys[] = { "Kind", "Role", "Version", "FormerNames", "Entries", "Fields" };
constexpr FStringLiteral FieldKeys[] = { "Kind", "Elements", "Keyed", "Type", "FormerNames" };

constexpr SEmitRule LockRules[] = {
	{ .Path = "", .KeyOrder = RootKeys, .bKeyOrderOnly = true },
	{ .Path = "Types", .bSortKeys = true },
	{ .Path = "Types.*", .KeyOrder = TypeKeys, .bKeyOrderOnly = true },
	{ .Path = "Types.*.FormerNames", .bFlow = true },
	{ .Path = "Types.*.Entries", .bFlow = true },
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

void AppendFields (const CTypeRegistry& Registry, const STypeInfo& Info, uint32 Depth, std::vector<SSchemaLockField>& Out)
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
	std::stable_sort(Fields.begin(), Fields.end(),
		[] (const SSchemaLockField& A, const SSchemaLockField& B) { return A.Name.View() < B.Name.View(); });
}

void SortNames (std::vector<FString>& Names)
{
	std::sort(Names.begin(), Names.end(), [] (const FString& A, const FString& B) { return A.View() < B.View(); });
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
		return ReadNames(Child.Value.FindChild("FormerNames"), FString::Format("the FormerNames of {}", where), Out.FormerNames);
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
		if (!ReadNames(Child.Value.FindChild("FormerNames"), FString::Format("the FormerNames of {}", where), Out.FormerNames))
		{
			return false;
		}
		if (!ReadNames(Child.Value.FindChild("Entries"), FString::Format("the Entries of {}", where), Out.Entries))
		{
			return false;
		}
		SortNames(Out.Entries);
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
			: Field.Kinds[i] == EKind::StringMap ? FStringView("StringMap<") : FStringView("Optional<");
		if (!name.StartsWith(prefix) || !name.EndsWith('>'))
		{
			return {};
		}
		name = name.Mid(prefix.Len(), name.Len() - prefix.Len() - 1u);
	}
	return name;
}

// What excuses a change to a type's serialized names: its Version went up, and an upgrader runs on files of the locked
// version (FromVersion in [locked, live)).
struct SVersionExcuse
{
	bool bBumped = false;
	bool bUpgraded = false;

	[[nodiscard]] static SVersionExcuse Of (const SSchemaLockType& Locked, const SSchemaLockType& Live)
	{
		SVersionExcuse excuse;
		excuse.bBumped = Live.Version > Locked.Version;
		excuse.bUpgraded = excuse.bBumped && std::any_of(Live.UpgradeVersions.begin(), Live.UpgradeVersions.end(),
			[&] (uint32 From) { return From >= Locked.Version && From < Live.Version; });
		return excuse;
	}
};

struct SChecker
{
	// Where a nested comparison runs: the field whose leaf type changed ("Game.Weapon.FireModes") and its owner's type
	// (whose version excuses the change).
	struct SNested
	{
		FStringView Path;
		FStringView Owner;
	};

	const SSchemaLock& LockFile;   // the committed lock
	const SSchemaLock& LiveLock;   // the module's types now
	FStringView Subject;
	std::vector<SDiagnostic>& Out;
	// The leaf type pairs (locked name, live name) being compared below fields, outermost first: a recursive type meets
	// its pair again and stops there.
	std::vector<std::pair<FStringView, FStringView>> Pairs;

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

	// Locked's entries against Live's: one enum in two builds, or (Nested) the leaf enums of one field before and after
	// its type changed.
	void CheckEntries (const SSchemaLockType& Locked, const SSchemaLockType& Live, const SVersionExcuse& Excuse,
		const SNested* Nested) const
	{
		if (Excuse.bUpgraded)
		{
			return;
		}
		for (const FString& entry : Locked.Entries)
		{
			if (Contains(Live.Entries, entry.View()))
			{
				continue;
			}
			if (Nested == nullptr)
			{
				Report(FString::Format("{}.{}", Live.Name, entry).View(), FString::Format("entry '{}' of {} is gone, but "
					"files may still say '{}': keep the entry, or bump the meta::Version of the types that use {} and add "
					"upgraders (meta::Upgrade) that rewrite it; if no file can say it, run FRT.bat assets schema-lock "
					"--update", entry, Live.Name, entry, Live.Name));
			}
			else
			{
				Report(Nested->Path, FString::Format("{} now holds a {} instead of a {}, which has no entry '{}', but files "
					"may still say '{}' there: add the entry to {}, or bump the meta::Version of {} and add an upgrader "
					"(meta::Upgrade) that rewrites it; if no file can say it, run FRT.bat assets schema-lock --update",
					Nested->Path, Live.Name, Locked.Name, entry, entry, Live.Name, Nested->Owner));
			}
		}
	}

	// Locked's fields against Live's: one type in two builds, or (Nested) the leaf types of one field before and after
	// its type changed.
	void CheckFields (const SSchemaLockType& Locked, const SSchemaLockType& Live, const SVersionExcuse& Excuse,
		const SNested* Nested)
	{
		const FStringView prefix = Nested != nullptr ? Nested->Path : Live.Name.View();
		const FStringView owner = Nested != nullptr ? Nested->Owner : Live.Name.View();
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
					Report(path.View(), FString::Format("field '{}' of {} is gone, but files may still hold it: add "
						"meta::FormerNames(\"{}\") to the field that replaces it, or bump the type's meta::Version and add "
						"an upgrader (meta::Upgrade) from version {}; if no file can hold it, run FRT.bat assets schema-lock "
						"--update", field.Name, Live.Name, field.Name, Locked.Version));
				}
				else
				{
					Report(path.View(), FString::Format("{} now holds a {} instead of a {}, which has no field '{}' (nor a "
						"field with that former name), but files may still hold {}: add meta::FormerNames(\"{}\") to the "
						"field of {} that replaces it, or bump the meta::Version of {} and add an upgrader (meta::Upgrade); "
						"if no file can hold it, run FRT.bat assets schema-lock --update", Nested->Path, Live.Name,
						Locked.Name, field.Name, path, field.Name, Live.Name, Nested->Owner));
				}
			}
			else if (!AreKindsConvertible(field, *live, IsKeyRenamed(field, *live)))
			{
				if (!Excuse.bBumped)
				{
					Report(path.View(), FString::Format("field '{}' of {} changed its kind from {} to {}, which files "
						"cannot be read as without an upgrader: bump the meta::Version of {} and add an upgrader "
						"(meta::Upgrade)", live->Name, Live.Name, FormatKinds(field), FormatKinds(*live), owner));
				}
			}
			else if (!Excuse.bUpgraded)
			{
				CheckLeafType(field, *live, path.View(), owner, Excuse);
			}
			// A former name the lock holds for this field, now the name or a former name of another field of the type.
			for (const FString& former : field.FormerNames)
			{
				const SSchemaLockField* user = MatchField(Live, former.View());
				if (user != nullptr && user != live)
				{
					Report(FString::Format("{}.{}", prefix, former).View(), FString::Format("field '{}' of {} takes '{}', "
						"a former name of field '{}': files that still say '{}' would be read into the new field; give the "
						"new field another name or former name", user->Name, Live.Name, former, field.Name, former));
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

	// A field kept its kinds but its leaf struct or enum type changed: a nested type renamed without FormerTypeNames, or
	// the field pointed at another type. Files hold the old leaf type's names under the field, so they are checked
	// against the new leaf type's and reported under the field's path.
	void CheckLeafType (const SSchemaLockField& Locked, const SSchemaLockField& Live, FStringView Path, FStringView Owner,
		const SVersionExcuse& Excuse)
	{
		const EKind kind = Locked.Kinds.back();
		if (kind != Live.Kinds.back() || (kind != EKind::Struct && kind != EKind::Enum && kind != EKind::Flags))
		{
			return;
		}
		const FStringView lockedName = GetLeafTypeName(Locked);
		const FStringView liveName = GetLeafTypeName(Live);
		if (lockedName.IsEmpty() || liveName.IsEmpty() || lockedName == liveName)
		{
			return;   // the same type: CheckLocked compares it with itself
		}
		const SSchemaLockType* lockedType = FindType(LockFile, lockedName);
		const SSchemaLockType* liveType = FindType(LiveLock, liveName);
		if (lockedType == nullptr || liveType == nullptr || MatchType(LiveLock, lockedName) == liveType)
		{
			return;   // another module's type, or a rename through FormerTypeNames, which CheckLocked pairs
		}
		const std::pair<FStringView, FStringView> pair { lockedName, liveName };
		if (std::find(Pairs.begin(), Pairs.end(), pair) != Pairs.end())
		{
			return;
		}
		Pairs.push_back(pair);
		const SNested nested { Path, Owner };
		// The owner's version decides, as for the field itself; the leaf types' own versions belong to other types.
		const SVersionExcuse excuse { Excuse.bBumped, false };
		if (kind == EKind::Struct)
		{
			CheckFields(*lockedType, *liveType, excuse, &nested);
		}
		else
		{
			CheckEntries(*lockedType, *liveType, excuse, &nested);
		}
		Pairs.pop_back();
	}

	void CheckLocked ()
	{
		for (const SSchemaLockType& locked : LockFile.Types)
		{
			const SSchemaLockType* live = MatchType(LiveLock, locked.Name.View());
			if (live == nullptr)
			{
				// A Plain struct or enum gone is checked through the locked fields that lead to it (CheckLeafType).
				if (IsDocumentNamedRole(locked.Role))
				{
					Report(locked.Name.View(), FString::Format("type {} is gone, but documents may still name it in "
						"{}: add meta::FormerTypeNames(\"{}\") to the type that replaces it; if no document can name it, "
						"run FRT.bat assets schema-lock --update", locked.Name,
						locked.Role == ETypeRole::TableRow ? "$rowType" : "$type", locked.Name));
				}
				continue;
			}
			if (IsDocumentNamedRole(locked.Role) && live->Role != locked.Role)
			{
				Report(locked.Name.View(), FString::Format("type {} changed its role from {} to {}, but documents may still "
					"name it in {} and would no longer load: keep the role, or give the new type another name; if no "
					"document can name it, run FRT.bat assets schema-lock --update", locked.Name,
					enum_::ToString(locked.Role), enum_::ToString(live->Role),
					locked.Role == ETypeRole::TableRow ? "$rowType" : "$type"));
			}
			const SVersionExcuse excuse = SVersionExcuse::Of(locked, *live);
			CheckFields(locked, *live, excuse, nullptr);
			CheckEntries(locked, *live, excuse, nullptr);
			// A former name the lock holds for this type, now the name or a former name of another live type.
			for (const FString& former : locked.FormerNames)
			{
				const SSchemaLockType* user = MatchType(LiveLock, former.View());
				if (user != nullptr && user != live)
				{
					Report(former.View(), FString::Format("type {} takes '{}', a former name of {}: documents that still "
						"say '{}' would be read as the new type; give the new type another name or former name", user->Name,
						former, live->Name, former));
				}
			}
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
					Report(type.Name.View(), FString::Format("{} lists '{}' in meta::FormerTypeNames, but a type of that "
						"name exists: documents that say '{}' cannot mean both; remove the former name or rename the type",
						type.Name, former, former));
				}
				for (size_t o = 0u; o < t; ++o)
				{
					if (Contains(LiveLock.Types[o].FormerNames, former.View()))
					{
						Report(type.Name.View(), FString::Format("{} and {} both list '{}' in meta::FormerTypeNames: "
							"documents that say '{}' cannot mean both", LiveLock.Types[o].Name, type.Name, former, former));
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
						Report(path.View(), FString::Format("field '{}' of {} lists '{}' in meta::FormerNames, but a field "
							"of that name exists: a key '{}' cannot mean both; remove the former name or rename the field",
							field.Name, type.Name, former, former));
					}
					for (size_t o = 0u; o < f; ++o)
					{
						if (Contains(type.Fields[o].FormerNames, former.View()))
						{
							Report(path.View(), FString::Format("fields '{}' and '{}' of {} both list '{}' in "
								"meta::FormerNames: a key '{}' cannot mean both", type.Fields[o].Name, field.Name, type.Name,
								former, former));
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
		for (const FStringView former : info->FormerTypeNames)
		{
			type.FormerNames.emplace_back(former);
		}
		type.UpgradeVersions.assign(info->UpgradeVersions.begin(), info->UpgradeVersions.end());
		for (const SEnumEntryInfo& entry : info->EnumEntries)
		{
			type.Entries.emplace_back(entry.Name);
		}
		SortNames(type.Entries);
		if (info->Kind == EKind::Struct)
		{
			AppendFields(Registry, *info, 0u, type.Fields);
			SortFields(type.Fields);
		}
		lock.Types.push_back(std::move(type));
	}
	std::sort(lock.Types.begin(), lock.Types.end(),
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
		AddNames(builder, "FormerNames", type.FormerNames);
		std::vector<FString> entries = type.Entries;
		SortNames(entries);
		AddNames(builder, "Entries", entries);
		if (!type.Fields.empty())
		{
			builder.Key("Fields", 0u, 0u);
			builder.BeginMap(0u, 0u);
			for (const SSchemaLockField& field : type.Fields)
			{
				builder.Key(field.Name.View(), 0u, 0u);
				builder.BeginMap(0u, 0u);
				builder.Key("Kind", 0u, 0u);
				AddText(builder, field.Kinds.empty() ? FStringView("Struct") : FStringView(enum_::ToString(field.Kinds[0])));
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
		return reader.Fail(version, FString::Format("it is FormatVersion {}, newer than this engine's {}: written by a newer "
			"engine", *number, SchemaLockFormatVersion));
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
	std::sort(Out.Types.begin(), Out.Types.end(),
		[] (const SSchemaLockType& A, const SSchemaLockType& B) { return A.Name.View() < B.Name.View(); });
	return true;
}

void CheckSchemaLock (const SSchemaLock& Lock, const SSchemaLock& Live, FStringView Subject, std::vector<SDiagnostic>& Out)
{
	SChecker checker { Lock, Live, Subject, Out, {} };
	checker.CheckLocked();
	checker.CheckLive();
}
}
