// Metas through the canonical emitter after M5's change to it (decision 14: the emitter never re-texts a scalar). What must
// hold: every committed meta of the engine and both templates re-emits byte for byte, so the first M5 start rewrites none
// and raises no META005; and a meta whose Settings hold every importer setting in an order no descriptor declares, with
// numbers spelled as a person might (`Gamma: 2.20`, `Scale: 1.0e0`, `+3`, `007`), is canonical as it stands: the meta
// emitter keeps Settings in the order read and with their source text, whatever reflection later declares.
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaTypes.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Containers/String.h"
#include "EnginePaths.h"
#include "Platform/Platform.h"

using namespace frt;
using namespace frt::assets;


namespace
{
// The file's raw bytes, as ParseMeta takes them.
FString ReadRawBytes (const std::filesystem::path& Path)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	EXPECT_TRUE(bytes.has_value()) << FString::FromPath(Path).CStr();
	return bytes
		? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
		: FString();
}

void ExpectReemitsByteForByte (FStringView Bytes, FStringView What)
{
	SMetaParseResult result;
	ParseMeta(Bytes, result);
	ASSERT_EQ(result.State, EMetaParseState::Ok) << FString(What).CStr();
	EXPECT_TRUE(result.bCanonical) << FString(What).CStr() << "\n" << FString(Bytes).CStr();
	FString out;
	SDiagnostic error;
	ASSERT_TRUE(EmitMeta(result.Meta, out, &error)) << FString(What).CStr() << ": " << error.Message.CStr();
	EXPECT_EQ(out.View(), Bytes) << FString(What).CStr();
	for (const SDiagnostic& diagnostic : result.Diagnostics)
	{
		EXPECT_NE(diagnostic.Code, Meta005) << FString(What).CStr();
	}
}

// Non-canonical spellings of a value of Kind, as a person might write them.
std::vector<FString> MakeSpellings (const SSettingsField& Field)
{
	switch (Field.Kind)
	{
		case ETagType::Double:
			return { FString("2.20"), FString("1.0e0"), FString("+0.50"), FString("1."), FString("1e999") };
		case ETagType::Int64: return { FString("+3"), FString("007"), FString("-0") };
		case ETagType::Bool: return { FString("true"), FString("false") };
		case ETagType::Enum:
			return { Field.EnumValues.empty() ? FString(Field.Default) : FString(Field.EnumValues.back()) };
		default: return { FString("Some Text"), FString("1.50") };
	}
}
}


TEST(MetaReemitTest, EveryCommittedMetaOfTheEngineAndBothTemplatesReemitsByteForByte)
{
	const std::filesystem::path engine = paths::GetEngineDir();
	const std::filesystem::path roots[] = {
		engine / "Core" / "Content",
		engine / "Templates" / "Blank" / "Content",
		engine / "Templates" / "Demo" / "Content",
	};
	uint32 total = 0u;
	for (const std::filesystem::path& root : roots)
	{
		uint32 inRoot = 0u;
		std::error_code ec;
		for (std::filesystem::recursive_directory_iterator it(root, ec), end; it != end; it.increment(ec))
		{
			if (it->is_regular_file() && it->path().extension() == ".meta")
			{
				ExpectReemitsByteForByte(ReadRawBytes(it->path()).View(), FString::FromPath(it->path()).View());
				++inRoot;
			}
		}
		EXPECT_FALSE(ec) << FString::FromPath(root).CStr();
		EXPECT_GT(inRoot, 0u) << FString::FromPath(root).CStr();
		total += inRoot;
	}
	// The engine and the templates had 132 metas when this was written: a walk that finds few found the wrong place.
	EXPECT_GE(total, 100u);
}

TEST(MetaReemitTest, SettingsInAnUndeclaredOrderWithNonCanonicalNumbersAreCanonicalAsWritten)
{
	// Every settings field of every importer's settings type; the CSV table's four strings with spellings of their own
	// (the meta emitter never consults a settings type: decision 14).
	struct SNamedField
	{
		FString Name;
		std::vector<FString> Spellings;
	};
	std::vector<std::pair<FString, std::vector<SNamedField>>> tables;
	for (const SImporterDesc& importer : GetImporters())
	{
		if (importer.GetSettings() == nullptr || importer.Name == "DataTable.Csv")
		{
			continue;
		}
		std::vector<SNamedField> fields;
		for (const SSettingsField& field : importer.GetSettings()->Fields)
		{
			fields.push_back({ FString(field.Name), MakeSpellings(field) });
		}
		tables.emplace_back(FString(importer.Name), std::move(fields));
	}
	tables.emplace_back(
		FString("DataTable.Csv"),
		std::vector<SNamedField> {
			// Each in its canonical quoting: `;` and `.` need none, `,` (an indicator) and a tab do.
			{ FString("Delimiter"), { FString(";"), FString("\",\""), FString("\"\\t\"") } },
			{ FString("DecimalSeparator"), { FString("\",\""), FString(".") } },
			{ FString("KeyColumn"), { FString("Id"), FString("\"007\"") } },
			{ FString("RowType"), { FString("Game.AmmoRow") } },
		});
	ASSERT_GE(tables.size(), 3u);   // Texture, Model.Gltf, the CSV table

	uint32 metas = 0u;
	for (const auto& [importer, fields] : tables)
	{
		ASSERT_FALSE(fields.empty()) << importer.CStr();
		size_t spellings = 0u;
		for (const SNamedField& field : fields)
		{
			spellings = std::max(spellings, field.Spellings.size());
		}
		for (size_t variant = 0u; variant < spellings; ++variant)
		{
			// The fields in reverse of their declared order, each with one of its spellings.
			FString bytes = FString::Format(
				"FormatVersion: 1\nGuid: 5d1e7a3b9c0f42d68e1a2b3c4d5e6f70\nImporter: {}\nSettings:\n", importer.View());
			for (auto field = fields.rbegin(); field != fields.rend(); ++field)
			{
				bytes.AppendFormat(
					"  {}: {}\n", field->Name.View(), field->Spellings[variant % field->Spellings.size()].View());
			}
			ExpectReemitsByteForByte(bytes.View(), importer.View());
			++metas;
		}
	}
	EXPECT_GE(metas, 6u);
}
