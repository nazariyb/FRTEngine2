#include "Reflect/Upgrade.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"


namespace frt::reflect
{
namespace
{
class CUpgrader
{
public:
	CUpgrader (
		CTypeRegistry& InRegistry,
		CDataTreeEdit& InTree,
		const SUpgradeOptions& InOptions,
		SUpgradeResult& InResult)
		: Registry(InRegistry)
		, Tree(InTree)
		, Options(InOptions)
		, Result(InResult)
	{}

	void Run (TypeId Type)
	{
		const uint32 root = Tree.GetRoot();
		const STypeInfo* info = Registry.Get(Type);
		if (info == nullptr || Tree.GetKind(root) != EDataNodeKind::Map)
		{
			return;
		}
		if (Type == core_types::Get().DataTable && Type != InvalidTypeId)
		{
			RunTable(root);
			return;
		}
		ResolveTypeName(root, "$type", Type);
		uint32 version = 1u;
		if (!ReadVersion(root, "$version", version))
		{
			return;
		}
		Result.FromVersion = version;
		Result.ToVersion = version;
		if (!CheckVersion(*info, version, "$version"))
		{
			return;
		}
		if (!UpgradeObject(*info, root, root, version, {}))
		{
			return;
		}
		Result.ToVersion = info->Version;
		WriteVersion(root, "$version", version, info->Version);
		RenameFormer(Type, root);
	}

private:
	void RunTable (uint32 Root)
	{
		const uint32 rowTypeNode = Tree.FindChild(Root, "$rowType");
		if (Tree.GetKind(rowTypeNode) != EDataNodeKind::Scalar)
		{
			return;
		}
		const STypeLookup lookup = Registry.Find(Tree.GetText(rowTypeNode));
		const STypeInfo* rowInfo = Registry.Get(lookup.Type);
		if (rowInfo == nullptr || rowInfo->Kind != EKind::Struct || rowInfo->Role != ETypeRole::TableRow)
		{
			return;   // TYPE001 is the gatherer's
		}
		ResolveTypeName(Root, "$rowType", lookup.Type);
		uint32 version = 1u;
		if (!ReadVersion(Root, "$rowVersion", version))
		{
			return;
		}
		Result.FromVersion = version;
		Result.ToVersion = version;
		if (!CheckVersion(*rowInfo, version, "$rowVersion"))
		{
			return;
		}
		// Version by version over the whole document, so every step of every object sees the document at one version (a
		// row step reading `Defaults` reads it in the layout that step was written for). Each version's rows are the ones
		// there when it starts, by node id: a step that adds a row (in the next version's layout) or removes or renames
		// one shifts nothing, and a row gone by its turn is skipped.
		for (uint32 step = version; step < rowInfo->Version; ++step)
		{
			if (FindStep(*rowInfo, step) == nullptr)
			{
				continue;   // a version bump with no change of its own
			}
			if (const uint32 defaults = Tree.FindChild(Root, "Defaults"); Tree.GetKind(defaults) == EDataNodeKind::Map)
			{
				if (!UpgradeStep(*rowInfo, Root, defaults, step, "Defaults"))
				{
					return;
				}
			}
			std::vector<std::pair<uint32, FString>> rowsAtStart;
			if (const uint32 rows = Tree.FindChild(Root, "Rows"); Tree.GetKind(rows) == EDataNodeKind::Map)
			{
				rowsAtStart.reserve(Tree.GetCount(rows));
				for (uint32 i = 0u; i < Tree.GetCount(rows); ++i)
				{
					rowsAtStart.emplace_back(Tree.GetValue(rows, i), FString::Format("Rows.{}", Tree.GetKey(rows, i)));
				}
			}
			for (const auto& [row, path] : rowsAtStart)
			{
				if (Tree.GetKind(row) != EDataNodeKind::Map)
				{
					continue;   // not a row, or gone (a removed node answers as an invalid one)
				}
				if (!UpgradeStep(*rowInfo, Root, row, step, path.View()))
				{
					return;
				}
			}
		}
		Result.ToVersion = rowInfo->Version;
		WriteVersion(Root, "$rowVersion", version, rowInfo->Version);
		if (const uint32 defaults = Tree.FindChild(Root, "Defaults"); Tree.GetKind(defaults) == EDataNodeKind::Map)
		{
			RenameFormer(lookup.Type, defaults);
		}
		if (const uint32 rows = Tree.FindChild(Root, "Rows"); Tree.GetKind(rows) == EDataNodeKind::Map)
		{
			for (uint32 i = 0u; i < Tree.GetCount(rows); ++i)
			{
				RenameFormer(lookup.Type, Tree.GetValue(rows, i));
			}
		}
	}

	void Report (ESeverity Severity, uint32 Code, uint32 Node, FStringView FieldPath, FString Message)
	{
		SDiagnostic diagnostic;
		diagnostic.Severity = Severity;
		diagnostic.Code = Code;
		diagnostic.Subject = FString(Options.Subject);
		diagnostic.Line = Tree.GetLine(Node);
		diagnostic.Column = Tree.GetColumn(Node);
		diagnostic.FieldPath = FString(FieldPath);
		diagnostic.Message = std::move(Message);
		Result.Diagnostics.push_back(std::move(diagnostic));
	}

	// `$type` / `$rowType` naming one of Type's FormerTypeNames becomes its current name.
	void ResolveTypeName (uint32 Root, FStringView Key, TypeId Type)
	{
		const uint32 node = Tree.FindChild(Root, Key);
		if (Tree.GetKind(node) != EDataNodeKind::Scalar)
		{
			return;
		}
		const STypeLookup lookup = Registry.Find(Tree.GetText(node));
		const STypeInfo* info = Registry.Get(Type);
		if (lookup.Type == Type && lookup.bThroughRedirect && info != nullptr)
		{
			(void)Tree.SetScalarText(node, info->Name, EScalarStyle::Plain);
			Result.bThroughRedirect = true;
		}
	}

	// `$version` (absent: 1) as a positive integer; false (reported) for anything else.
	bool ReadVersion (uint32 Root, FStringView Key, uint32& Out)
	{
		const uint32 node = Tree.FindChild(Root, Key);
		if (node == CDataTreeEdit::InvalidNode || Tree.IsNull(node))
		{
			Out = 1u;
			return true;
		}
		const std::optional<int64> value = Tree.AsInt64(node);
		if (!value || *value < 1 || *value > 0x7FFFFFFF)
		{
			Report(
				ESeverity::Error, 0u, node, Key,
				FString::Format("{} is '{}', not a positive integer", Key, Tree.GetText(node)));
			Result.bOk = false;
			return false;
		}
		Out = static_cast<uint32>(*value);
		return true;
	}

	// A version above the type's: written by a newer build; nothing runs (decision 27).
	bool CheckVersion (const STypeInfo& Info, uint32 Version, FStringView Key)
	{
		if (Version <= Info.Version)
		{
			return true;
		}
		Result.bNewerVersion = true;
		Report(
			ESeverity::Warning, assets::Type005, Tree.FindChild(Tree.GetRoot(), Key), Key,
			FString::Format(
				"written by a newer build: {} {} is above {}'s version {} (read by the fields that match, without "
				"upgraders; no writer rewrites it)",
				Key, Version, Info.Name, Info.Version));
		return false;
	}

	bool UpgradeObject (const STypeInfo& Info, uint32 Root, uint32 Object, uint32 FromVersion, FStringView FieldPrefix)
	{
		for (uint32 version = FromVersion; version < Info.Version; ++version)
		{
			if (!UpgradeStep(Info, Root, Object, version, FieldPrefix))
			{
				return false;
			}
		}
		return true;
	}

	// Info's upgrader from Version; null when that version bump changes nothing of its own.
	[[nodiscard]] static const SUpgradeStep* FindStep (const STypeInfo& Info, uint32 Version) noexcept
	{
		const STypeDesc* desc = Info.bBound ? Info.Desc : nullptr;
		if (desc == nullptr)
		{
			return nullptr;
		}
		for (const SUpgradeStep& candidate : desc->Upgrades)
		{
			if (candidate.FromVersion == Version && candidate.Upgrade != nullptr)
			{
				return &candidate;
			}
		}
		return nullptr;
	}

	// Info's upgrader from Version (if it has one) on Object.
	bool UpgradeStep (const STypeInfo& Info, uint32 Root, uint32 Object, uint32 Version, FStringView FieldPrefix)
	{
		const SUpgradeStep* step = FindStep(Info, Version);
		if (step == nullptr)
		{
			return true;
		}
		detail::SUpgradeRun run;
		run.Tree = &Tree;
		run.Document = Root;
		run.FromVersion = Version;
		run.TypeVersion = Info.Version;
		run.FieldPrefix = FieldPrefix;
		run.Subject = Options.Subject;
		run.Diagnostics = &Result.Diagnostics;
		SUpgradeContext context { &run };
		Result.bUpgraded = true;
		if (!step->Upgrade(context, SDataNodeRef { &Tree, Object }))
		{
			// An upgrader that failed without an error of its own (a warning does not say it failed) gets one said for it.
			if (!run.bReportedError)
			{
				Report(
					ESeverity::Error, 0u, Object, FieldPrefix,
					FString::Format("the upgrader of {} from version {} failed", Info.Name, Version));
			}
			Result.bOk = false;
			return false;
		}
		return true;
	}

	void WriteVersion (uint32 Root, FStringView Key, uint32 From, uint32 To)
	{
		if (From == To)
		{
			return;
		}
		FString text;
		AppendCanonicalNumber(text, To);
		(void)Tree.SetScalar(Root, Key, text.View());
	}

	void RenameFormer (TypeId Type, uint32 Node)
	{
		SWalkOptions options;
		options.Registry = &Registry;
		if (ApplyFormerNames(Type, Tree, Node, options))
		{
			Result.bThroughRedirect = true;
		}
	}

	CTypeRegistry& Registry;
	CDataTreeEdit& Tree;
	const SUpgradeOptions& Options;
	SUpgradeResult& Result;
};
}


namespace
{
// A read-only look for what RunUpgraders would do (NeedsUpgraders).
class CUpgradeCheck
{
public:
	explicit CUpgradeCheck (const CTypeRegistry& InRegistry) noexcept
		: Registry(InRegistry)
	{}

	bool Document (TypeId Type, HDataNode Root) const
	{
		const STypeInfo* info = Registry.Get(Type);
		if (info == nullptr || !Root.IsMap())
		{
			return false;
		}
		if (Type == core_types::Get().DataTable && Type != InvalidTypeId)
		{
			const HDataNode rowTypeNode = Root.FindChild("$rowType");
			if (!rowTypeNode.IsScalar())
			{
				return false;
			}
			const STypeLookup lookup = Registry.Find(rowTypeNode.GetText());
			const STypeInfo* rowInfo = Registry.Get(lookup.Type);
			if (rowInfo == nullptr || rowInfo->Kind != EKind::Struct || rowInfo->Role != ETypeRole::TableRow)
			{
				return false;
			}
			if (lookup.bThroughRedirect || VersionDiffers(Root.FindChild("$rowVersion"), rowInfo->Version))
			{
				return true;
			}
			if (HasFormerKeys(lookup.Type, Root.FindChild("Defaults"), false, 0u))
			{
				return true;
			}
			const HDataNode rows = Root.FindChild("Rows");
			for (uint32 i = 0u; rows.IsMap() && i < rows.GetCount(); ++i)
			{
				if (HasFormerKeys(lookup.Type, rows.GetValue(i), false, 0u))
				{
					return true;
				}
			}
			return false;
		}
		if (const HDataNode typeNode = Root.FindChild("$type"); typeNode.IsScalar())
		{
			const STypeLookup lookup = Registry.Find(typeNode.GetText());
			if (lookup.Type == Type && lookup.bThroughRedirect)
			{
				return true;
			}
		}
		return VersionDiffers(Root.FindChild("$version"), info->Version) || HasFormerKeys(Type, Root, false, 0u);
	}

private:
	// Absent or null is version 1; anything but a positive integer RunUpgraders reports.
	[[nodiscard]] static bool VersionDiffers (HDataNode Node, uint32 TypeVersion)
	{
		if (!Node.IsValid() || Node.IsNull())
		{
			return TypeVersion != 1u;
		}
		const std::optional<int64> value = Node.AsInt64();
		return !value || *value != static_cast<int64>(TypeVersion);
	}

	// ApplyFormerNames' walk, finding instead of renaming.
	bool HasFormerKeys (TypeId Type, HDataNode Node, bool bKeyed, uint32 Level) const
	{
		const STypeInfo* info = Registry.Get(Type);
		if (info == nullptr || Level > MaxWalkDepth || !Node.IsValid())
		{
			return false;
		}
		switch (info->Kind)
		{
			case EKind::Struct:
				for (uint32 i = 0u; Node.IsMap() && i < Node.GetCount(); ++i)
				{
					const FStringView key = Node.GetKey(i);
					if (key.StartsWith('$'))
					{
						continue;
					}
					bool bFormer = false;
					const SFieldInfo* field = FindSerializedField(Registry, Type, key, &bFormer);
					if (field == nullptr)
					{
						continue;
					}
					if (bFormer)
					{
						if (!Node.FindChild(field->Name).IsValid())
						{
							return true;
						}
						continue;   // the current name stands beside it: an unknown key
					}
					if (HasFormerKeys(field->Type, Node.GetValue(i), !field->KeyField.IsEmpty(), Level + 1u))
					{
						return true;
					}
				}
				return false;
			case EKind::Array:
				if (!(Node.IsMap() && bKeyed) && !Node.IsSequence())
				{
					return false;
				}
				for (uint32 i = 0u; i < Node.GetCount(); ++i)
				{
					if (HasFormerKeys(info->Element, Node.GetValue(i), false, Level + 1u))
					{
						return true;
					}
				}
				return false;
			case EKind::StringMap:
				for (uint32 i = 0u; Node.IsMap() && i < Node.GetCount(); ++i)
				{
					if (HasFormerKeys(info->Element, Node.GetValue(i), false, Level + 1u))
					{
						return true;
					}
				}
				return false;
			case EKind::Optional: return HasFormerKeys(info->Element, Node, bKeyed, Level + 1u);
			default: return false;
		}
	}

	const CTypeRegistry& Registry;
};
}


bool NeedsUpgraders (TypeId Type, HDataNode Root, const SUpgradeOptions& Options)
{
	const CTypeRegistry& registry = Options.Registry != nullptr ? *Options.Registry : CTypeRegistry::Get();
	return CUpgradeCheck(registry).Document(Type, Root);
}

SUpgradeResult RunUpgraders (TypeId Type, CDataTreeEdit& Tree, const SUpgradeOptions& Options)
{
	SUpgradeResult result;
	CTypeRegistry& registry = Options.Registry != nullptr ? *Options.Registry : CTypeRegistry::Get();
	CUpgrader upgrader(registry, Tree, Options, result);
	upgrader.Run(Type);
	return result;
}
}
