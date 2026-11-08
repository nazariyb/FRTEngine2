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
	CUpgrader (CTypeRegistry& InRegistry, CDataTreeEdit& InTree, const SUpgradeOptions& InOptions, SUpgradeResult& InResult)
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
		if (const uint32 defaults = Tree.FindChild(Root, "Defaults"); Tree.GetKind(defaults) == EDataNodeKind::Map)
		{
			if (!UpgradeObject(*rowInfo, Root, defaults, version, "Defaults"))
			{
				return;
			}
		}
		if (const uint32 rows = Tree.FindChild(Root, "Rows"); Tree.GetKind(rows) == EDataNodeKind::Map)
		{
			for (uint32 i = 0u; i < Tree.GetCount(rows); ++i)
			{
				const uint32 row = Tree.GetValue(rows, i);
				if (Tree.GetKind(row) != EDataNodeKind::Map)
				{
					continue;
				}
				const FString path = FString::Format("Rows.{}", Tree.GetKey(rows, i));
				if (!UpgradeObject(*rowInfo, Root, row, version, path.View()))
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
			Report(ESeverity::Error, 0u, node, Key, FString::Format("{} is '{}', not a positive integer", Key, Tree.GetText(node)));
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
		Report(ESeverity::Warning, assets::Type005, Tree.FindChild(Tree.GetRoot(), Key), Key,
			FString::Format("written by a newer build: {} {} is above {}'s version {} (read by the fields that match, without "
				"upgraders; no writer rewrites it)", Key, Version, Info.Name, Info.Version));
		return false;
	}

	bool UpgradeObject (const STypeInfo& Info, uint32 Root, uint32 Object, uint32 FromVersion, FStringView FieldPrefix)
	{
		if (FromVersion >= Info.Version)
		{
			return true;
		}
		const STypeDesc* desc = Info.bBound ? Info.Desc : nullptr;
		for (uint32 version = FromVersion; version < Info.Version; ++version)
		{
			const SUpgradeStep* step = nullptr;
			if (desc != nullptr)
			{
				for (const SUpgradeStep& candidate : desc->Upgrades)
				{
					if (candidate.FromVersion == version && candidate.Upgrade != nullptr)
					{
						step = &candidate;
						break;
					}
				}
			}
			if (step == nullptr)
			{
				continue;   // a version bump with no change of its own for this step
			}
			detail::SUpgradeRun run;
			run.Tree = &Tree;
			run.Document = Root;
			run.FromVersion = version;
			run.TypeVersion = Info.Version;
			run.FieldPrefix = FieldPrefix;
			run.Subject = Options.Subject;
			run.Diagnostics = &Result.Diagnostics;
			SUpgradeContext context { &run };
			Result.bUpgraded = true;
			if (!step->Upgrade(context, SDataNodeRef { &Tree, Object }))
			{
				if (!run.bReported)
				{
					Report(ESeverity::Error, 0u, Object, FieldPrefix, FString::Format("the upgrader of {} from version {} failed",
						Info.Name, version));
				}
				Result.bOk = false;
				return false;
			}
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

SUpgradeResult RunUpgraders (TypeId Type, CDataTreeEdit& Tree, const SUpgradeOptions& Options)
{
	SUpgradeResult result;
	CTypeRegistry& registry = Options.Registry != nullptr ? *Options.Registry : CTypeRegistry::Get();
	CUpgrader upgrader(registry, Tree, Options, result);
	upgrader.Run(Type);
	return result;
}
}
