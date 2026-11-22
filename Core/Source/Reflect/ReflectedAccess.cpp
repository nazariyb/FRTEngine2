#include "Reflect/ReflectedAccess.h"

#include "Reflect/TypeRegistry.h"


namespace frt::reflect
{
namespace
{
[[nodiscard]] bool IsDecimalIndex (FStringView Segment) noexcept
{
	if (Segment.IsEmpty() || Segment.Len() > 9u)
	{
		return false;
	}
	for (const char ch : Segment)
	{
		if (ch < '0' || ch > '9')
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] const CTypeRegistry& GetRegistryOf (const SWalkOptions& Options) noexcept
{
	return Options.Registry != nullptr ? *Options.Registry : CTypeRegistry::Get();
}

// Type through its optionals (an optional is transparent in a path and in text).
[[nodiscard]] TypeId SkipOptionals (const CTypeRegistry& Registry, TypeId Type) noexcept
{
	for (uint32 depth = 0u; depth < MaxWalkDepth; ++depth)
	{
		const STypeInfo* info = Registry.Get(Type);
		if (info == nullptr || info->Kind != EKind::Optional)
		{
			break;
		}
		Type = info->Element;
	}
	return Type;
}
}


SReflectedPath ResolveReflectedPath (const CTypeRegistry& Registry, TypeId Type, FStringView Path) noexcept
{
	SReflectedPath out;
	out.Type = Type;
	out.bValid = Registry.Get(Type) != nullptr;
	FStringView rest = Path;
	FStringView keyField;   // the key field of the keyed array the next segment enters, if it does
	for (uint32 depth = 0u; out.bValid && !rest.IsEmpty(); ++depth)
	{
		if (depth > MaxWalkDepth)
		{
			return {};
		}
		const SStringSplit split = rest.SplitFirst('.');
		const FStringView segment = split.Left;
		rest = split.bFound ? split.Right : FStringView();
		const TypeId current = SkipOptionals(Registry, out.Type);
		const STypeInfo* info = Registry.Get(current);
		if (info == nullptr || segment.IsEmpty())
		{
			return {};
		}
		switch (info->Kind)
		{
		case EKind::Struct:
		{
			// `$`-keys are the document's, never a field ([G7]).
			const SFieldInfo* field = segment.StartsWith('$') ? nullptr : FindSerializedField(Registry, current, segment);
			if (field == nullptr || HasAnyFlags(field->Flags, EFieldFlags::Transient))
			{
				return {};
			}
			out.Type = field->Type;
			out.Field = field;
			out.KeyField = {};
			keyField = field->KeyField;
			break;
		}
		case EKind::Array:
			if (keyField.IsEmpty() && !IsDecimalIndex(segment))
			{
				return {};
			}
			out.Type = info->Element;
			out.Field = nullptr;
			out.KeyField = keyField;
			keyField = {};
			break;
		case EKind::StringMap:
			out.Type = info->Element;
			out.Field = nullptr;
			out.KeyField = {};
			keyField = {};
			break;
		default:
			return {};
		}
	}
	return out;
}


CTreeLayersAccess::CTreeLayersAccess (TypeId InType, const SWalkOptions& InOptions) noexcept
	: Type(InType)
	, Options(InOptions)
{}

void CTreeLayersAccess::SetTrees (HDataNode InOwn, HDataNode InEffective) noexcept
{
	Own = InOwn;
	Effective = InEffective;
}

HDataNode CTreeLayersAccess::Find (HDataNode Root, FStringView Path) const
{
	if (Path.IsEmpty())
	{
		return Root;
	}
	if (!ResolveReflectedPath(GetRegistryOf(Options), Type, Path).bValid)
	{
		return {};
	}
	return Root.Find(Path);
}

HDataNode CTreeLayersAccess::Read (FStringView Path) const
{
	return Find(Effective, Path);
}

bool CTreeLayersAccess::IsPresent (FStringView Path) const
{
	return !Path.IsEmpty() && Find(Own, Path).IsValid();
}

bool CTreeLayersAccess::ForEachField (FStringView Path, TFunctionRef<void (const SReflectedField&)> Visit) const
{
	const CTypeRegistry& registry = GetRegistryOf(Options);
	const SReflectedPath resolved = ResolveReflectedPath(registry, Type, Path);
	const TypeId structType = resolved.bValid ? SkipOptionals(registry, resolved.Type) : InvalidTypeId;
	const STypeInfo* info = registry.Get(structType);
	const HDataNode effective = Read(Path);
	if (info == nullptr || info->Kind != EKind::Struct || (!Path.IsEmpty() && !effective.IsMap()))
	{
		return false;
	}
	const HDataNode own = Path.IsEmpty() ? Own : Find(Own, Path);
	// A base's fields first, as every walker and the cooked stream order them.
	TypeId chain[MaxWalkDepth] = {};
	uint32 depth = 0u;
	for (TypeId each = structType; each != InvalidTypeId && depth < MaxWalkDepth; ++depth)
	{
		chain[depth] = each;
		const STypeInfo* level = registry.Get(each);
		each = level != nullptr ? level->Base : InvalidTypeId;
	}
	while (depth-- > 0u)
	{
		const STypeInfo* level = registry.Get(chain[depth]);
		for (const SFieldInfo& field : level->Fields)
		{
			if (HasAnyFlags(field.Flags, EFieldFlags::Transient))
			{
				continue;
			}
			SReflectedField shown;
			shown.Field = &field;
			shown.Path = Path.IsEmpty() ? FString(field.Name) : FString::Format("{}.{}", Path, field.Name);
			shown.bKeyField = !resolved.KeyField.IsEmpty() && field.Name == resolved.KeyField;
			shown.Value = shown.bKeyField || !effective.IsMap() ? HDataNode() : effective.FindChild(field.Name);
			shown.bPresent = own.IsMap() && own.FindChild(field.Name).IsValid();
			Visit(shown);
		}
	}
	return true;
}


CTypedInstanceAccess::CTypedInstanceAccess (TypeId InType, const void* Object, const SWalkOptions& InOptions)
	: CTreeLayersAccess(InType, InOptions)
{
	(void)WriteTree(InType, Object, nullptr, Full, InOptions, &Report);
	const HDataNode defaults = GetRegistryOf(InOptions).GetDefaultsTree(InType);
	if (!Full.IsEmpty())
	{
		Overrides = MakeOverrides(InType, defaults, Full.GetRoot(), InOptions);
	}
	SetTrees(Overrides.IsEmpty() ? HDataNode() : Overrides.GetRoot(), Full.IsEmpty() ? HDataNode() : Full.GetRoot());
}
}
