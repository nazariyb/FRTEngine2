#pragma once

#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Reflect/TypeDesc.h"


namespace frt
{
struct SDiagnostic;
}


/**
 * The schema lock (design §6.6, M5 brief G5): a committed record of the serialized shape of every reflected type a
 * module registers, so that changing C++ in a way that would orphan data in files fails a check (TYPE002) instead of
 * silently turning keys into unknown fields. Frykholm's "implicit member names became the file format" regret, made a
 * build error.
 *
 * One file per module: `Schemas/Core.types.lock.yml` for the engine, `<project>/Schemas/<Module>.types.lock.yml` for a
 * game module (GetSchemaLockPath). A module that registers no named type has no lock file. Only `FRT.bat assets
 * schema-lock --update` writes it (through the VCS provider); `assets schema-lock`, `assets validate` and a Core-Test
 * (engine) check it.
 *
 * What a lock holds, per named type of the module (a struct, enum, flag enum or custom value type; scalars, containers
 * and references are named after what they hold and have no entry of their own): its name, kind, role, version, base
 * type (meta::Base, FormatVersion 2) and former names; for an enum or flag enum its entry names (files write enums by name, §6.3.3), sorted, and
 * each entry's former names (FRT_ENUM_FORMER_NAMES, FormatVersion 3, M6 decision 8); and per field -
 * the type's own fields after its base chain's, so what a document of the type holds - the serialized name, the kind,
 * the kinds of the elements below a container (TArray, TStringMap, std::optional) down to the leaf, the field type's
 * registered name ("int32", "Game.FireMode", "Array<Game.FireMode>", "SoftAssetRef<frt.Texture>"), a keyed array's key
 * field (meta::Keyed, `Keyed: Name`) and the field's former names. FRT_TRANSIENT members are not serialized and have no entry. Upgrader versions are read from the live
 * registry for the check and never written.
 *
 * The bytes, written by the canonical emitter (§3.7; LF, final newline, no BOM):
 *
 *     FormatVersion: 3
 *     Module: DemoGame
 *     Types:
 *       Game.WeaponData:
 *         Kind: Struct
 *         Role: DataAsset
 *         Version: 3
 *         Base: Game.Item
 *         FormerNames: [Game.Weapon]
 *         Fields:
 *           Damage: { Kind: Float, Type: float, FormerNames: [BaseDamage] }
 *           FireModes: { Kind: Array, Elements: [Struct], Keyed: Name, Type: "Array<Game.FireMode>" }
 *       Game.Grade:
 *         Kind: Enum
 *         Role: Plain
 *         Version: 1
 *         Entries: [Common, Epic, Rare]
 *         EntryFormerNames:
 *           Epic: [Legendary]
 *
 * Types, fields and entries are sorted by name (ordinal), so the file does not change when C++ members are reordered
 * (which changes nothing in files either, §6.6) and two people adding different types or fields merge cleanly.
 * Base and FormerNames are omitted when empty, Elements for a field that is no container, Keyed for a field that is no keyed
 * array, Entries for a type that is no enum, EntryFormerNames when no entry has a former name (an entry without one is
 * not listed there).
 *
 * Roots and nested types. A DataAsset or TableRow type is a root: documents name it (`$type`, `$rowType`) and its
 * meta::Version and upgraders convert what its files hold, nested structs included (RunUpgraders runs the document
 * type's upgraders, or a table's row type's, over the whole tree). An ImporterSettings or Component type is a root
 * without upgraders (a meta's Settings; from the gameplay milestone a world's component map): registration refuses a
 * Version above 1 or an upgrader on either until their upgraders exist (settings upgraders driven by a .meta's
 * SettingsVersion; component upgraders, [G7]). A Plain struct or enum is
 * held only under the fields of a root, so its own version excuses nothing (registration refuses a Version or an
 * upgrader on it): it is judged through every locked field, of any root of the module, that leads to it (directly, as
 * a base, or nested deeper), with that root's excuse, and reported under the field's path naming the root. A locked
 * Plain struct or enum that no locked field of the module leads to is checked by itself with no excuse (other modules'
 * documents may hold it: a Core struct in a game's data).
 *
 * The check (CheckSchemaLock) reports TYPE002, an error, for:
 * - a serialized name gone without a FormerName or an upgrader: a field of a locked type that the live type has neither
 *   under its name nor as a former name of one of its fields, unless the owning document type's Version went up past
 *   the locked one with an upgrader whose FromVersion is the locked version or later (the check assumes that upgrader
 *   rewrites the name: a version step without an upgrader is the identity, and which upgrader handles which name is not
 *   in the lock); an entry of a locked enum or flag enum that the live one has neither under its name nor as a former
 *   name of one of its entries (FRT_ENUM_FORMER_NAMES), under the same rule; a DataAsset or TableRow type (its name is a
 *   document's `$type` or `$rowType`) that no live type of the module has under its name or its FormerTypeNames, or
 *   whose live type now has another role (documents naming it stop routing, TYPE001); a Plain struct or enum, an
 *   importer-settings or a component type gone that no locked field of the module leads to (one a field leads to is
 *   reported through that field);
 * - the same below a field: the locked leaf struct's or enum's fields or entries against the live leaf type's (the same
 *   type, the one it was renamed to through FormerTypeNames, or another type the field now points at), reported under
 *   the field's path ("Game.Weapon.FireModes.Burst", "Game.Weapon.Grade") with the root's excuse; each pair of leaf
 *   types once per root;
 * - a kind change outside the built-in conversion table (reflect::IsBuiltinConversion) without the owning document
 *   type's version bump: the kind chains of the locked and the live field, with std::optional left out (an optional
 *   value is written as the value), must be equally long and convert pairwise, and their key fields must be equal (a
 *   keyed array is a map in text and a plain one a sequence, so turning one into the other, or changing the key, is a
 *   kind change), unless the live key field is the locked one renamed: the live element type's key field lists the
 *   locked key in its meta::FormerNames (files hold the keys as map keys, which fill the renamed field alike);
 * - a former name reused: a former name of a live type that is also a live type's name or another live type's former
 *   name, a former name of a live field that is also another field's name or former name in the same type, or a former
 *   name the lock holds (of a type, or of a field of a locked type, or of an entry of a locked enum) that the module now
 *   uses, as a name or a former name, for a different type, field or entry; and the same inside a live enum (an entry's
 *   former name that is another entry's name or former name; registration refuses these, so only a lock built by hand
 *   holds one).
 * Each diagnostic has the caller's Subject (the lock file's mount path), FieldPath "Type", "Type.Field", "Type.Entry"
 * or a field path through a root, and a message that says what to do, naming `FRT.bat assets schema-lock --update`
 * (with --engine for Core's lock) for a change no file can be affected by. Types of other modules, added types, fields
 * and entries are not reported.
 *
 * Main thread for BuildSchemaLock (it reads the type registry); the rest is plain data, safe anywhere.
 */
namespace frt::reflect
{
class CTypeRegistry;

// 2: a type's Base. 3: each enum entry's former names (M6 decision 8). Locks of FormatVersion 1 (no Base) and 2 (no entry
// former names) read; `schema-lock --update` rewrites them at 3.
inline constexpr uint32 SchemaLockFormatVersion = 3u;

struct SSchemaLockField
{
	FString Name;
	// The field's kind first, then each container's element kind down to the leaf: { Int32 }, { Array, Struct },
	// { Array, Optional, Float }. Never empty.
	std::vector<EKind> Kinds;
	FString Keyed;                          // meta::Keyed: a keyed array's key field; empty for any other field
	FString Type;                           // the field type's registered name
	std::vector<FString> FormerNames;       // meta::FormerNames, in declaration order

	[[nodiscard]] bool operator== (const SSchemaLockField&) const = default;
};

// One enum entry that has former names (FormatVersion 3).
struct SSchemaLockEntryFormerNames
{
	FString Entry;
	std::vector<FString> FormerNames;       // FRT_ENUM_FORMER_NAMES, in declaration order

	[[nodiscard]] bool operator== (const SSchemaLockEntryFormerNames&) const = default;
};

struct SSchemaLockType
{
	FString Name;
	EKind Kind = EKind::Struct;
	ETypeRole Role = ETypeRole::Plain;
	uint32 Version = 1u;
	FString Base;                           // meta::Base: the base type's name; empty for none
	std::vector<FString> FormerNames;       // meta::FormerTypeNames, in declaration order
	std::vector<FString> Entries;           // Enum, Flags: the entry names, sorted (ordinal); empty otherwise
	// Enum, Flags: the entries that have former names, sorted by entry name (ordinal); empty otherwise.
	std::vector<SSchemaLockEntryFormerNames> EntryFormerNames;
	std::vector<SSchemaLockField> Fields;   // the base chain's fields and the type's own, sorted by name (ordinal)
	// FromVersion of each upgrader (meta::Upgrade): filled by BuildSchemaLock for the check, never written or read.
	std::vector<uint32> UpgradeVersions;

	[[nodiscard]] bool operator== (const SSchemaLockType&) const = default;
};

struct SSchemaLock
{
	uint32 FormatVersion = SchemaLockFormatVersion;
	FString Module;
	std::vector<SSchemaLockType> Types;     // sorted by name (ordinal)

	[[nodiscard]] bool operator== (const SSchemaLock&) const = default;
};

// "Schemas/<Module>.types.lock.yml", relative to the engine root (Module "Core") or the project root.
[[nodiscard]] FRT_CORE_API FString GetSchemaLockPath (FStringView Module);

/**
 * The live lock of Module: every bound named type whose registering module is Module ("Core" for Core's types), with
 * the upgrader versions filled. Types sorted by name; Types empty when the module registers none (then it has no lock
 * file). Main thread: it reads the registry's STypeInfo, never a descriptor.
 */
[[nodiscard]] FRT_CORE_API SSchemaLock BuildSchemaLock (const CTypeRegistry& Registry, FStringView Module);

/**
 * Lock's canonical bytes into Out (replacing it); its Types are written sorted by name whatever their order, and its
 * fields sorted by name. False with Out empty when the text cannot be written (a name the emitter refuses), with
 * OutError's Message set; the caller fills File and Subject.
 */
[[nodiscard]] FRT_CORE_API bool EmitSchemaLock (const SSchemaLock& Lock, FString& Out, SDiagnostic* OutError = nullptr);

/**
 * A lock file's text into Out (replacing it; Types sorted by name). False when it is not a lock this build can read:
 * a YAML error, a missing or newer FormatVersion, an unknown kind or role name, a field without a kind; OutError then
 * has Code TYPE002, Severity Error, Line, Column and Message (the caller fills File and Subject).
 */
[[nodiscard]] FRT_CORE_API bool ParseSchemaLock (FStringView Text, SSchemaLock& Out, SDiagnostic* OutError = nullptr);

/**
 * Lock (the committed file) against Live (BuildSchemaLock of the same module): appends one TYPE002 diagnostic per
 * violation to Out, in the order of Lock's types, then Live's, each with Subject. Nothing appended means the lock holds.
 */
FRT_CORE_API void CheckSchemaLock (const SSchemaLock& Lock, const SSchemaLock& Live, FStringView Subject,
	std::vector<SDiagnostic>& Out);
}
