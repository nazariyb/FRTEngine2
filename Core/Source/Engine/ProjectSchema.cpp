#include "Engine/ProjectSchema.h"

#include <optional>
#include <vector>

#include "Engine/GameModule.h"
#include "Log/Log.h"
#include "Platform/FileSystem.h"
#include "Reflect/JsonSchemaWriter.h"
#include "Reflect/TypeRegistry.h"


namespace frt
{
namespace
{
constexpr FStringLiteral CoreModule = "Core";

[[nodiscard]] FStringView GetLoadedModuleName (const CGameModule* Module) noexcept
{
	return Module != nullptr && Module->IsLoaded() ? Module->GetName().View() : FStringView();
}
}


std::filesystem::path GetProjectSchemaPath (const std::filesystem::path& ProjectRoot)
{
	return ProjectRoot / "Local" / "Schemas" / "frt.schema.json";
}

bool MakeProjectSchema (FStringView Module, FString& Out, FString* OutError)
{
	std::vector<FStringView> modules { CoreModule };
	if (!Module.IsEmpty())
	{
		modules.push_back(Module);
	}
	reflect::SJsonSchemaOptions options;
	options.Modules = modules;
	SDiagnostic error;
	if (!reflect::WriteJsonSchema(reflect::CTypeRegistry::Get(), options, Out, &error))
	{
		if (OutError != nullptr)
		{
			*OutError = error.Message;
		}
		return false;
	}
	return true;
}

EProjectSchemaWrite WriteProjectSchema (const std::filesystem::path& ProjectRoot, FStringView Module, FString* OutError)
{
	FString schema;
	if (!MakeProjectSchema(Module, schema, OutError))
	{
		return EProjectSchemaWrite::Failed;
	}
	const std::filesystem::path file = GetProjectSchemaPath(ProjectRoot);
	if (std::optional<FString> current = platform::ReadFileText(file, ETextFileEncoding::Raw); current.has_value())
	{
		if (current->Contains('\r'))
		{
			*current = current->Replace("\r", "");
		}
		if (*current == schema)
		{
			return EProjectSchemaWrite::Unchanged;
		}
	}
	FString error;
	if (!platform::WriteFileAtomic(file, schema, true, &error))
	{
		if (OutError != nullptr)
		{
			*OutError = FString::Format("cannot write {}: {}", FString::FromPath(file), error);
		}
		return EProjectSchemaWrite::Failed;
	}
	return EProjectSchemaWrite::Written;
}

CProjectSchemaHook::CProjectSchemaHook (SProjectSchemaHookDesc InDesc)
	: Desc(std::move(InDesc))
	, bEnabled(IsEnabledFor(Desc.Role, Desc.bScripted) && !Desc.ProjectRoot.empty())
{
	if (bEnabled)
	{
		bListening = platform::AddModuleReleaseListener(*this);
		frt_assert(bListening);
	}
}

CProjectSchemaHook::~CProjectSchemaHook ()
{
	if (bListening)
	{
		platform::RemoveModuleReleaseListener(*this);
	}
}

EProjectSchemaWrite CProjectSchemaHook::Refresh ()
{
	const FStringView module = GetLoadedModuleName(Desc.Module);
	if (!bEnabled || module.IsEmpty())
	{
		return EProjectSchemaWrite::Unchanged;
	}
	FString error;
	const EProjectSchemaWrite result = WriteProjectSchema(Desc.ProjectRoot, module, &error);
	if (result == EProjectSchemaWrite::Written)
	{
		++Writes;
		log::Info(
			log::Assets, "the project's JSON Schema was written for {}'s types: {}", module,
			FString::FromPath(GetProjectSchemaPath(Desc.ProjectRoot)));
	}
	else if (result == EProjectSchemaWrite::Failed && error != LastError)
	{
		// Said once per distinct cause: a build without editor data refuses every time.
		log::Warning(log::Assets, "the project's JSON Schema was not written: {}", error);
	}
	LastError = result == EProjectSchemaWrite::Failed ? error : FString();
	return result;
}

void CProjectSchemaHook::OnModuleLoaded (const platform::SModuleLoadInfo& Info)
{
	// A load that changed no type's schema record changes no byte of the schema; a failed load (no image) has no types.
	if (!Info.ChangedTypes.empty() && Info.Image.Begin != nullptr)
	{
		(void)Refresh();
	}
}
}
