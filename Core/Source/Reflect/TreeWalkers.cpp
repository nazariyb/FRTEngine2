#include "Reflect/TreeWalkers.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <new>
#include <utility>

#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/TypeRegistry.h"


namespace frt::reflect
{
namespace
{
// Reserving more elements than this for a cooked array waits for the elements to arrive: a corrupt count must not
// allocate count * sizeof(element) before the first element is checked.
constexpr uint32 MaxCookedReserve = 4096u;

// A typed reference no text form is known for, carried by its ids through a tree (WriteTree against a baseline, the C++
// defaults layer): "$unresolved:<SAssetId64 hex>:<row id hex>", a Raw node. ParseReference reads it back exactly.
constexpr FStringView IdMarkerPrefix = "$unresolved:";
constexpr uint32 IdMarkerLength = 12u + 16u + 1u + 16u;

[[nodiscard]] FString MakeIdMarker (assets::SAssetId64 Id, uint64 RowId)
{
	return FString::Format("$unresolved:{:016x}:{:016x}", Id.Value, RowId);
}

[[nodiscard]] bool ParseHex64 (FStringView Text, uint64& Out) noexcept
{
	uint64 value = 0u;
	for (const char ch : Text)
	{
		uint64 digit = 0u;
		if (ch >= '0' && ch <= '9')
		{
			digit = static_cast<uint64>(ch - '0');
		}
		else if (ch >= 'a' && ch <= 'f')
		{
			digit = static_cast<uint64>(ch - 'a' + 10);
		}
		else
		{
			return false;
		}
		value = (value << 4u) | digit;
	}
	Out = value;
	return true;
}

[[nodiscard]] bool ParseIdMarker (FStringView Text, assets::SAssetId64& OutId, uint64& OutRow) noexcept
{
	return Text.Len() == IdMarkerLength && Text.Left(IdMarkerPrefix.Len()) == IdMarkerPrefix && Text[28u] == ':'
		&& ParseHex64(Text.Mid(12u, 16u), OutId.Value) && ParseHex64(Text.RightChop(29u), OutRow);
}

[[nodiscard]] CTypeRegistry& GetRegistry (const SWalkOptions& Options) noexcept
{
	return Options.Registry != nullptr ? *Options.Registry : CTypeRegistry::Get();
}

[[nodiscard]] bool IsRowReferenceKind (EKind Kind) noexcept
{
	return Kind == EKind::RowRef || Kind == EKind::SoftRowRef;
}

[[nodiscard]] FStringLiteral DescribeNode (HDataNode Node) noexcept
{
	switch (Node.GetKind())
	{
		case EDataNodeKind::Null: return "nothing";
		case EDataNodeKind::Scalar: return "a scalar";
		case EDataNodeKind::Map: return "a map";
		case EDataNodeKind::Sequence: return "a sequence";
		case EDataNodeKind::Raw: return "a raw subtree";
	}
	return "a node";
}

// A map's children in the byte order of their keys (keyed arrays and string maps are written and cooked so).
[[nodiscard]] std::vector<uint32> SortedChildren (HDataNode Map)
{
	std::vector<uint32> order(Map.GetCount());
	for (uint32 i = 0u; i < order.size(); ++i)
	{
		order[i] = i;
	}
	std::sort(order.begin(), order.end(), [&Map] (uint32 A, uint32 B) { return Map.GetKey(A) < Map.GetKey(B); });
	return order;
}

[[nodiscard]] FString& AsString (void* Value) noexcept
{
	return *reinterpret_cast<FString*>(Value);
}

[[nodiscard]] const FString& AsString (const void* Value) noexcept
{
	return *reinterpret_cast<const FString*>(Value);
}

[[nodiscard]] assets::SAssetId64 LoadId (const void* Value) noexcept
{
	assets::SAssetId64 id;
	std::memcpy(&id.Value, Value, sizeof(id.Value));
	return id;
}

[[nodiscard]] assets::SRowKey LoadRowKey (const void* Value) noexcept
{
	assets::SRowKey key;
	std::memcpy(&key.Table.Value, Value, sizeof(uint64));
	std::memcpy(&key.RowId, static_cast<const uint8*>(Value) + sizeof(uint64), sizeof(uint64));
	return key;
}

void StoreId (void* Value, assets::SAssetId64 Id) noexcept
{
	std::memcpy(Value, &Id.Value, sizeof(Id.Value));
}

void StoreRowKey (void* Value, const assets::SRowKey& Key) noexcept
{
	std::memcpy(Value, &Key.Table.Value, sizeof(uint64));
	std::memcpy(static_cast<uint8*>(Value) + sizeof(uint64), &Key.RowId, sizeof(uint64));
}

// ---- What every walker shares: the registry, the options, the report and the field path ----


class CWalker
{
public:
	CWalker (const SWalkOptions& InOptions, SWalkReport* InReport) noexcept
		: Registry(GetRegistry(InOptions))
		, Options(InOptions)
		, Report(InReport)
	{}

	[[nodiscard]] bool HasFailed () const noexcept { return bFailed; }

protected:
	// One step of the field path: a key (a view into the tree or the registry, alive while its scope is) or an index.
	struct SSegment
	{
		FStringView Key;
		uint32 Index = 0u;
		bool bIndex = false;
	};


	// The field path is a stack of segments; its text is made only when a diagnostic needs it.
	class CPathScope
	{
	public:
		CPathScope (CWalker& InWalker, FStringView Segment)
			: Walker(InWalker)
		{
			Walker.Segments.push_back(SSegment { Segment, 0u, false });
			++Walker.Depth;
		}

		CPathScope (CWalker& InWalker, uint32 Index)
			: Walker(InWalker)
		{
			Walker.Segments.push_back(SSegment { {}, Index, true });
			++Walker.Depth;
		}

		~CPathScope ()
		{
			Walker.Segments.pop_back();
			--Walker.Depth;
		}

		CPathScope (const CPathScope&) = delete;
		CPathScope& operator= (const CPathScope&) = delete;

	private:
		CWalker& Walker;
	};


	[[nodiscard]] FString BuildPath () const
	{
		FString path;
		for (const SSegment& segment : Segments)
		{
			if (!path.IsEmpty())
			{
				path += '.';
			}
			if (segment.bIndex)
			{
				path += FString::Format("{}", segment.Index);
			}
			else
			{
				path += segment.Key;
			}
		}
		return path;
	}

	[[nodiscard]] const STypeInfo* Info (TypeId Type) const noexcept { return Registry.Get(Type); }

	void Error (HDataNode Node, FString Message)
	{
		bFailed = true;
		if (Report == nullptr)
		{
			return;
		}
		SDiagnostic diagnostic;
		diagnostic.Severity = ESeverity::Error;
		diagnostic.Subject = FString(Options.Subject);
		diagnostic.Line = Node.GetLine();
		diagnostic.Column = Node.GetColumn();
		diagnostic.FieldPath = BuildPath();
		diagnostic.Message = std::move(Message);
		Report->Diagnostics.push_back(std::move(diagnostic));
	}

	void Redirected () noexcept
	{
		if (Report != nullptr)
		{
			Report->bThroughRedirect = true;
		}
	}

	[[nodiscard]] bool TooDeep (HDataNode Node)
	{
		if (Depth <= MaxWalkDepth)
		{
			return false;
		}
		Error(Node, FString::Format("nested deeper than {} levels", MaxWalkDepth));
		return true;
	}

	// A struct's field by its key (FindSerializedField: exact names first, then FormerNames).
	[[nodiscard]] const SFieldInfo* FindField (TypeId Type, FStringView Key, bool* bFormer = nullptr) const noexcept
	{
		return FindSerializedField(Registry, Type, Key, bFormer);
	}

	// Every serialized field of a struct, its base's first.
	template <typename TVisit>
	void ForEachField (TypeId Type, TVisit&& Visit, uint32 Depth = 0u) const
	{
		const STypeInfo* info = Info(Type);
		if (info == nullptr || info->Kind != EKind::Struct || Depth > MaxWalkDepth)
		{
			return;
		}
		if (info->Base != InvalidTypeId)
		{
			ForEachField(info->Base, Visit, Depth + 1u);
		}
		for (const SFieldInfo& field : info->Fields)
		{
			if (!HasAnyFlags(field.Flags, EFieldFlags::Transient))
			{
				Visit(field);
			}
		}
	}

	// The node of Field in Map: by its name, else by one of its FormerNames.
	[[nodiscard]] HDataNode FindFieldNode (HDataNode Map, const SFieldInfo& Field)
	{
		if (const HDataNode node = Map.FindChild(Field.Name); node.IsValid())
		{
			return node;
		}
		for (const FStringView former : Field.FormerNames)
		{
			if (const HDataNode node = Map.FindChild(former); node.IsValid())
			{
				Redirected();
				return node;
			}
		}
		return {};
	}

	[[nodiscard]] const SContainerOps* GetContainerOps (const STypeInfo& InfoOf) const noexcept
	{
		return InfoOf.bBound && InfoOf.Desc != nullptr ? InfoOf.Desc->Container : nullptr;
	}

	[[nodiscard]] const SCustomOps* GetCustomOps (const STypeInfo& InfoOf) const noexcept
	{
		return InfoOf.bBound && InfoOf.Desc != nullptr ? InfoOf.Desc->Custom : nullptr;
	}

	// An enum value's entry name, or empty.
	[[nodiscard]] static FStringView FindEnumName (const STypeInfo& Enum, int64 Value) noexcept
	{
		for (const SEnumEntryInfo& entry : Enum.EnumEntries)
		{
			if (entry.Value == Value)
			{
				return entry.Name;
			}
		}
		return {};
	}

	[[nodiscard]] static int64 LoadEnum (const STypeInfo& Enum, const void* Value) noexcept
	{
		uint64 bits = 0u;
		std::memcpy(&bits, Value, Enum.EnumUnderlyingSize);
		if (Enum.bEnumSigned && Enum.EnumUnderlyingSize < 8u)
		{
			const uint32 shift = 64u - 8u * Enum.EnumUnderlyingSize;
			return static_cast<int64>(bits << shift) >> shift;
		}
		return static_cast<int64>(bits);
	}

	// An enum's value from its name (or a flags' from a sequence of names), a former name of an entry included (the
	// redirect bit); false with the reason reported.
	bool ParseEnum (const STypeInfo& Enum, HDataNode Node, uint64& OutBits)
	{
		const auto findValue = [this, &Enum] (FStringView Name, int64& Out)
		{
			bool bFormer = false;
			const SEnumEntryInfo* entry = FindEnumEntry(Enum, Name, &bFormer);
			if (entry == nullptr)
			{
				return false;
			}
			if (bFormer)
			{
				Redirected();
			}
			Out = entry->Value;
			return true;
		};
		const auto listNames = [&Enum]
		{
			FString names;
			for (const SEnumEntryInfo& entry : Enum.EnumEntries)
			{
				if (!names.IsEmpty())
				{
					names += ", ";
				}
				names += entry.Name;
			}
			return names;
		};
		if (Enum.Kind == EKind::Flags && Node.IsSequence())
		{
			uint64 bits = 0u;
			for (uint32 i = 0u; i < Node.GetCount(); ++i)
			{
				const HDataNode item = Node.GetValue(i);
				int64 value = 0;
				if (!item.IsScalar() || !findValue(item.GetText(), value))
				{
					Error(
						item,
						FString::Format("'{}' is not a value of {} ({})", item.GetText(), Enum.Name, listNames()));
					return false;
				}
				bits |= static_cast<uint64>(value);
			}
			OutBits = bits;
			return true;
		}
		int64 value = 0;
		if (!Node.IsScalar())
		{
			Error(Node, FString::Format("expected a value of {} by name, found {}", Enum.Name, DescribeNode(Node)));
			return false;
		}
		if (!findValue(Node.GetText(), value))
		{
			Error(Node, FString::Format("'{}' is not a value of {} ({})", Node.GetText(), Enum.Name, listNames()));
			return false;
		}
		OutBits = static_cast<uint64>(value);
		return true;
	}

	// A reference's §4.4 map as the typed form: asset references give their SAssetId64, row references their table's
	// main id and the row id.
	bool ParseReference (EKind Kind, HDataNode Node, assets::SAssetId64& OutId, assets::SRowKey& OutRow)
	{
		if (Node.GetKind() == EDataNodeKind::Raw)
		{
			// The ids of a reference with no text form (the C++ defaults layer, WriteTree against a baseline).
			uint64 rowId = 0u;
			assets::SAssetId64 id;
			if (!ParseIdMarker(Node.GetText(), id, rowId))
			{
				Error(Node, FString("expected a reference, found a raw subtree"));
				return false;
			}
			OutId = IsRowReferenceKind(Kind) ? assets::SAssetId64 {} : id;
			OutRow = IsRowReferenceKind(Kind) ? assets::SRowKey { id, rowId } : assets::SRowKey {};
			return true;
		}
		assets::SArchiveRef ref;
		SDiagnostic error;
		if (!ReadAssetRefNode(Node, ref, &error))
		{
			FString message = std::move(error.Message);
			if (!error.FieldPath.IsEmpty())
			{
				message = FString::Format("{} (at '{}')", message, error.FieldPath);
			}
			Error(Node, std::move(message));
			return false;
		}
		OutId = {};
		OutRow = {};
		if (ref.IsNull())
		{
			return true;
		}
		if (IsRowReferenceKind(Kind))
		{
			if (!ref.IsRow())
			{
				Error(Node, FString("expected a row reference ({ $asset, row }), found an asset reference"));
				return false;
			}
			OutRow.Table = assets::MakeAssetId64(assets::SAssetId { ref.Id.Guid, 0u });
			OutRow.RowId = ref.Id.SubId;
			return true;
		}
		if (ref.IsRow())
		{
			Error(Node, FString("expected an asset reference ({ $asset, sub? }), found a row reference"));
			return false;
		}
		OutId = assets::MakeAssetId64(ref.Id);
		return true;
	}

	CTypeRegistry& Registry;
	const SWalkOptions& Options;
	SWalkReport* Report = nullptr;
	std::vector<SSegment> Segments;
	uint32 Depth = 0u;
	bool bFailed = false;
};


// ---- Tree -> typed ----


class CTypedReader final : public CWalker
{
public:
	using CWalker::CWalker;

	bool ReadValue (TypeId Type, HDataNode Node, void* Value, FStringView KeyField)
	{
		const STypeInfo* info = Info(Type);
		if (info == nullptr)
		{
			Error(Node, FString("the field's type is not registered"));
			return false;
		}
		if (TooDeep(Node))
		{
			return false;
		}
		if (Node.IsNull())
		{
			// A null leaves a scalar or a struct as it is; it empties what has an empty state.
			if (info->Kind == EKind::Optional)
			{
				if (const SContainerOps* ops = GetContainerOps(*info); ops != nullptr && ops->Clear != nullptr)
				{
					ops->Clear(Value);
				}
			}
			else if (info->Kind == EKind::AssetRef || info->Kind == EKind::SoftAssetRef)
			{
				StoreId(Value, {});
			}
			else if (IsRowReferenceKind(info->Kind))
			{
				StoreRowKey(Value, {});
			}
			return true;
		}

		switch (info->Kind)
		{
			case EKind::Bool:
			case EKind::Int8:
			case EKind::Int16:
			case EKind::Int32:
			case EKind::Int64:
			case EKind::UInt8:
			case EKind::UInt16:
			case EKind::UInt32:
			case EKind::UInt64:
			case EKind::Float:
			case EKind::Double:
			{
				uint64 bits = 0u;
				FString message;
				if (!ReadScalarAs(Node, info->Kind, bits, &message))
				{
					Error(Node, std::move(message));
					return false;
				}
				if (info->Kind == EKind::Bool)
				{
					*static_cast<bool*>(Value) = bits != 0u;
				}
				else
				{
					std::memcpy(Value, &bits, info->Size);
				}
				return true;
			}
			case EKind::String:
				if (!Node.IsScalar())
				{
					Error(Node, FString::Format("expected text, found {}", DescribeNode(Node)));
					return false;
				}
				AsString(Value) = FString(Node.GetText());
				return true;
			case EKind::Enum:
			case EKind::Flags:
			{
				uint64 bits = 0u;
				if (!ParseEnum(*info, Node, bits))
				{
					return false;
				}
				std::memcpy(Value, &bits, info->EnumUnderlyingSize);
				return true;
			}
			case EKind::Struct: return ReadStruct(Type, Node, Value);
			case EKind::Array: return ReadArray(*info, Node, Value, KeyField);
			case EKind::StringMap:
			{
				const SContainerOps* ops = GetContainerOps(*info);
				if (ops == nullptr || ops->Clear == nullptr || ops->Add == nullptr)
				{
					Error(Node, FString::Format("the string map type '{}' is not bound", info->Name));
					return false;
				}
				if (!Node.IsMap())
				{
					Error(Node, FString::Format("expected a map, found {}", DescribeNode(Node)));
					return false;
				}
				ops->Clear(Value);
				bool bOk = true;
				for (uint32 i = 0u; i < Node.GetCount(); ++i)
				{
					if (Node.GetValue(i).IsNull())
					{
						continue;   // a tombstone with nothing below it here
					}
					const FStringView key = Node.GetKey(i);
					CPathScope scope(*this, key);
					bOk = ReadValue(info->Element, Node.GetValue(i), ops->Add(Value, key), {}) && bOk;
				}
				return bOk;
			}
			case EKind::Optional:
			{
				const SContainerOps* ops = GetContainerOps(*info);
				if (ops == nullptr || ops->Add == nullptr)
				{
					Error(Node, FString::Format("the optional type '{}' is not bound", info->Name));
					return false;
				}
				return ReadValue(info->Element, Node, ops->Add(Value, {}), KeyField);
			}
			case EKind::AssetRef:
			case EKind::SoftAssetRef:
			case EKind::RowRef:
			case EKind::SoftRowRef:
			{
				assets::SAssetId64 id;
				assets::SRowKey row;
				if (!ParseReference(info->Kind, Node, id, row))
				{
					return false;
				}
				if (IsRowReferenceKind(info->Kind))
				{
					StoreRowKey(Value, row);
				}
				else
				{
					StoreId(Value, id);
				}
				return true;
			}
			case EKind::Custom:
			{
				const SCustomOps* ops = GetCustomOps(*info);
				if (ops == nullptr || ops->ReadTree == nullptr)
				{
					Error(Node, FString::Format("the custom type '{}' is not bound", info->Name));
					return false;
				}
				FString message;
				if (!ops->ReadTree(Node, Value, &message))
				{
					Error(
						Node,
						message.IsEmpty() ? FString::Format("not a value of {}", info->Name) : std::move(message));
					return false;
				}
				return true;
			}
			default:
				Error(Node, FString::Format("the kind {} is not read in M5", enum_::ToString(info->Kind)));
				return false;
		}
	}

	bool ReadStruct (TypeId Type, HDataNode Node, void* Value)
	{
		if (!Node.IsMap())
		{
			Error(Node, FString::Format("expected a map of fields, found {}", DescribeNode(Node)));
			return false;
		}
		bool bOk = true;
		for (uint32 i = 0u; i < Node.GetCount(); ++i)
		{
			const FStringView key = Node.GetKey(i);
			if (key.StartsWith('$'))
			{
				continue;
			}
			bool bFormer = false;
			const SFieldInfo* field = FindField(Type, key, &bFormer);
			if (field == nullptr)
			{
				continue;
			}
			if (bFormer)
			{
				// The current name wins over a former one written beside it (that key is then unknown).
				if (Node.FindChild(field->Name).IsValid())
				{
					continue;
				}
				Redirected();
			}
			CPathScope scope(*this, key);
			bOk = ReadValue(field->Type, Node.GetValue(i), static_cast<uint8*>(Value) + field->Offset, field->KeyField)
				&& bOk;
		}
		return bOk;
	}

	bool ReadArray (const STypeInfo& Array, HDataNode Node, void* Value, FStringView KeyField)
	{
		const SContainerOps* ops = GetContainerOps(Array);
		if (ops == nullptr || ops->Clear == nullptr || ops->Add == nullptr)
		{
			Error(Node, FString::Format("the array type '{}' is not bound", Array.Name));
			return false;
		}
		if (!KeyField.IsEmpty())
		{
			if (!Node.IsMap())
			{
				Error(Node, FString::Format("expected a map keyed by '{}', found {}", KeyField, DescribeNode(Node)));
				return false;
			}
			ops->Clear(Value);
			bool bOk = true;
			for (const uint32 i : SortedChildren(Node))
			{
				if (Node.GetValue(i).IsNull())
				{
					continue;   // a tombstone with nothing below it here
				}
				const FStringView key = Node.GetKey(i);
				CPathScope scope(*this, key);
				bOk = ReadKeyedElement(Array.Element, Node.GetValue(i), ops->Add(Value, {}), KeyField, key) && bOk;
			}
			return bOk;
		}
		if (!Node.IsSequence())
		{
			Error(Node, FString::Format("expected a sequence, found {}", DescribeNode(Node)));
			return false;
		}
		ops->Clear(Value);
		if (ops->Reserve != nullptr)
		{
			ops->Reserve(Value, Node.GetCount());
		}
		bool bOk = true;
		for (uint32 i = 0u; i < Node.GetCount(); ++i)
		{
			CPathScope scope(*this, i);
			bOk = ReadValue(Array.Element, Node.GetValue(i), ops->Add(Value, {}), {}) && bOk;
		}
		return bOk;
	}

	bool ReadKeyedElement (TypeId Element, HDataNode Node, void* Value, FStringView KeyField, FStringView Key)
	{
		const SFieldInfo* keyField = FindField(Element, KeyField);
		const STypeInfo* keyType = keyField != nullptr ? Info(keyField->Type) : nullptr;
		if (keyType == nullptr || keyType->Kind != EKind::String)
		{
			Error(Node, FString::Format("the key field '{}' is no string field of the element", KeyField));
			return false;
		}
		bool bOk = ReadStruct(Element, Node, Value);
		if (Node.IsMap())
		{
			if (const HDataNode written = Node.FindChild(KeyField);
				written.IsValid() && !written.IsNull() && written.GetText() != Key)
			{
				CPathScope scope(*this, KeyField);
				Error(
					written,
					FString::Format(
						"the key field '{}' says '{}', but the entry's key is '{}'", KeyField, written.GetText(), Key));
				bOk = false;
			}
		}
		AsString(static_cast<uint8*>(Value) + keyField->Offset) = FString(Key);
		return bOk;
	}
};


// ---- Typed -> tree ----


class CTreeWriter final : public CWalker
{
public:
	CTreeWriter (
		const SWalkOptions& InOptions,
		SWalkReport* InReport,
		bool bInRawUnresolved,
		bool bInDeprecated = false) noexcept
		: CWalker(InOptions, InReport)
		, bRawUnresolved(bInRawUnresolved)
		, bDeprecated(bInDeprecated)
	{}

	bool Write (TypeId Type, const void* Value, CDataTree& Out)
	{
		CDataTreeBuilder builder;
		WriteValue(Type, Value, {}, false, builder);
		SDiagnostic error;
		if (!builder.Finish(Out, &error))
		{
			Error({}, std::move(error.Message));
			Out = CDataTree();
		}
		return !HasFailed();
	}

	/**
	 * The C++ defaults layer of a merge stack (ReadEffective, WriteCookedFromTree) from the default instance of struct Type
	 * at Value, holding only what a merge needs from it: every keyed array and string map with entries (whole), reached
	 * through fields that merge per field (an Instanceable or Component struct, field by field; one an engaged optional
	 * holds, whole, since a read engages the optional afresh). Everything else the layer would say, the instance under
	 * the merge says already (a typed read keeps what a tree leaves out), so for most types the layer is empty (Out empty).
	 * The writer is made with bRawUnresolved and no IReferenceText, so references are their ids.
	 */
	bool WriteDefaultsLayer (TypeId Type, const void* Value, CDataTree& Out)
	{
		Out = CDataTree();
		const STypeInfo* info = Info(Type);
		if (info == nullptr || info->Kind != EKind::Struct || Value == nullptr || !HasMergeDefaults(Type, Value, 0u))
		{
			return true;
		}
		CDataTreeBuilder builder;
		builder.BeginMap(0u, 0u, ECollectionStyle::Block);
		WriteMergeDefaults(Type, Value, builder, 0u);
		builder.End();
		SDiagnostic error;
		if (!builder.Finish(Out, &error))
		{
			Error({}, std::move(error.Message));
			Out = CDataTree();
		}
		return !HasFailed();
	}

private:
	enum class EMergeDefault : uint8
	{
		None,
		Whole,
		Nested
	};

	// What the C++ defaults layer holds of one field's default value (WriteDefaultsLayer).
	[[nodiscard]] EMergeDefault ClassifyMergeDefault (const SFieldInfo& Field, const void* Member, uint32 Level) const
	{
		const STypeInfo* info = Info(Field.Type);
		if (info == nullptr || Level > MaxWalkDepth)
		{
			return EMergeDefault::None;
		}
		const EMergeUnit unit = GetMergeUnit(Field.Type, Field.Flags, !Field.KeyField.IsEmpty(), Options);
		if (unit == EMergeUnit::Whole)
		{
			return EMergeDefault::None;
		}
		if (info->Kind == EKind::Optional)
		{
			const SContainerOps* ops = GetContainerOps(*info);
			return ops != nullptr && ops->GetCount != nullptr && ops->GetCount(Member) != 0u
				? EMergeDefault::Whole
				: EMergeDefault::None;
		}
		if (unit == EMergeUnit::PerKey)
		{
			const SContainerOps* ops = GetContainerOps(*info);
			return ops != nullptr && ops->GetCount != nullptr && ops->GetCount(Member) != 0u
				? EMergeDefault::Whole
				: EMergeDefault::None;
		}
		return info->Kind == EKind::Struct && HasMergeDefaults(Field.Type, Member, Level + 1u)
			? EMergeDefault::Nested
			: EMergeDefault::None;
	}

	[[nodiscard]] bool HasMergeDefaults (TypeId Type, const void* Value, uint32 Level) const
	{
		bool bAny = false;
		ForEachField(Type, [&] (const SFieldInfo& field)
		{
			bAny = bAny
				|| ClassifyMergeDefault(field, static_cast<const uint8*>(Value) + field.Offset, Level)
					!= EMergeDefault::None;
		});
		return bAny;
	}

	void WriteMergeDefaults (TypeId Type, const void* Value, CDataTreeBuilder& B, uint32 Level)
	{
		ForEachField(Type, [&] (const SFieldInfo& field)
		{
			const void* member = static_cast<const uint8*>(Value) + field.Offset;
			const EMergeDefault what = ClassifyMergeDefault(field, member, Level);
			if (what == EMergeDefault::None)
			{
				return;
			}
			CPathScope scope(*this, field.Name);
			B.Key(field.Name, 0u, 0u);
			if (what == EMergeDefault::Whole)
			{
				WriteValue(field.Type, member, field.KeyField, HasAnyFlags(field.Flags, EFieldFlags::Flow), B);
				return;
			}
			B.BeginMap(0u, 0u, ECollectionStyle::Block);
			WriteMergeDefaults(field.Type, member, B, Level + 1u);
			B.End();
		});
	}

	void WriteValue (TypeId Type, const void* Value, FStringView KeyField, bool bFlow, CDataTreeBuilder& B)
	{
		const STypeInfo* info = Info(Type);
		if (info == nullptr || Depth > MaxWalkDepth)
		{
			Error({}, FString(info == nullptr ? "the field's type is not registered" : "nested too deeply"));
			B.Null(0u, 0u);
			return;
		}
		const ECollectionStyle style =
			bFlow || HasAnyFlags(info->Flags, EFieldFlags::Flow) ? ECollectionStyle::Flow : ECollectionStyle::Block;
		switch (info->Kind)
		{
			case EKind::Bool:
			{
				B.Scalar(
					*static_cast<const bool*>(Value) ? FStringView("true") : FStringView("false"), EScalarStyle::Plain,
					0u, 0u);
				return;
			}
			case EKind::Int8:
			case EKind::Int16:
			case EKind::Int32:
			case EKind::Int64:
			case EKind::UInt8:
			case EKind::UInt16:
			case EKind::UInt32:
			case EKind::UInt64:
			case EKind::Float:
			case EKind::Double:
			{
				uint64 bits = 0u;
				std::memcpy(&bits, Value, info->Size);
				FString text;
				AppendScalarText(text, info->Kind, bits);
				B.Scalar(text.View(), EScalarStyle::Plain, 0u, 0u);
				return;
			}
			case EKind::String: B.Scalar(AsString(Value).View(), EScalarStyle::DoubleQuoted, 0u, 0u); return;
			case EKind::Enum:
			{
				const int64 value = LoadEnum(*info, Value);
				const FStringView name = FindEnumName(*info, value);
				if (name.IsEmpty())
				{
					Error({}, FString::Format("{} is no value of {}", value, info->Name));
					FString text;
					AppendCanonicalNumber(text, value);
					B.Scalar(text.View(), EScalarStyle::Plain, 0u, 0u);
					return;
				}
				B.Scalar(name, EScalarStyle::Plain, 0u, 0u);
				return;
			}
			case EKind::Flags:
			{
				uint64 bits = static_cast<uint64>(LoadEnum(*info, Value));
				B.BeginSequence(0u, 0u, ECollectionStyle::Flow);
				for (const SEnumEntryInfo& entry : info->EnumEntries)
				{
					const uint64 mask = static_cast<uint64>(entry.Value);
					if (mask != 0u && (bits & mask) == mask)
					{
						B.Scalar(entry.Name, EScalarStyle::Plain, 0u, 0u);
						bits &= ~mask;
					}
				}
				B.End();
				if (bits != 0u)
				{
					Error({}, FString::Format("bits {:#x} name no value of {}", bits, info->Name));
				}
				return;
			}
			case EKind::Struct:
				B.BeginMap(0u, 0u, style);
				WriteFields(Type, Value, {}, B);
				B.End();
				return;
			case EKind::Array: WriteArray(*info, Value, KeyField, style, B); return;
			case EKind::StringMap:
			{
				const SContainerOps* ops = GetContainerOps(*info);
				if (ops == nullptr || ops->ForEach == nullptr)
				{
					Error({}, FString::Format("the string map type '{}' is not bound", info->Name));
					B.Null(0u, 0u);
					return;
				}
				struct SVisit
				{
					CTreeWriter* Writer;
					TypeId Element;
					CDataTreeBuilder* Builder;
				};
				SVisit visit { this, info->Element, &B };
				B.BeginMap(0u, 0u, style);
				ops->ForEach(Value, &visit, [] (void* User, FStringView Key, const void* Element)
				{
					SVisit& state = *static_cast<SVisit*>(User);
					CPathScope scope(*state.Writer, Key);
					state.Builder->Key(Key, 0u, 0u);
					state.Writer->WriteValue(state.Element, Element, {}, false, *state.Builder);
				});
				B.End();
				return;
			}
			case EKind::Optional:
			{
				const SContainerOps* ops = GetContainerOps(*info);
				const void* element =
					ops != nullptr && ops->GetElement != nullptr ? ops->GetElement(Value, 0u) : nullptr;
				if (element == nullptr)
				{
					B.Null(0u, 0u);
					return;
				}
				WriteValue(info->Element, element, KeyField, bFlow, B);
				return;
			}
			case EKind::AssetRef:
			case EKind::SoftAssetRef:
			case EKind::RowRef:
			case EKind::SoftRowRef: WriteReference(*info, Value, B); return;
			case EKind::Custom:
			{
				const SCustomOps* ops = GetCustomOps(*info);
				if (ops == nullptr || ops->WriteTree == nullptr || !ops->WriteTree(Value, B))
				{
					Error({}, FString::Format("the custom type '{}' cannot write this value", info->Name));
					if (!B.HasFailed())
					{
						B.Null(0u, 0u);
					}
				}
				return;
			}
			default:
				Error({}, FString::Format("the kind {} is not written in M5", enum_::ToString(info->Kind)));
				B.Null(0u, 0u);
				return;
		}
	}

	// Fields in descriptor order, a base's first, except SkipField (a keyed element's key) and Deprecated fields (read,
	// never written; but a defaults tree holds them, bDeprecated). An empty optional is null: its value, which an engaged
	// C++ default must not take back (the null rule).
	void WriteFields (TypeId Type, const void* Value, FStringView SkipField, CDataTreeBuilder& B)
	{
		ForEachField(Type, [&] (const SFieldInfo& field)
		{
			if ((!SkipField.IsEmpty() && field.Name == SkipField)
				|| (!bDeprecated && HasAnyFlags(field.Flags, EFieldFlags::Deprecated)))
			{
				return;
			}
			const void* member = static_cast<const uint8*>(Value) + field.Offset;
			CPathScope scope(*this, field.Name);
			B.Key(field.Name, 0u, 0u);
			WriteValue(field.Type, member, field.KeyField, HasAnyFlags(field.Flags, EFieldFlags::Flow), B);
		});
	}

	void WriteArray (
		const STypeInfo& Array,
		const void* Value,
		FStringView KeyField,
		ECollectionStyle Style,
		CDataTreeBuilder& B)
	{
		const SContainerOps* ops = GetContainerOps(Array);
		if (ops == nullptr || ops->GetCount == nullptr || ops->GetElement == nullptr)
		{
			Error({}, FString::Format("the array type '{}' is not bound", Array.Name));
			B.Null(0u, 0u);
			return;
		}
		const uint32 count = ops->GetCount(Value);
		if (!KeyField.IsEmpty())
		{
			const SFieldInfo* keyField = FindField(Array.Element, KeyField);
			const STypeInfo* keyType = keyField != nullptr ? Info(keyField->Type) : nullptr;
			if (keyType == nullptr || keyType->Kind != EKind::String)
			{
				Error({}, FString::Format("the key field '{}' is no string field of the element", KeyField));
				B.Null(0u, 0u);
				return;
			}
			std::vector<std::pair<FStringView, const void*>> entries;
			entries.reserve(count);
			for (uint32 i = 0u; i < count; ++i)
			{
				const void* element = ops->GetElement(Value, i);
				entries.emplace_back(AsString(static_cast<const uint8*>(element) + keyField->Offset).View(), element);
			}
			std::sort(entries.begin(), entries.end(), [] (const auto& A, const auto& B) { return A.first < B.first; });
			const STypeInfo* elementInfo = Info(Array.Element);
			const ECollectionStyle elementStyle =
				elementInfo != nullptr && HasAnyFlags(elementInfo->Flags, EFieldFlags::Flow)
					? ECollectionStyle::Flow
					: ECollectionStyle::Block;
			B.BeginMap(0u, 0u, Style);
			for (const auto& [key, element] : entries)
			{
				CPathScope scope(*this, key);
				if (!B.Key(key, 0u, 0u))
				{
					Error({}, FString::Format("two elements have the key '{}'", key));
					return;
				}
				B.BeginMap(0u, 0u, elementStyle);
				WriteFields(Array.Element, element, KeyField, B);
				B.End();
			}
			B.End();
			return;
		}
		B.BeginSequence(0u, 0u, Style);
		for (uint32 i = 0u; i < count; ++i)
		{
			CPathScope scope(*this, i);
			WriteValue(Array.Element, ops->GetElement(Value, i), {}, false, B);
		}
		B.End();
	}

	void WriteReference (const STypeInfo& Reference, const void* Value, CDataTreeBuilder& B)
	{
		const bool bRow = IsRowReferenceKind(Reference.Kind);
		const assets::SRowKey row = bRow ? LoadRowKey(Value) : assets::SRowKey {};
		const assets::SAssetId64 id = bRow ? row.Table : LoadId(Value);
		if (!id.IsValid())
		{
			B.Null(0u, 0u);
			return;
		}
		assets::SArchiveRef ref;
		const bool bKnown = Options.References != nullptr
			&& (bRow ? Options.References->RowToText(row, ref) : Options.References->AssetToText(id, ref));
		if (!bKnown)
		{
			if (bRawUnresolved)
			{
				// Kept apart from every real value until the overrides are known: only one the result needs is an error.
				B.Raw(MakeIdMarker(id, row.RowId).View(), 0u, 0u);
				return;
			}
			Error(
				{},
				FString::Format("the reference {:016x} has no text form here (no IReferenceText knows it)", id.Value));
			B.Null(0u, 0u);
			return;
		}
		FString message;
		if (!WriteAssetRefNode(B, ref, &message))
		{
			Error({}, std::move(message));
			if (!B.HasFailed())
			{
				B.Null(0u, 0u);
			}
		}
	}

	bool bRawUnresolved = false;
	bool bDeprecated = false;
};


// ---- The merge rule and its inverse ----


class CMerger final : public CWalker
{
public:
	using CWalker::CWalker;


	struct SContext
	{
		EMergeUnit Unit = EMergeUnit::Whole;
		TypeId Type = InvalidTypeId;   // PerField: the struct; PerKey: the element; Whole: the value's type
	};


	struct SChild
	{
		FStringView Key;   // canonical (a FormerName resolved to the field's name)
		const SFieldInfo* Field = nullptr;
		bool bFormer = false;
		TypeId Type = InvalidTypeId;
		EFieldFlags Flags = EFieldFlags::None;
		bool bKeyed = false;
	};


	[[nodiscard]] SContext RootContext (TypeId Type) const noexcept
	{
		const STypeInfo* info = Info(Type);
		if (info != nullptr && info->Kind != EKind::Struct)
		{
			return MakeContext(Type, EFieldFlags::None, false);
		}
		return { EMergeUnit::PerField, Type };
	}

	[[nodiscard]] SContext MakeContext (TypeId Type, EFieldFlags Flags, bool bKeyed) const noexcept
	{
		const EMergeUnit unit = GetMergeUnit(Type, Flags, bKeyed, Options);
		TypeId type = Type;
		const STypeInfo* info = Info(type);
		for (uint32 depth = 0u; info != nullptr && info->Kind == EKind::Optional && depth < MaxWalkDepth; ++depth)
		{
			type = info->Element;
			info = Info(type);
		}
		if (unit == EMergeUnit::PerKey)
		{
			return { unit, info != nullptr ? info->Element : InvalidTypeId };
		}
		return { unit, type };
	}

	[[nodiscard]] SChild ResolveChild (const SContext& Context, FStringView Key) const noexcept
	{
		SChild child;
		child.Key = Key;
		if (Context.Unit == EMergeUnit::PerField && Context.Type != InvalidTypeId && !Key.StartsWith('$'))
		{
			child.Field = FindField(Context.Type, Key, &child.bFormer);
			if (child.Field != nullptr)
			{
				child.Key = child.Field->Name;
				child.Type = child.Field->Type;
				child.Flags = child.Field->Flags;
				child.bKeyed = !child.Field->KeyField.IsEmpty();
			}
		}
		else if (Context.Unit == EMergeUnit::PerKey)
		{
			child.Type = Context.Type;
		}
		return child;
	}

	[[nodiscard]] SContext ChildContext (const SChild& Child, HDataNode Value) const noexcept
	{
		if (Child.Type != InvalidTypeId)
		{
			return MakeContext(Child.Type, Child.Flags, Child.bKeyed);
		}
		return { IsDollarIdMap(Value) ? EMergeUnit::PerKey : EMergeUnit::Whole, InvalidTypeId };
	}

	// A field whose null is its value, not a tombstone (the null rule); a per-key entry never is.
	[[nodiscard]] bool IsNullValueField (const SChild& Child) const noexcept
	{
		return Child.Field != nullptr && IsNullValueKind(Info(Child.Field->Type));
	}

	void MergeInto (CDataTreeEdit& Edit, uint32 Map, HDataNode Layer, const SContext& Context)
	{
		if (TooDeep(Layer))
		{
			return;
		}
		for (uint32 i = 0u; i < Layer.GetCount(); ++i)
		{
			const SChild child = ResolveChild(Context, Layer.GetKey(i));
			if (child.bFormer && Layer.FindChild(child.Key).IsValid())
			{
				continue;   // the current name, beside it in the same layer, wins
			}
			if (child.bFormer)
			{
				Redirected();
			}
			if (child.Field != nullptr)
			{
				for (const FStringView former : child.Field->FormerNames)
				{
					(void)Edit.Remove(Map, former);
				}
			}
			const HDataNode value = Layer.GetValue(i);
			if (value.IsNull())
			{
				if (IsNullValueField(child))
				{
					(void)Edit.SetNull(Map, child.Key);   // an optional's or a reference's empty value
				}
				else
				{
					(void)Edit.Remove(Map, child.Key);   // tombstone
				}
				continue;
			}
			const SContext childContext = ChildContext(child, value);
			if (childContext.Unit != EMergeUnit::Whole && value.IsMap())
			{
				uint32 existing = Edit.FindChild(Map, child.Key);
				if (Edit.GetKind(existing) != EDataNodeKind::Map)
				{
					existing = Edit.SetMap(Map, child.Key, value.GetCollectionStyle());
				}
				CPathScope scope(*this, child.Key);
				MergeInto(Edit, existing, value, childContext);
				continue;
			}
			(void)Edit.SetSubtree(Map, child.Key, value);
		}
	}

	// The child of Map whose canonical key under Context is Key (the exact name preferred over a former one).
	[[nodiscard]] HDataNode FindCanonical (HDataNode Map, const SContext& Context, FStringView Key) const noexcept
	{
		if (const HDataNode exact = Map.FindChild(Key); exact.IsValid())
		{
			return exact;
		}
		if (Context.Unit != EMergeUnit::PerField)
		{
			return {};
		}
		for (uint32 i = 0u; i < Map.GetCount(); ++i)
		{
			if (ResolveChild(Context, Map.GetKey(i)).Key == Key)
			{
				return Map.GetValue(i);
			}
		}
		return {};
	}

	[[nodiscard]] TypeId ValueTypeOf (const SContext& Context, FStringView Key) const noexcept
	{
		const SChild child = ResolveChild(Context, Key);
		return child.Type;
	}

	// The same content: scalars by text (and plainness outside text-valued types), maps as key sets, sequences in order.
	[[nodiscard]] bool SameValue (
		HDataNode A,
		HDataNode B,
		TypeId Type,
		EFieldFlags Flags,
		bool bKeyed,
		uint32 Level = 0u) const
	{
		if (A.IsNull() || B.IsNull())
		{
			return A.IsNull() && B.IsNull();
		}
		if (A.GetKind() != B.GetKind() || Level > MaxWalkDepth)
		{
			return false;
		}
		const SContext context = Type != InvalidTypeId ? MakeContext(Type, Flags, bKeyed) : SContext {};
		switch (A.GetKind())
		{
			case EDataNodeKind::Scalar:
			{
				if (A.GetText() != B.GetText())
				{
					return false;
				}
				const STypeInfo* info = Info(context.Type);
				const bool bText = info != nullptr && (info->Kind == EKind::String || info->Kind == EKind::Enum);
				return bText
					|| (A.GetScalarStyle() == EScalarStyle::Plain) == (B.GetScalarStyle() == EScalarStyle::Plain);
			}
			case EDataNodeKind::Raw: return A.GetText() == B.GetText();
			case EDataNodeKind::Map:
			{
				if (A.GetCount() != B.GetCount())
				{
					return false;
				}
				// A struct's fields, or a keyed array's or a string map's elements; untyped below.
				const SContext children = context.Unit == EMergeUnit::Whole && Info(context.Type) != nullptr
						&& Info(context.Type)->Kind == EKind::Struct
					? SContext { EMergeUnit::PerField, context.Type }
					: context;
				for (uint32 i = 0u; i < A.GetCount(); ++i)
				{
					const HDataNode other = B.FindChild(A.GetKey(i));
					if (!other.IsValid())
					{
						return false;
					}
					const SChild child = ResolveChild(children, A.GetKey(i));
					if (!SameValue(A.GetValue(i), other, child.Type, child.Flags, child.bKeyed, Level + 1u))
					{
						return false;
					}
				}
				return true;
			}
			case EDataNodeKind::Sequence:
			{
				if (A.GetCount() != B.GetCount())
				{
					return false;
				}
				const STypeInfo* info = Info(context.Type);
				const TypeId element = info != nullptr && info->Kind == EKind::Array ? info->Element : InvalidTypeId;
				for (uint32 i = 0u; i < A.GetCount(); ++i)
				{
					if (!SameValue(A.GetValue(i), B.GetValue(i), element, EFieldFlags::None, false, Level + 1u))
					{
						return false;
					}
				}
				return true;
			}
			case EDataNodeKind::Null: return true;
		}
		return false;
	}

	void DiffInto (CDataTreeEdit& Edit, uint32 Out, HDataNode Base, HDataNode Edited, const SContext& Context)
	{
		if (TooDeep(Edited))
		{
			return;
		}
		for (uint32 i = 0u; i < Edited.GetCount(); ++i)
		{
			const SChild child = ResolveChild(Context, Edited.GetKey(i));
			if ((child.bFormer && Edited.FindChild(child.Key).IsValid())
				|| HasAnyFlags(child.Flags, EFieldFlags::Deprecated))
			{
				continue;   // a Deprecated field is read, never written
			}
			const HDataNode edited = Edited.GetValue(i);
			const HDataNode base = FindCanonical(Base, Context, child.Key);
			const bool bBase = base.IsValid() && !base.IsNull();
			if (edited.IsNull())
			{
				// A tombstone where Baseline has something; an optional's or reference's empty value unless Baseline's
				// value is that already.
				if (IsNullValueField(child) ? !(base.IsValid() && base.IsNull()) : bBase)
				{
					(void)Edit.SetNull(Out, child.Key);
				}
				continue;
			}
			if (!bBase)
			{
				(void)Edit.SetSubtree(Out, child.Key, edited);
				continue;
			}
			const SContext childContext = ChildContext(child, edited);
			if (childContext.Unit != EMergeUnit::Whole && edited.IsMap() && base.IsMap())
			{
				const uint32 sub = Edit.SetMap(Out, child.Key, edited.GetCollectionStyle());
				CPathScope scope(*this, child.Key);
				DiffInto(Edit, sub, base, edited, childContext);
				if (Edit.GetCount(sub) == 0u)
				{
					(void)Edit.Remove(Out, child.Key);
				}
				continue;
			}
			if (!SameValue(base, edited, child.Type, child.Flags, child.bKeyed))
			{
				(void)Edit.SetSubtree(Out, child.Key, edited);
			}
		}
		for (uint32 i = 0u; i < Base.GetCount(); ++i)
		{
			const SChild child = ResolveChild(Context, Base.GetKey(i));
			if (Base.GetValue(i).IsNull() || HasAnyFlags(child.Flags, EFieldFlags::Deprecated))
			{
				continue;   // no tombstone for a Deprecated key either: it is read, never written
			}
			const HDataNode edited = FindCanonical(Edited, Context, child.Key);
			if (!edited.IsValid() || edited.IsNull())
			{
				(void)Edit.SetNull(Out, child.Key);
			}
		}
	}

	bool RenameFormer (CDataTreeEdit& Edit, uint32 Node, TypeId Type, bool bKeyed, uint32 Level = 0u)
	{
		const STypeInfo* info = Info(Type);
		if (info == nullptr || Level > MaxWalkDepth || !Edit.IsValid(Node))
		{
			return false;
		}
		bool bRenamed = false;
		switch (info->Kind)
		{
			case EKind::Struct:
			{
				if (Edit.GetKind(Node) != EDataNodeKind::Map)
				{
					return false;
				}
				for (uint32 i = 0u; i < Edit.GetCount(Node); ++i)
				{
					const FString key(Edit.GetKey(Node, i));
					if (key.View().StartsWith('$'))
					{
						continue;
					}
					bool bFormer = false;
					const SFieldInfo* field = FindField(Type, key.View(), &bFormer);
					if (field == nullptr)
					{
						continue;
					}
					if (bFormer && Edit.FindChild(Node, field->Name) == CDataTreeEdit::InvalidNode)
					{
						bRenamed = Edit.Rename(Node, key.View(), field->Name) || bRenamed;
					}
					if (!bFormer || Edit.GetKey(Node, i) == field->Name)
					{
						bRenamed = RenameFormer(
							Edit, Edit.GetValue(Node, i), field->Type, !field->KeyField.IsEmpty(), Level + 1u)
							|| bRenamed;
					}
				}
				return bRenamed;
			}
			case EKind::Array:
			{
				const bool bMap = Edit.GetKind(Node) == EDataNodeKind::Map;
				if (!(bMap && bKeyed) && Edit.GetKind(Node) != EDataNodeKind::Sequence)
				{
					return false;
				}
				for (uint32 i = 0u; i < Edit.GetCount(Node); ++i)
				{
					bRenamed = RenameFormer(Edit, Edit.GetValue(Node, i), info->Element, false, Level + 1u) || bRenamed;
				}
				return bRenamed;
			}
			case EKind::StringMap:
				if (Edit.GetKind(Node) != EDataNodeKind::Map)
				{
					return false;
				}
				for (uint32 i = 0u; i < Edit.GetCount(Node); ++i)
				{
					bRenamed = RenameFormer(Edit, Edit.GetValue(Node, i), info->Element, false, Level + 1u) || bRenamed;
				}
				return bRenamed;
			case EKind::Optional: return RenameFormer(Edit, Node, info->Element, bKeyed, Level + 1u);
			case EKind::Enum:
			case EKind::Flags:
				// A value written under an entry's former name gets the entry's name (a flags' sequence name by name).
				if (Edit.GetKind(Node) == EDataNodeKind::Sequence && info->Kind == EKind::Flags)
				{
					for (uint32 i = 0u; i < Edit.GetCount(Node); ++i)
					{
						bRenamed = RenameEnumValue(Edit, Edit.GetValue(Node, i), *info) || bRenamed;
					}
					return bRenamed;
				}
				return RenameEnumValue(Edit, Node, *info);
			default: return false;
		}
	}

private:
	[[nodiscard]] static bool RenameEnumValue (CDataTreeEdit& Edit, uint32 Node, const STypeInfo& Enum)
	{
		if (Edit.GetKind(Node) != EDataNodeKind::Scalar)
		{
			return false;
		}
		bool bFormer = false;
		const SEnumEntryInfo* entry = FindEnumEntry(Enum, Edit.GetText(Node), &bFormer);
		return entry != nullptr && bFormer && Edit.SetScalarText(Node, entry->Name, EScalarStyle::Plain);
	}
};


// The tree with every Raw node (an unresolved reference WriteTree kept apart) as null, and an error per one.
void CopyResolvingRaw (HDataNode Node, CDataTreeBuilder& Builder, std::vector<FString>& Unresolved)
{
	switch (Node.GetKind())
	{
		case EDataNodeKind::Null: Builder.Null(Node.GetLine(), Node.GetColumn()); return;
		case EDataNodeKind::Scalar:
			Builder.Scalar(Node.GetText(), Node.GetScalarStyle(), Node.GetLine(), Node.GetColumn());
			return;
		case EDataNodeKind::Raw:
			Unresolved.emplace_back(Node.GetText());
			Builder.Null(0u, 0u);
			return;
		case EDataNodeKind::Map:
			Builder.BeginMap(Node.GetLine(), Node.GetColumn(), Node.GetCollectionStyle());
			for (const SDataChild& child : Node.GetChildren())
			{
				Builder.Key(child.Key, child.KeyLine, child.KeyColumn);
				CopyResolvingRaw(child.Value, Builder, Unresolved);
			}
			Builder.End();
			return;
		case EDataNodeKind::Sequence:
			Builder.BeginSequence(Node.GetLine(), Node.GetColumn(), Node.GetCollectionStyle());
			for (const SDataChild& child : Node.GetChildren())
			{
				CopyResolvingRaw(child.Value, Builder, Unresolved);
			}
			Builder.End();
			return;
	}
}


// ---- Tree -> cooked ----


/**
 * The C++ defaults layer of a merge stack from a type's defaults tree (WriteCookedFromTree, M6 decision 15): the subset
 * CTreeWriter::WriteDefaultsLayer takes from a default instance for ReadEffective - every keyed array and string map with
 * entries (whole), reached through fields that merge per field, an engaged optional there (whole) - copied from the tree,
 * so the merge needs no instance. Empty (Out empty) for most types.
 */
class CDefaultsLayerWriter final : public CWalker
{
public:
	using CWalker::CWalker;

	bool Write (TypeId Type, HDataNode Defaults, CDataTree& Out)
	{
		Out = CDataTree();
		const STypeInfo* info = Info(Type);
		if (info == nullptr || info->Kind != EKind::Struct || !Defaults.IsMap()
			|| !HasMergeDefaults(Type, Defaults, 0u))
		{
			return true;
		}
		CDataTreeBuilder builder;
		builder.BeginMap(0u, 0u, ECollectionStyle::Block);
		WriteMergeDefaults(Type, Defaults, builder, 0u);
		builder.End();
		SDiagnostic error;
		if (!builder.Finish(Out, &error))
		{
			Error({}, std::move(error.Message));
			Out = CDataTree();
		}
		return !HasFailed();
	}

private:
	enum class EMergeDefault : uint8
	{
		None,
		Whole,
		Nested
	};

	[[nodiscard]] EMergeDefault Classify (const SFieldInfo& Field, HDataNode Node, uint32 Level) const
	{
		const STypeInfo* info = Info(Field.Type);
		if (info == nullptr || !Node.IsValid() || Node.IsNull() || Level > MaxWalkDepth)
		{
			return EMergeDefault::None;
		}
		const EMergeUnit unit = GetMergeUnit(Field.Type, Field.Flags, !Field.KeyField.IsEmpty(), Options);
		if (unit == EMergeUnit::Whole)
		{
			return EMergeDefault::None;
		}
		if (info->Kind == EKind::Optional)
		{
			return EMergeDefault::Whole;   // engaged: not null
		}
		if (unit == EMergeUnit::PerKey)
		{
			return Node.GetCount() != 0u ? EMergeDefault::Whole : EMergeDefault::None;
		}
		return info->Kind == EKind::Struct && HasMergeDefaults(Field.Type, Node, Level + 1u)
			? EMergeDefault::Nested
			: EMergeDefault::None;
	}

	[[nodiscard]] bool HasMergeDefaults (TypeId Type, HDataNode Map, uint32 Level) const
	{
		bool bAny = false;
		ForEachField(Type, [&] (const SFieldInfo& field)
		{
			bAny = bAny || (Map.IsMap() && Classify(field, Map.FindChild(field.Name), Level) != EMergeDefault::None);
		});
		return bAny;
	}

	void WriteMergeDefaults (TypeId Type, HDataNode Map, CDataTreeBuilder& B, uint32 Level)
	{
		ForEachField(Type, [&] (const SFieldInfo& field)
		{
			const HDataNode value = Map.FindChild(field.Name);
			const EMergeDefault what = Classify(field, value, Level);
			if (what == EMergeDefault::None)
			{
				return;
			}
			B.Key(field.Name, 0u, 0u);
			if (what == EMergeDefault::Whole)
			{
				std::vector<FString> unresolved;   // a defaults tree holds no Raw node
				CopyResolvingRaw(value, B, unresolved);
				return;
			}
			B.BeginMap(0u, 0u, ECollectionStyle::Block);
			WriteMergeDefaults(field.Type, value, B, Level + 1u);
			B.End();
		});
	}
};


/**
 * Tree -> cooked over trees alone (M6 decision 15): what a field leaves out comes from a C++ default in tree form - the
 * enclosing default's member, or a new element's type's CTypeRegistry::GetDefaultsTree - never from a default instance,
 * so a worker may run it for any type. A defaults tree holds every serialized field (Deprecated ones included) and no
 * reference (decision 7), so its value cooks as the typed writer cooks the default instance; the registry checks that per
 * type at finalize. The only temporaries are custom value types read through their ops (no TLSF: SColor, vectors, ...).
 */
class CCookWriter final : public CWalker
{
public:
	CCookWriter (
		const SWalkOptions& InOptions,
		SWalkReport* InReport,
		SCookSink& InSink,
		cooked::EVariant InVariant,
		std::vector<uint8>& InOut) noexcept
		: CWalker(InOptions, InReport)
		, Sink(InSink)
		, Variant(InVariant)
		, Out(InOut)
	{}

	// Defaults: the C++ default of Type in tree form (its defaults tree), invalid for a type that is no struct.
	bool CookRoot (TypeId Type, HDataNode Node, HDataNode Defaults)
	{
		const STypeInfo* info = Info(Type);
		if (info != nullptr && info->Kind == EKind::Struct && !Defaults.IsMap())
		{
			Error(
				Node,
				FString::Format(
					"the type '{}' has no C++ defaults tree (unfinalized, refused, or it cannot be constructed)",
					info->Name));
			return false;
		}
		CookValue(Type, Node, Defaults, assets::EDepFlags {}, {});
		return !HasFailed();
	}

private:
	// What a value the tree leaves out cooks as: Default, the C++ default in tree form (the enclosing default's member or a
	// new element's type's defaults tree), which is full and holds no reference, so it cooks with no deeper default; with
	// none, what a default-constructed value of the kind is. KeyField: the meta::Keyed key of the field the value is held
	// in, so a keyed array's default goes out sorted by key as cooked::WriteValue writes it.
	void CookDefault (
		TypeId Type,
		HDataNode Default,
		assets::EDepFlags Flags,
		HDataNode Where,
		FStringView KeyField = {})
	{
		const STypeInfo* info = Info(Type);
		if (info == nullptr)
		{
			Error(Where, FString("the field's type is not registered"));
			return;
		}
		if (Default.IsValid())
		{
			CookValue(Type, Default, {}, Flags, KeyField);
			return;
		}
		switch (info->Kind)
		{
			case EKind::Bool:
			case EKind::Int8:
			case EKind::Int16:
			case EKind::Int32:
			case EKind::Int64:
			case EKind::UInt8:
			case EKind::UInt16:
			case EKind::UInt32:
			case EKind::UInt64:
			case EKind::Float:
			case EKind::Double: cooked::WriteInteger(Out, 0u, info->Size); return;
			case EKind::Enum:
			case EKind::Flags: cooked::WriteInteger(Out, 0u, info->EnumUnderlyingSize); return;
			case EKind::String: cooked::WriteString(Out, {}); return;
			case EKind::Array:
			case EKind::StringMap: cooked::WriteCount(Out, 0u); return;
			case EKind::Optional: cooked::WritePresent(Out, false); return;
			case EKind::AssetRef:
			case EKind::SoftAssetRef: cooked::WriteImportIndex(Out, cooked::NullImportIndex); return;
			case EKind::RowRef:
			case EKind::SoftRowRef:
				cooked::WriteImportIndex(Out, cooked::NullImportIndex);
				cooked::WriteRowId(Out, 0u);
				return;
			case EKind::Struct:
			{
				const HDataNode tree = Registry.GetDefaultsTree(Type);
				if (!tree.IsMap())
				{
					Error(Where, FString::Format("the type '{}' has no C++ defaults tree", info->Name));
					return;
				}
				CookValue(Type, tree, {}, Flags, {});
				return;
			}
			case EKind::Custom: CookCustom(*info, {}, {}, Where); return;
			default:
				Error(Where, FString::Format("the kind {} is not cooked in M5", enum_::ToString(info->Kind)));
				return;
		}
	}

	// A custom value read onto a default-constructed one (the C++ default's text first, when there is one, as ReadTyped
	// reads onto the instance), then written by its own ops; Node invalid: the default alone.
	void CookCustom (const STypeInfo& Custom, HDataNode Node, HDataNode Default, HDataNode Where)
	{
		const SCustomOps* ops = GetCustomOps(Custom);
		const STypeDesc* desc = Custom.bBound ? Custom.Desc : nullptr;
		if (ops == nullptr || ops->ReadTree == nullptr || ops->WriteCooked == nullptr || desc == nullptr
			|| desc->Construct == nullptr || desc->Destruct == nullptr)
		{
			Error(Where, FString::Format("the custom type '{}' is not bound", Custom.Name));
			return;
		}
		const size_t size = Custom.Size == 0u ? 1u : Custom.Size;
		const std::align_val_t alignment { Custom.Alignment == 0u ? 1u : Custom.Alignment };
		void* value = ::operator new(size, alignment);
		std::memset(value, 0, size);
		desc->Construct(value);
		FString message;
		bool bRead = true;
		if (Default.IsValid() && !Default.IsNull())
		{
			bRead = ops->ReadTree(Default, value, &message);
		}
		if (bRead && Node.IsValid())
		{
			bRead = ops->ReadTree(Node, value, &message);
		}
		if (bRead)
		{
			ops->WriteCooked(value, Out);
		}
		else
		{
			Error(Where, message.IsEmpty() ? FString::Format("not a value of {}", Custom.Name) : std::move(message));
		}
		desc->Destruct(value);
		::operator delete(value, alignment);
	}

	// A keyed array's or string map's entries in their keys' byte order, without null ones (tombstones with nothing below
	// them, which ReadTyped skips too).
	[[nodiscard]] static std::vector<uint32> LiveEntries (HDataNode Map)
	{
		std::vector<uint32> entries = SortedChildren(Map);
		std::erase_if(entries, [&Map] (uint32 I) { return Map.GetValue(I).IsNull(); });
		return entries;
	}

	// The default of a new element (array, string map, optional): its type's defaults tree for a struct; invalid for the
	// other kinds (CookDefault writes their zero, a custom type its default-constructed value).
	[[nodiscard]] HDataNode ElementDefault (TypeId Element) const
	{
		const STypeInfo* info = Info(Element);
		return info != nullptr && info->Kind == EKind::Struct ? Registry.GetDefaultsTree(Element) : HDataNode();
	}

	void CookValue (TypeId Type, HDataNode Node, HDataNode Default, assets::EDepFlags Flags, FStringView KeyField)
	{
		const STypeInfo* info = Info(Type);
		if (info == nullptr)
		{
			Error(Node, FString("the field's type is not registered"));
			return;
		}
		if (TooDeep(Node))
		{
			return;
		}
		if (Node.IsValid() && Node.IsNull() && IsNullValueKind(info))
		{
			// The null rule: an optional's or a reference's empty value, as ReadTyped reads it.
			if (info->Kind == EKind::Optional)
			{
				cooked::WritePresent(Out, false);
				return;
			}
			cooked::WriteImportIndex(Out, cooked::NullImportIndex);
			if (IsRowReferenceKind(info->Kind))
			{
				cooked::WriteRowId(Out, 0u);
			}
			return;
		}
		if (!Node.IsValid() || Node.IsNull())
		{
			CookDefault(Type, Default, Flags, Node, KeyField);
			return;
		}
		switch (info->Kind)
		{
			case EKind::Bool:
			case EKind::Int8:
			case EKind::Int16:
			case EKind::Int32:
			case EKind::Int64:
			case EKind::UInt8:
			case EKind::UInt16:
			case EKind::UInt32:
			case EKind::UInt64:
			case EKind::Float:
			case EKind::Double:
			{
				uint64 bits = 0u;
				FString message;
				if (!ReadScalarAs(Node, info->Kind, bits, &message))
				{
					Error(Node, std::move(message));
					return;
				}
				if (info->Kind == EKind::Float)
				{
					cooked::WriteFloat(Out, std::bit_cast<float>(static_cast<uint32>(bits)));
				}
				else if (info->Kind == EKind::Double)
				{
					cooked::WriteDouble(Out, std::bit_cast<double>(bits));
				}
				else
				{
					cooked::WriteInteger(Out, bits, info->Kind == EKind::Bool ? 1u : info->Size);
				}
				return;
			}
			case EKind::String:
				if (!Node.IsScalar())
				{
					Error(Node, FString::Format("expected text, found {}", DescribeNode(Node)));
					return;
				}
				cooked::WriteString(Out, Node.GetText());
				return;
			case EKind::Enum:
			case EKind::Flags:
			{
				uint64 bits = 0u;
				if (ParseEnum(*info, Node, bits))
				{
					cooked::WriteInteger(Out, bits, info->EnumUnderlyingSize);
				}
				return;
			}
			case EKind::Struct:
				if (!Node.IsMap())
				{
					Error(Node, FString::Format("expected a map of fields, found {}", DescribeNode(Node)));
					return;
				}
				CookStruct(Type, Node, Default, Flags, {}, {});
				return;
			case EKind::Array: CookArray(*info, Node, Flags, KeyField); return;
			case EKind::StringMap:
			{
				if (!Node.IsMap())
				{
					Error(Node, FString::Format("expected a map, found {}", DescribeNode(Node)));
					return;
				}
				const HDataNode elementDefault = ElementDefault(info->Element);
				const std::vector<uint32> entries = LiveEntries(Node);
				cooked::WriteCount(Out, static_cast<uint32>(entries.size()));
				for (const uint32 i : entries)
				{
					CPathScope scope(*this, Node.GetKey(i));
					cooked::WriteString(Out, Node.GetKey(i));
					CookValue(info->Element, Node.GetValue(i), elementDefault, Flags, {});
				}
				return;
			}
			case EKind::Optional:
				cooked::WritePresent(Out, true);
				CookValue(info->Element, Node, ElementDefault(info->Element), Flags, KeyField);
				return;
			case EKind::AssetRef:
			case EKind::SoftAssetRef:
			case EKind::RowRef:
			case EKind::SoftRowRef:
			{
				assets::SAssetId64 id;
				assets::SRowKey row;
				if (!ParseReference(info->Kind, Node, id, row))
				{
					return;
				}
				const bool bRow = IsRowReferenceKind(info->Kind);
				const assets::SAssetId64 target = bRow ? row.Table : id;
				cooked::WriteImportIndex(
					Out,
					target.IsValid()
						? Sink.ImportIndex(target, cooked::GetReferenceDepFlags(info->Kind, Flags))
						: cooked::NullImportIndex);
				if (bRow)
				{
					cooked::WriteRowId(Out, row.RowId);
				}
				return;
			}
			case EKind::Custom: CookCustom(*info, Node, Default, Node); return;
			default:
				Error(Node, FString::Format("the kind {} is not cooked in M5", enum_::ToString(info->Kind)));
				return;
		}
	}

	void CookStruct (
		TypeId Type,
		HDataNode Node,
		HDataNode Default,
		assets::EDepFlags Flags,
		FStringView KeyField,
		FStringView KeyText)
	{
		const STypeInfo* info = Info(Type);
		if (info == nullptr)
		{
			return;
		}
		if (info->Base != InvalidTypeId)
		{
			CookStruct(info->Base, Node, Default, Flags, KeyField, KeyText);
		}
		for (const SFieldInfo& field : info->Fields)
		{
			if (HasAnyFlags(field.Flags, EFieldFlags::Transient)
				|| (Variant == cooked::EVariant::Cook && HasAnyFlags(field.Flags, EFieldFlags::EditorOnly)))
			{
				continue;
			}
			CPathScope scope(*this, field.Name);
			if (!KeyField.IsEmpty() && field.Name == KeyField)
			{
				cooked::WriteString(Out, KeyText);
				continue;
			}
			const HDataNode child = Node.IsMap() ? FindFieldNode(Node, field) : HDataNode {};
			const HDataNode fieldDefault = Default.IsMap() ? Default.FindChild(field.Name) : HDataNode {};
			CookValue(
				field.Type, child, fieldDefault, cooked::GetFieldDepFlags(Flags, field.Flags, !field.Bundle.IsEmpty()),
				field.KeyField);
		}
	}

	void CookArray (const STypeInfo& Array, HDataNode Node, assets::EDepFlags Flags, FStringView KeyField)
	{
		const HDataNode elementDefault = ElementDefault(Array.Element);
		const bool bKeyed = !KeyField.IsEmpty();
		if (bKeyed ? !Node.IsMap() : !Node.IsSequence())
		{
			Error(
				Node,
				FString::Format(
					"expected {}, found {}", bKeyed ? FStringView("a keyed map") : FStringView("a sequence"),
					DescribeNode(Node)));
			return;
		}
		const std::vector<uint32> entries = bKeyed ? LiveEntries(Node) : std::vector<uint32> {};
		const uint32 count = bKeyed ? static_cast<uint32>(entries.size()) : Node.GetCount();
		cooked::WriteCount(Out, count);
		const bool bBulk = Sink.BulkMinCount != 0u && count >= Sink.BulkMinCount;
		if (bBulk)
		{
			Sink.BeginBulk(count);
		}
		if (bKeyed)
		{
			for (const uint32 i : entries)
			{
				const FStringView key = Node.GetKey(i);
				CPathScope scope(*this, key);
				const HDataNode value = Node.GetValue(i);
				if (!value.IsMap())
				{
					Error(value, FString::Format("expected a map of fields, found {}", DescribeNode(value)));
					continue;
				}
				CookStruct(Array.Element, value, elementDefault, Flags, KeyField, key);
			}
		}
		else
		{
			for (uint32 i = 0u; i < count; ++i)
			{
				CPathScope scope(*this, i);
				CookValue(Array.Element, Node.GetValue(i), elementDefault, Flags, {});
			}
		}
		if (bBulk)
		{
			Sink.EndBulk();
		}
	}

	SCookSink& Sink;
	cooked::EVariant Variant;
	std::vector<uint8>& Out;
};


// ---- Cooked -> typed ----


class CCookedReader
{
public:
	CCookedReader (
		CTypeRegistry& InRegistry,
		std::span<const uint8> InBytes,
		std::span<const assets::SAssetId64> InImports,
		cooked::EVariant InVariant) noexcept
		: Registry(InRegistry)
		, Bytes(InBytes)
		, Imports(InImports)
		, Variant(InVariant)
	{}

	[[nodiscard]] uint32 GetOffset () const noexcept { return Offset; }

	bool Read (TypeId Type, void* Value, uint32 Level = 0u)
	{
		const STypeInfo* info = Registry.Get(Type);
		if (info == nullptr || Level > MaxWalkDepth)
		{
			return false;
		}
		const SContainerOps* containerOps = info->bBound && info->Desc != nullptr ? info->Desc->Container : nullptr;
		switch (info->Kind)
		{
			case EKind::Bool:
			{
				uint64 bits = 0u;
				if (!Take(1u, bits))
				{
					return false;
				}
				*static_cast<bool*>(Value) = bits != 0u;
				return true;
			}
			case EKind::Int8:
			case EKind::Int16:
			case EKind::Int32:
			case EKind::Int64:
			case EKind::UInt8:
			case EKind::UInt16:
			case EKind::UInt32:
			case EKind::UInt64:
			case EKind::Float:
			case EKind::Double:
			{
				uint64 bits = 0u;
				if (!Take(info->Size, bits))
				{
					return false;
				}
				std::memcpy(Value, &bits, info->Size);
				return true;
			}
			case EKind::Enum:
			case EKind::Flags:
			{
				uint64 bits = 0u;
				if (!Take(info->EnumUnderlyingSize, bits))
				{
					return false;
				}
				std::memcpy(Value, &bits, info->EnumUnderlyingSize);
				return true;
			}
			case EKind::String:
			{
				FStringView text;
				if (!TakeString(text))
				{
					return false;
				}
				AsString(Value) = FString(text);
				return true;
			}
			case EKind::Struct:
			{
				if (info->Base != InvalidTypeId && !Read(info->Base, Value, Level + 1u))
				{
					return false;
				}
				for (const SFieldInfo& field : info->Fields)
				{
					if (HasAnyFlags(field.Flags, EFieldFlags::Transient)
						|| (Variant == cooked::EVariant::Cook && HasAnyFlags(field.Flags, EFieldFlags::EditorOnly)))
					{
						continue;
					}
					if (!Read(field.Type, static_cast<uint8*>(Value) + field.Offset, Level + 1u))
					{
						return false;
					}
				}
				return true;
			}
			case EKind::Array:
			{
				uint64 count = 0u;
				if (containerOps == nullptr || containerOps->Clear == nullptr || containerOps->Add == nullptr
					|| !Take(4u, count) || count > Bytes.size() - Offset)   // a loose bound (an empty struct takes no bytes); Add checks every element
				{
					return false;
				}
				containerOps->Clear(Value);
				if (containerOps->Reserve != nullptr)
				{
					// A count is not trusted with count * sizeof(element) of memory before its elements are read.
					containerOps->Reserve(Value, static_cast<uint32>(std::min<uint64>(count, MaxCookedReserve)));
				}
				for (uint64 i = 0u; i < count; ++i)
				{
					if (!Read(info->Element, containerOps->Add(Value, {}), Level + 1u))
					{
						return false;
					}
				}
				return true;
			}
			case EKind::StringMap:
			{
				uint64 count = 0u;
				if (containerOps == nullptr || containerOps->Clear == nullptr || containerOps->Add == nullptr
					|| !Take(4u, count) || count > (Bytes.size() - Offset) / 4u)
				{
					return false;
				}
				containerOps->Clear(Value);
				for (uint64 i = 0u; i < count; ++i)
				{
					FStringView key;
					if (!TakeString(key))
					{
						return false;
					}
					const FString keyCopy(key);
					if (!Read(info->Element, containerOps->Add(Value, keyCopy.View()), Level + 1u))
					{
						return false;
					}
				}
				return true;
			}
			case EKind::Optional:
			{
				uint64 present = 0u;
				if (containerOps == nullptr || containerOps->Clear == nullptr || containerOps->Add == nullptr
					|| !Take(1u, present))
				{
					return false;
				}
				if (present == 0u)
				{
					containerOps->Clear(Value);
					return true;
				}
				return Read(info->Element, containerOps->Add(Value, {}), Level + 1u);
			}
			case EKind::AssetRef:
			case EKind::SoftAssetRef:
			{
				assets::SAssetId64 id;
				if (!TakeImport(id))
				{
					return false;
				}
				StoreId(Value, id);
				return true;
			}
			case EKind::RowRef:
			case EKind::SoftRowRef:
			{
				assets::SRowKey key;
				if (!TakeImport(key.Table) || !Take(8u, key.RowId))
				{
					return false;
				}
				StoreRowKey(Value, key);
				return true;
			}
			case EKind::Custom:
			{
				const SCustomOps* ops = info->bBound && info->Desc != nullptr ? info->Desc->Custom : nullptr;
				if (ops == nullptr || ops->ReadCooked == nullptr)
				{
					return false;
				}
				const uint32 read = ops->ReadCooked(Bytes.subspan(Offset), Value);
				if (read == 0u || read > Bytes.size() - Offset)
				{
					return false;
				}
				Offset += read;
				return true;
			}
			default: return false;
		}
	}

private:
	bool Take (uint32 Count, uint64& Out) noexcept
	{
		if (!cooked::ReadInteger(Bytes, Offset, Count, Out))
		{
			return false;
		}
		Offset += Count;
		return true;
	}

	bool TakeString (FStringView& Out) noexcept
	{
		uint64 length = 0u;
		if (!Take(4u, length) || length > Bytes.size() - Offset)
		{
			return false;
		}
		Out = FStringView(reinterpret_cast<const char*>(Bytes.data() + Offset), static_cast<uint32>(length));
		Offset += static_cast<uint32>(length);
		return true;
	}

	bool TakeImport (assets::SAssetId64& Out) noexcept
	{
		uint64 index = 0u;
		if (!Take(4u, index))
		{
			return false;
		}
		if (index == cooked::NullImportIndex)
		{
			Out = {};
			return true;
		}
		if (index >= Imports.size())
		{
			return false;
		}
		Out = Imports[static_cast<size_t>(index)];
		return true;
	}

	CTypeRegistry& Registry;
	std::span<const uint8> Bytes;
	std::span<const assets::SAssetId64> Imports;
	cooked::EVariant Variant;
	uint32 Offset = 0u;
};
}


bool IsReferenceKind (EKind Kind) noexcept
{
	return Kind == EKind::AssetRef || Kind == EKind::SoftAssetRef || Kind == EKind::RowRef || Kind == EKind::SoftRowRef;
}

// The null rule (TreeWalkers.h): a null is the value of a field of these kinds (empty, null), a tombstone elsewhere.
bool IsNullValueKind (const STypeInfo* Info) noexcept
{
	return Info != nullptr && (Info->Kind == EKind::Optional || IsReferenceKind(Info->Kind));
}

bool SWalkReport::HasErrors () const noexcept
{
	return std::any_of(
		Diagnostics.begin(), Diagnostics.end(), [] (const SDiagnostic& D) { return D.Severity == ESeverity::Error; });
}


namespace
{
// MergeLayers with a report (redirects, depth); false when the merge reported an error.
bool MergeStack (
	TypeId Type,
	std::span<const HDataNode> Layers,
	const SWalkOptions& Options,
	SWalkReport* Report,
	CDataTree& Out)
{
	CMerger merger(Options, Report);
	CDataTreeEdit edit;
	const uint32 root = edit.ResetToMap();
	const CMerger::SContext context = merger.RootContext(Type);
	for (const HDataNode layer : Layers)
	{
		if (layer.IsMap())
		{
			merger.MergeInto(edit, root, layer, context);
		}
	}
	Out = edit.Finish();
	return !merger.HasFailed();
}

/**
 * [DefaultsLayer (the C++ defaults layer; empty: none), Layers...] as one tree: Out holds the merge when more than one
 * layer holds anything, and *OutRoot is the tree to read or cook (the one such layer itself when only one does; invalid
 * when none does). False when the merge reported an error.
 */
bool MergeOverDefaults (
	TypeId Type,
	const CDataTree& DefaultsLayer,
	std::span<const HDataNode> Layers,
	const SWalkOptions& Options,
	SWalkReport* Report,
	CDataTree& Out,
	HDataNode& OutRoot)
{
	bool bOk = true;
	std::vector<HDataNode> stack;
	stack.reserve(Layers.size() + 1u);
	if (!DefaultsLayer.IsEmpty())
	{
		stack.push_back(DefaultsLayer.GetRoot());
	}
	for (const HDataNode layer : Layers)
	{
		if (layer.IsMap() && layer.GetCount() != 0u)
		{
			stack.push_back(layer);
		}
	}
	OutRoot = {};
	if (stack.size() == 1u)
	{
		// One layer merged into nothing is itself (tombstones and FormerNames read as the typed read reads them).
		OutRoot = stack.front();
	}
	else if (stack.size() > 1u)
	{
		bOk = MergeStack(Type, stack, Options, Report, Out) && bOk;
		OutRoot = Out.GetRoot();
	}
	return bOk;
}
}


bool ReadTyped (TypeId Type, HDataNode Node, void* Object, const SWalkOptions& Options, SWalkReport* Report)
{
	CTypedReader reader(Options, Report);
	if (Object == nullptr || !Node.IsValid())
	{
		return Object != nullptr;
	}
	(void)reader.ReadValue(Type, Node, Object, {});
	return !reader.HasFailed();
}

bool ReadEffective (
	TypeId Type,
	std::span<const HDataNode> Layers,
	void* Object,
	const SWalkOptions& Options,
	SWalkReport* Report)
{
	if (Object == nullptr)
	{
		return false;
	}
	// The C++ defaults layer from the caller's instance, which holds the defaults (references in it are their ids).
	SWalkOptions layerOptions = Options;
	layerOptions.References = nullptr;
	CTreeWriter layerWriter(layerOptions, Report, true);
	CDataTree defaultsLayer;
	const bool bLayer = layerWriter.WriteDefaultsLayer(Type, Object, defaultsLayer);
	CDataTree merged;
	HDataNode root;
	const bool bMerged = MergeOverDefaults(Type, defaultsLayer, Layers, Options, Report, merged, root);
	return ReadTyped(Type, root, Object, Options, Report) && bMerged && bLayer;
}

bool WriteTree (
	TypeId Type,
	const void* Object,
	const void* Baseline,
	CDataTree& Out,
	const SWalkOptions& Options,
	SWalkReport* Report)
{
	Out = CDataTree();
	if (Object == nullptr)
	{
		return false;
	}
	if (Baseline == nullptr)
	{
		CTreeWriter writer(Options, Report, false);
		return writer.Write(Type, Object, Out);
	}
	// One path for the overrides: both full, then MakeOverrides (the inverse of the merge rule). A reference no
	// IReferenceText knows is kept as a Raw marker meanwhile, so an unchanged one costs nothing and a changed one is the
	// error.
	CTreeWriter objectWriter(Options, Report, true);
	CTreeWriter baselineWriter(Options, Report, true);
	CDataTree object;
	CDataTree baseline;
	const bool bWritten = objectWriter.Write(Type, Object, object);
	const bool bBaseline = baselineWriter.Write(Type, Baseline, baseline);
	if (!bWritten || !bBaseline)
	{
		return false;
	}
	const CDataTree overrides = MakeOverrides(Type, baseline.GetRoot(), object.GetRoot(), Options);
	std::vector<FString> unresolved;
	CDataTreeBuilder builder;
	if (!overrides.IsEmpty())
	{
		CopyResolvingRaw(overrides.GetRoot(), builder, unresolved);
	}
	SDiagnostic error;
	if (!builder.Finish(Out, &error))
	{
		Out = CDataTree();
		return false;
	}
	for (const FString& marker : unresolved)
	{
		if (Report != nullptr)
		{
			SDiagnostic diagnostic;
			diagnostic.Severity = ESeverity::Error;
			diagnostic.Subject = FString(Options.Subject);
			diagnostic.Message = FString::Format(
				"a changed reference ({}) has no text form here (no IReferenceText knows it)",
				marker.View().RightChop(12u));
			Report->Diagnostics.push_back(std::move(diagnostic));
		}
	}
	return unresolved.empty();
}

bool WriteDefaultsTree (TypeId Type, CDataTree& Out, const SWalkOptions& Options, SWalkReport* Report)
{
	const void* instance = GetRegistry(Options).GetDefaultInstance(Type);
	if (instance == nullptr)
	{
		Out = CDataTree();
		return false;
	}
	return WriteTree(Type, instance, nullptr, Out, Options, Report);
}

EMergeUnit GetMergeUnit (TypeId ValueType, EFieldFlags FieldFlags, bool bKeyed, const SWalkOptions& Options) noexcept
{
	const CTypeRegistry& registry = GetRegistry(Options);
	const STypeInfo* info = registry.Get(ValueType);
	for (uint32 depth = 0u; info != nullptr && depth < MaxWalkDepth; ++depth)
	{
		switch (info->Kind)
		{
			case EKind::Struct:
				// A nested struct replaces whole unless the field says Instanceable or the struct is an ECS component ([G4]).
				return HasAnyFlags(FieldFlags, EFieldFlags::Instanceable) || info->Role == ETypeRole::Component
					? EMergeUnit::PerField
					: EMergeUnit::Whole;
			case EKind::Array: return bKeyed ? EMergeUnit::PerKey : EMergeUnit::Whole;
			case EKind::StringMap: return EMergeUnit::PerKey;
			case EKind::Optional: info = registry.Get(info->Element); continue;
			// GameplayTagContainer: the gameplay milestone adds EMergeUnit::Set here (a layer's names add, `~Name` removes,
			// emitted sorted). M5 refuses the kind at registration, so no value of it reaches this switch.
			default: return EMergeUnit::Whole;
		}
	}
	return EMergeUnit::Whole;
}

bool IsDollarIdKey (FStringView Key) noexcept
{
	if (Key.Len() != 17u || Key[0] != '$')
	{
		return false;
	}
	for (uint32 i = 1u; i < Key.Len(); ++i)
	{
		const char ch = Key[i];
		if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f')))
		{
			return false;
		}
	}
	return true;
}

bool IsDollarIdMap (HDataNode Node) noexcept
{
	if (!Node.IsMap() || Node.GetCount() == 0u)
	{
		return false;
	}
	for (uint32 i = 0u; i < Node.GetCount(); ++i)
	{
		if (!IsDollarIdKey(Node.GetKey(i)))
		{
			return false;
		}
	}
	return true;
}

const SFieldInfo* FindSerializedField (
	const CTypeRegistry& Registry,
	TypeId Type,
	FStringView Key,
	bool* bFormer) noexcept
{
	for (uint32 pass = 0u; pass < 2u; ++pass)
	{
		TypeId current = Type;
		for (uint32 depth = 0u; depth < MaxWalkDepth && current != InvalidTypeId; ++depth)
		{
			const STypeInfo* info = Registry.Get(current);
			if (info == nullptr || info->Kind != EKind::Struct)
			{
				break;
			}
			for (const SFieldInfo& field : info->Fields)
			{
				if (HasAnyFlags(field.Flags, EFieldFlags::Transient))
				{
					continue;
				}
				if (pass == 0u
					? field.Name == Key
					: std::any_of(
						field.FormerNames.begin(), field.FormerNames.end(), [Key] (FStringView F) { return F == Key; }))
				{
					if (bFormer != nullptr)
					{
						*bFormer = pass == 1u;
					}
					return &field;
				}
			}
			current = info->Base;
		}
	}
	return nullptr;
}

const SEnumEntryInfo* FindEnumEntry (const STypeInfo& Enum, FStringView Text, bool* bFormer) noexcept
{
	for (const SEnumEntryInfo& entry : Enum.EnumEntries)
	{
		if (entry.Name == Text)
		{
			if (bFormer != nullptr)
			{
				*bFormer = false;
			}
			return &entry;
		}
	}
	for (const SEnumEntryInfo& entry : Enum.EnumEntries)
	{
		if (std::any_of(
			entry.FormerNames.begin(), entry.FormerNames.end(), [Text] (FStringView F) { return F == Text; }))
		{
			if (bFormer != nullptr)
			{
				*bFormer = true;
			}
			return &entry;
		}
	}
	return nullptr;
}

CDataTree MergeLayers (TypeId Type, std::span<const HDataNode> Layers, const SWalkOptions& Options)
{
	CDataTree merged;
	(void)MergeStack(Type, Layers, Options, nullptr, merged);
	return merged;
}

CDataTree MakeOverrides (TypeId Type, HDataNode Baseline, HDataNode Edited, const SWalkOptions& Options)
{
	CMerger merger(Options, nullptr);
	CDataTreeEdit edit;
	const uint32 root = edit.ResetToMap();
	if (Edited.IsMap() || Baseline.IsMap())
	{
		merger.DiffInto(edit, root, Baseline, Edited, merger.RootContext(Type));
	}
	return edit.Finish();
}

bool ApplyFormerNames (TypeId Type, CDataTreeEdit& Tree, uint32 Node, const SWalkOptions& Options)
{
	CMerger merger(Options, nullptr);
	return merger.RenameFormer(Tree, Node, Type, false);
}

bool WriteCookedFromTree (
	TypeId Type,
	std::span<const HDataNode> Layers,
	SCookSink& Sink,
	std::vector<uint8>& Out,
	cooked::EVariant Variant,
	const SWalkOptions& Options,
	SWalkReport* Report)
{
	const CTypeRegistry& registry = GetRegistry(Options);
	const STypeInfo* info = registry.Get(Type);
	const HDataNode defaults =
		info != nullptr && info->Kind == EKind::Struct ? registry.GetDefaultsTree(Type) : HDataNode();
	return detail::WriteCookedFromDefaults(Type, defaults, Layers, Sink, Out, Variant, Options, Report);
}

bool detail::WriteCookedFromDefaults (
	TypeId Type,
	HDataNode Defaults,
	std::span<const HDataNode> Layers,
	SCookSink& Sink,
	std::vector<uint8>& Out,
	cooked::EVariant Variant,
	const SWalkOptions& Options,
	SWalkReport* Report)
{
	CDefaultsLayerWriter layerWriter(Options, Report);
	CDataTree defaultsLayer;
	const bool bLayer = layerWriter.Write(Type, Defaults, defaultsLayer);
	CDataTree merged;
	HDataNode root;
	const bool bMerged = MergeOverDefaults(Type, defaultsLayer, Layers, Options, Report, merged, root);
	CCookWriter writer(Options, Report, Sink, Variant, Out);
	return writer.CookRoot(Type, root, Defaults) && bMerged && bLayer;
}

bool WriteDefaultValueTree (
	TypeId Type,
	const void* Object,
	CDataTree& Out,
	const SWalkOptions& Options,
	SWalkReport* Report)
{
	Out = CDataTree();
	if (Object == nullptr)
	{
		return false;
	}
	CTreeWriter writer(Options, Report, false, true);
	return writer.Write(Type, Object, Out);
}

uint32 ReadCooked (
	TypeId Type,
	std::span<const uint8> Bytes,
	void* Object,
	std::span<const assets::SAssetId64> Imports,
	cooked::EVariant Variant,
	const SWalkOptions& Options)
{
	if (Object == nullptr)
	{
		return 0u;
	}
	CCookedReader reader(GetRegistry(Options), Bytes, Imports, Variant);
	return reader.Read(Type, Object) ? reader.GetOffset() : 0u;
}
}
