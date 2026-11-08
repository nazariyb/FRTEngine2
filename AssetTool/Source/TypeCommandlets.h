#pragma once

/**
 * The rules of the reflected types' verbs (TypeCommandlets.cpp) that Core-Test checks without running AssetTool
 * (Core-Test/AssetTool/TypeCommandletsTest.cpp): what the verbs say when a project's game module gave them no types, which
 * of a module's types the type registry refused (a lock written without them would drop their entries), and the TYPE002
 * problems a module's code has by itself, which no lock can fix. Header-only: Core-Test compiles no verb.
 */
#include <algorithm>
#include <vector>

#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Engine/GameModule.h"
#include "Reflect/SchemaLock.h"
#include "Reflect/TypeRegistry.h"

#include "Commandlet.h"


namespace frt::assettool::type_verbs
{
/**
 * Why a project run has no game types, for the lines that say what was not checked. The project names no module (its
 * GameModule was never loaded, so it has no name: CEngine::GetGameModuleError's text), the module is not built, or it did
 * not load (its load error).
 */
[[nodiscard]] inline FString DescribeMissingGameModule (const CCommandletContext& Context)
{
	if (Context.GameModule == nullptr || Context.GameModule->GetName().IsEmpty())
	{
		return "the project names no game module ([Game] Module)";
	}
	const FString& name = Context.GameModule->GetName();
	if (Context.GameModule->IsMissing() || Context.GameModule->GetLoadError().IsEmpty())
	{
		return FString::Format("the game module {} is not built (FRT.bat build builds it)", name);
	}
	return FString::Format("the game module {} did not load: {}", name, Context.GameModule->GetLoadError());
}

/**
 * The named types of Module (what a schema lock holds: structs, enums, flag enums, custom value types) that the type
 * registry refused, at registration or at FinalizeRegistrations (an unknown reference target, a `base` field, a broken
 * computed tag), and every type refused with one because it uses it. BuildSchemaLock leaves each out, so a lock written now
 * would drop its entry. Sorted by name. Main thread.
 */
[[nodiscard]] inline std::vector<FString> FindRefusedLockTypes (const reflect::CTypeRegistry& Registry, FStringView Module)
{
	std::vector<FString> names;
	for (uint32 i = 0u, count = Registry.GetCount(); i < count; ++i)
	{
		const reflect::STypeInfo* info = Registry.Get(static_cast<reflect::TypeId>(i));
		if (info == nullptr || !info->bRefused || info->Module != Module || info->Name.IsEmpty() || info->Name.StartsWith('$'))
		{
			continue;
		}
		const reflect::EKind kind = info->Kind;
		if (kind == reflect::EKind::Struct || kind == reflect::EKind::Enum || kind == reflect::EKind::Flags || kind == reflect::EKind::Custom)
		{
			names.emplace_back(info->Name);
		}
	}
	std::sort(names.begin(), names.end());
	return names;
}

/**
 * The TYPE002 problems of a module's live lock by itself (CheckSchemaLock of the lock against itself, where only the
 * checks of the live code can report): a former type name that a live type has as its name, one that two types share, and
 * the same of field names. No lock written can make them hold, so `schema-lock --update` writes nothing while there is one.
 */
[[nodiscard]] inline std::vector<SDiagnostic> CheckLiveLock (const reflect::SSchemaLock& Live, FStringView Subject)
{
	std::vector<SDiagnostic> problems;
	reflect::CheckSchemaLock(Live, Live, Subject, problems);
	return problems;
}
}
