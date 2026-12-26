// DrawReflectedObject (design §12.3; M6 decision 45, piece J6; UI/ReflectedObjectWidgets.h), drawn without a device in an
// ImGui context of the test's own: a value with a field of every kind the inspector has a widget for (bool, integers,
// floats with a slider and a unit, an enum, flags, strings, a colour, a vector, a nested struct under a category, an
// Instanceable struct, a plain list, a keyed list, a map, optionals, references) draws every row, open, through the
// document accessor (editable) and through a typed instance (read-only), frame after frame, with ImGui's own checks of
// its stacks at every frame's end, and drawing alone asks for no edit. Headless builds have no ImGui: the test is not
// compiled there. Types are registered per test (CScopedTestTypes); one document under a non-ASCII scratch tree.
//
// One value alone (DrawReflectedValue), for a table's cell: every field draws without asking for an edit; what is typed is one
// edit, at Enter and also when something else takes the keyboard before; a list or a map stands as one line. A reference's cell
// (UI/Assets/ReferenceCell.h) is told what its field takes and whether it must name something, and takes what its text names, also when the field is left, clears it by "None", and says what is
// wrong with any other text, which stays in the field of its object.
#include <gtest/gtest.h>

#if !defined(FRT_HEADLESS)

#include <optional>

#include "imgui.h"

#include "TestCommon.h"
#include "Assets/Meta/AssetWriterTestUtils.h"
#include "Reflect/ScopedTestTypes.h"
#include "UI/ImGuiTestUtils.h"

#include "Assets/AssetRef.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSet.h"
#include "Containers/Array.h"
#include "Containers/StringMap.h"
#include "Graphics/SColor.h"
#include "Math/Math.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/ReflectedAccess.h"
#include "Memory/MemoryPool.h"
#include "Reflect/TypeRegistry.h"
#include "UI/Assets/ReferenceCell.h"
#include "UI/ReflectedObjectWidgets.h"

using namespace frt;
using namespace frt::assets;


namespace widgettest
{
enum class EShape : uint8
{
	Box,
	Ball
};

enum class ETraits : uint16
{
	None = 0,
	Hot = 1u << 0u,
	Cold = 1u << 1u
};
FRT_DECLARE_FLAG_ENUM(ETraits)


struct SInner
{
	int32 Level = 1;
};


struct SMode
{
	FString Name;
	float Rate = 1.0f;
};


struct SLootRow
{
	int32 Gold = 1;
};


struct SEverything
{
	bool bOn = true;
	int8 Small = -2;
	uint64 Big = 9u;
	int32 Count = 3;
	double Precise = 0.25;
	float Speed = 1.5f;
	EShape Shape = EShape::Box;
	ETraits Traits = ETraits::Hot;
	FString Name;
	FString Story;
	SColor Tint;
	Vector3f Offset;
	SInner Inner;
	SInner Shared;
	TArray<int32> Ammo;
	TArray<SMode> Modes;
	TStringMap<int32> Tags;
	std::optional<int32> Charge;
	std::optional<SInner> Extra;
	assets::TSoftAssetRef<SEverything> Next;
	assets::TSoftRowRef<SLootRow> Loot;
	assets::TSoftAssetRef<SEverything> Twin;
	TArray<assets::TSoftAssetRef<SEverything>> Kin;
};
}


FRT_DECLARE_ENUM_REFLECTION(
	widgettest::EShape,
	FRT_ENUM_ENTRY(widgettest::EShape, Box),
	FRT_ENUM_ENTRY(widgettest::EShape, Ball));
FRT_DECLARE_TYPE(widgettest::EShape, "WidgetTest.Shape");
FRT_DECLARE_ENUM_REFLECTION(
	widgettest::ETraits,
	FRT_ENUM_ENTRY(widgettest::ETraits, Hot),
	FRT_ENUM_ENTRY(widgettest::ETraits, Cold));
FRT_DECLARE_TYPE(widgettest::ETraits, "WidgetTest.Traits");
FRT_DECLARE_TYPE(widgettest::SInner, "WidgetTest.Inner");
FRT_DECLARE_TYPE(widgettest::SMode, "WidgetTest.Mode");
FRT_DECLARE_TYPE(widgettest::SLootRow, "WidgetTest.LootRow");
FRT_DECLARE_TYPE(widgettest::SEverything, "WidgetTest.Everything");

FRT_REFLECT_STRUCT(widgettest::SInner)
	FRT_FIELD(Level)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(widgettest::SMode)
	FRT_FIELD(Name)
	FRT_FIELD(Rate)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(widgettest::SLootRow, meta::TableRow)
	FRT_FIELD(Gold)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(widgettest::SEverything, meta::DataAsset)
	FRT_FIELD(bOn)
	FRT_FIELD(Small)
	FRT_FIELD(Big)
	FRT_FIELD(Count, meta::Range(0.0, 10.0), meta::Ui(reflect::EUiHint::Slider, 0.0, 10.0))
	FRT_FIELD(Precise)
	FRT_FIELD(Speed, meta::Unit("m/s"), meta::Category("Motion"), meta::Tooltip("How fast"))
	FRT_FIELD(Shape)
	FRT_FIELD(Traits)
	FRT_FIELD(Name, meta::DisplayName("Display name"))
	FRT_FIELD(Story, meta::Ui(reflect::EUiHint::Multiline))
	FRT_FIELD(Tint)
	FRT_FIELD(Offset, meta::Category("Motion"))
	FRT_FIELD(Inner, meta::Category("Nested"))
	FRT_FIELD(Shared, meta::Instanceable)
	FRT_FIELD(Ammo)
	FRT_FIELD(Modes, meta::Keyed("Name"))
	FRT_FIELD(Tags)
	FRT_FIELD(Charge)
	FRT_FIELD(Extra)
	FRT_FIELD(Next)
	FRT_FIELD(Loot)
	FRT_FIELD(Twin, meta::Required, meta::AllowedTypes("WidgetTest.Everything"))
	FRT_FIELD(Kin, meta::Required, meta::AllowedTypes("WidgetTest.Everything"))
FRT_REFLECT_END()


namespace
{
constexpr FStringLiteral EverythingGuid = "5e1a7a3b9c0f42d68e1a2b3c4d5e6f73";
constexpr FStringLiteral EverythingPath = "/Project/Віджети/Усе.frt";


class CHost final : public IDataDocumentHost
{
public:
	explicit CHost (test::meta::CWriterTree& InTree)
		: Tree(InTree)
	{}

	virtual const CMountTable* GetMounts () override { return &Tree.Mounts; }
	virtual SDocumentWriteAccess GetWriteAccess (FStringView) override { return { Tree.Writer.get(), {} }; }

	test::meta::CWriterTree& Tree;
};


// Rejects every reference text: the widget shows the error inline.
class CNoReferences final : public ui::IReferenceTextResolver
{
public:
	virtual bool Resolve (FStringView, reflect::TypeId, bool, SArchiveRef&, FString& OutError) const override
	{
		OutError = "no registry in this test";
		return false;
	}

	[[nodiscard]] virtual bool DrawCell (const ui::ReferenceCell_D& Cell, SArchiveRef& Out) const override
	{
		return ui::DrawReferenceCell(*this, {}, Cell, Out);
	}
};
}


TEST(ReflectedObjectWidgetsTest, EveryKindDrawsOpenThroughADocumentAndATypedInstanceAndDrawingAsksForNoEdit)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types {
		test::TypeDescOf<widgettest::SEverything>(), test::TypeDescOf<widgettest::SLootRow>()
	};
	ASSERT_TRUE(types.IsRegistered());
	test::meta::CWriterTree tree("Віджети інспектора");
	tree.Write(
		EverythingPath,
		"$type: WidgetTest.Everything\n$note: every kind\nbOn: false\nCount: 7\nSpeed: 2.5\nShape: Ball\nTraits: [Hot, Cold]\nName: Ящик\n"
		"Tint: [1, 0.5, 0.25, 1]\nOffset: [1, 2, 3]\nInner: { Level: 4 }\nAmmo: [1, 2, 3]\nModes:\n  Burst: { Rate: 9 }\nTags: { heavy: 1 }\n"
		"Charge: 5\nExtra: { Level: 2 }\nLoot: { $asset: 6a1e7a3b9c0f42d68e1a2b3c4d5e6f71, row: Axe, path: /Project/Loot.frt }\n");
	tree.Write(
		FString::Format("{}.meta", EverythingPath),
		test::meta::MakeMetaText(SGuid::Parse(EverythingGuid).value_or(SGuid {})));
	CHost host(tree);
	CDocumentSet documents(&host);
	const SAssetId id { SGuid::Parse(EverythingGuid).value_or(SGuid {}), 0u };
	SDiagnostic problem;
	CDataDocument* document = documents.Open(id, EverythingPath, &problem);
	ASSERT_NE(document, nullptr) << problem.Message.CStr();
	CDocumentAccess access(documents, id, document->GetObjectType());
	ASSERT_FALSE(access.IsReadOnly());

	widgettest::SEverything instance;
	instance.Ammo = { 4, 5 };
	instance.Charge = 1;
	const reflect::TypeId everything = test::CScopedTestTypes::Find<widgettest::SEverything>();
	reflect::CTypedInstanceAccess typed(everything, &instance);
	ASSERT_TRUE(typed.IsReadOnly());

	test::ImGuiFrames_T frames;
	CNoReferences references;
	const SDiagnostic problems[] = {
		SDiagnostic {
			ESeverity::Error, 0u, FString(EverythingPath), {}, 0u, 0u, FString("Count"), FString("a problem of Count")
		},
		SDiagnostic {
			ESeverity::Warning, 0u, FString(EverythingPath), {}, 0u, 0u, {}, FString("a problem of the asset")
		},
	};
	for (uint32 frame = 0u; frame < 3u; ++frame)
	{
		ImGui::NewFrame();
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(1200.0f, 880.0f));
		ImGui::Begin("Інспектор");
		ui::SReflectedObjectOptions options;
		options.References = &references;
		options.Problems = problems;
		options.bDefaultOpen = true;
		ui::DrawReflectedObject(access, options);
		ui::SReflectedObjectOptions readOnly;
		readOnly.bDefaultOpen = true;
		ImGui::PushID("typed");
		ui::DrawReflectedObject(typed, readOnly);
		ImGui::PopID();
		ImGui::End();
		ImGui::Render();
		ASSERT_NE(ImGui::GetDrawData(), nullptr);
		EXPECT_GT(ImGui::GetDrawData()->TotalVtxCount, 0);
	}
	EXPECT_FALSE(documents.HasPending()) << "drawing asks for no edit";
	EXPECT_FALSE(document->IsDirty());
}


#if FRT_WITH_DEV_TOOLS
namespace
{
// Knows one asset by its name.
class OneReference_T final : public ui::IReferenceTextResolver
{
public:
	virtual bool Resolve (
		FStringView Text,
		reflect::TypeId Target,
		bool bRow,
		SArchiveRef& Out,
		FString& OutError) const override
	{
		LastTarget = Target;
		if (bRow || Text != FStringView("/Project/Інше.frt"))
		{
			OutError = FString::Format("no such asset: {}", Text);
			return false;
		}
		Out.Id.Guid = SGuid::Parse(EverythingGuid).value_or(SGuid {});
		Out.Path = "/Project/Старе.frt";
		return true;
	}

	[[nodiscard]] virtual FString Describe (const SArchiveRef& Ref) const override
	{
		return Ref.Id.Guid == SGuid::Parse(EverythingGuid) ? FString("/Project/Інше.frt") : FString();
	}

	[[nodiscard]] virtual bool DrawCell (const ui::ReferenceCell_D& Cell, SArchiveRef& Out) const override
	{
		LastCell = Cell;
		return ui::DrawReferenceCell(*this, Host, Cell, Out);
	}

	ui::ReferenceCellHost_H Host;
	mutable ui::ReferenceCell_D LastCell;
	mutable reflect::TypeId LastTarget = reflect::InvalidTypeId;
};


struct PrimaryPool_T
{
	PrimaryPool_T ()
		: Pool(64ull * 1024ull * 1024ull)
	{
		Pool.MakeThisPrimaryInstance();
	}

	memory::CMemoryPool Pool;
};


// An open document, and a window in which one value of it is drawn.
struct ValueWorld_T
{
	explicit ValueWorld_T (FStringView Name, FStringView Text)
		: Types({ test::TypeDescOf<widgettest::SEverything>(), test::TypeDescOf<widgettest::SLootRow>() })
		, Tree(Name)
		, Host(Tree)
		, Documents(&Host)
	{
		const SAssetId id { SGuid::Parse(EverythingGuid).value_or(SGuid {}), 0u };
		Tree.Write(EverythingPath, FString::Format("$type: WidgetTest.Everything\n{}", Text));
		Tree.Write(FString::Format("{}.meta", EverythingPath), test::meta::MakeMetaText(id.Guid));
		SDiagnostic problem;
		CDataDocument* const document = Documents.Open(id, EverythingPath, &problem);
		EXPECT_NE(document, nullptr) << problem.Message.CStr();
		if (document != nullptr)
		{
			Access.emplace(Documents, id, document->GetObjectType());
		}
	}

	// A frame with the value at Path; its text as it is drawn.
	FString Draw (FStringView Path, bool bFocus = false)
	{
		FString text;
		Frames.Run([&]
		{
			ImGui::SetNextWindowSize(ImVec2(600.0f, 200.0f));
			ImGui::Begin("Клітинка");
			ImGui::LogToBuffer();
			ui::SReflectedObjectOptions options;
			options.References = &References;
			ImGui::PushID("cell");
			bEditing = ui::DrawReflectedValue(*Access, { Path, bFocus }, options);
			ImGui::PopID();
			text = FString(FStringView(GImGui->LogBuffer.c_str()).TrimStartAndEnd());
			ImGui::LogFinish();
			ImGui::End();
		});
		return text;
	}

	// The value at Path as the document has it, once it took what waits for it.
	FString Read (FStringView Path)
	{
		(void)Documents.ApplyPending();
		return ui::FormatReflectedValue(Access->Read(Path));
	}

	// Goes to the field of the value at Path and types Text into it, in place of what stands there.
	void Type (FStringView Path, const char* Text)
	{
		(void)Draw(Path, true);
		(void)Draw(Path);
		if (ImGuiInputTextState* const field = ImGui::GetInputTextState(ImGui::GetActiveID()))
		{
			field->SelectAll();
		}
		ImGui::GetIO().AddInputCharactersUTF8(Text);
		(void)Draw(Path);
	}

	void Press (FStringView Path, ImGuiKey Key)
	{
		ImGui::GetIO().AddKeyEvent(Key, true);
		(void)Draw(Path);
		ImGui::GetIO().AddKeyEvent(Key, false);
		(void)Draw(Path);
	}

	PrimaryPool_T Memory;
	test::CScopedTestTypes Types;
	test::meta::CWriterTree Tree;
	CHost Host;
	CDocumentSet Documents;
	std::optional<CDocumentAccess> Access;
	test::ImGuiFrames_T Frames;
	OneReference_T References;
	bool bEditing = false;
};
}


TEST(ReflectedObjectWidgetsTest, EveryValueIsDrawnAloneAndAListOrAMapAsOneLine)
{
	ValueWorld_T world(
		"Клітинки",
		"Inner: { Level: 4 }\nAmmo: [1, 2, 3]\nModes:\n  Burst: { Rate: 9 }\n  Single: { Rate: 1 }\nTags: { heavy: 1 }\n");
	ASSERT_TRUE(world.Access.has_value());
	std::vector<FString> paths;
	(void)world.Access->ForEachField(
		"", [&paths] (const reflect::SReflectedField& Field) { paths.push_back(Field.Path); });
	ASSERT_GT(paths.size(), 20u);
	for (const FString& path : paths)
	{
		SCOPED_TRACE(path.CStr());
		(void)world.Draw(path);
		EXPECT_FALSE(world.Draw(path).IsEmpty());
		EXPECT_FALSE(world.bEditing);
	}
	EXPECT_EQ(world.Draw("Ammo"), "3: 1, 2, 3");
	EXPECT_EQ(world.Draw("Modes"), "2: Burst, Single");
	EXPECT_EQ(world.Draw("Tags"), "1: heavy");
	EXPECT_EQ(world.Draw("Inner"), "{ Level: 4 }");
	EXPECT_TRUE(world.Draw("Next").View().StartsWith("None (WidgetTest.Everything)"));
	EXPECT_TRUE(world.Draw("Loot").View().StartsWith("None (WidgetTest.LootRow row)"));
	EXPECT_EQ(world.Draw("Nothing"), "?");
	EXPECT_FALSE(world.Documents.HasPending()) << "drawing asks for no edit";
}

TEST(ReflectedObjectWidgetsTest, WhatIsTypedIntoAValueIsOneEditAtEnterAndWhenTheKeyboardIsTakenAway)
{
	ValueWorld_T world("Набір", "Big: 7\nCharge: 5\n");
	ASSERT_TRUE(world.Access.has_value());
	world.Type("Big", "18");
	EXPECT_TRUE(world.bEditing);
	EXPECT_FALSE(world.Documents.HasPending()) << "it is typed, not given";
	world.Press("Big", ImGuiKey_Enter);
	EXPECT_FALSE(world.bEditing);
	EXPECT_EQ(world.Read("Big"), "18");

	// Past the tick of an optional.
	world.Type("Charge", "26");
	EXPECT_FALSE(world.Documents.HasPending());
	ImGui::ClearActiveID();   // as before a save, or by a click into another panel
	(void)world.Draw("Charge");
	EXPECT_EQ(world.Read("Charge"), "26");

	world.Type("Big", "34");
	world.Press("Big", ImGuiKey_Escape);
	EXPECT_FALSE(world.Documents.HasPending()) << "Esc gives it up";
	EXPECT_EQ(world.Read("Big"), "18");
}

TEST(ReflectedObjectWidgetsTest, AReferencesCellTakesWhatItsTextNamesAndSaysWhatIsWrongWithAnyOther)
{
	ValueWorld_T world("Посилання", "Next: ~\n");
	ASSERT_TRUE(world.Access.has_value());
	world.Type("Next", "/Project/Нема.frt");
	world.Press("Next", ImGuiKey_Enter);
	EXPECT_FALSE(world.Documents.HasPending());
	EXPECT_EQ(world.References.LastTarget, test::CScopedTestTypes::Find<widgettest::SEverything>());
	EXPECT_TRUE(world.Draw("Next").View().Contains("no such asset: /Project/Нема.frt"));

	world.Type("Next", " /Project/Інше.frt ");
	world.Press("Next", ImGuiKey_Enter);
	const FString value = world.Read("Next");
	EXPECT_TRUE(value.View().Contains(EverythingGuid)) << value.CStr();
	const FString drawn = world.Draw("Next");
	EXPECT_TRUE(drawn.View().StartsWith("/Project/Інше.frt (WidgetTest.Everything)")) << "the path of today";
	EXPECT_FALSE(drawn.View().Contains("no such asset")) << drawn.CStr();

	world.Type("Next", "None");
	world.Press("Next", ImGuiKey_Enter);
	EXPECT_EQ(world.Read("Next"), "~");
}

TEST(ReflectedObjectWidgetsTest, AReferencesCellIsToldWhatItsFieldTakes)
{
	ValueWorld_T world("Що бере поле", "Kin: [~]\n");
	ASSERT_TRUE(world.Access.has_value());
	const auto draw = [&world] (FStringView Path) -> const ui::ReferenceCell_D&
	{
		world.References.LastCell = {};
		(void)world.Draw(Path);
		EXPECT_EQ(world.References.LastCell.Target, test::CScopedTestTypes::Find<widgettest::SEverything>()) << Path;
		return world.References.LastCell;
	};
	const size_t named = FRT_WITH_EDITOR_DATA ? 1u : 0u;
	EXPECT_TRUE(draw("Next").AllowedTypes.empty());
	EXPECT_FALSE(draw("Next").bRequired);
	EXPECT_EQ(draw("Twin").AllowedTypes.size(), named);
	EXPECT_TRUE(draw("Twin").bRequired);
	const ui::ReferenceCell_D& entry = draw("Kin.0");
	ASSERT_EQ(entry.AllowedTypes.size(), named) << "an entry of a list has its field's";
	EXPECT_TRUE(named == 0u || entry.AllowedTypes[0] == FStringLiteral("WidgetTest.Everything"));
	EXPECT_FALSE(entry.bRequired) << "the list has to have one, whatever it names";
}

TEST(ReflectedObjectWidgetsTest, WhatIsTypedIntoAReferenceIsNotLostWhenTheKeyboardIsTakenAway)
{
	ValueWorld_T world("Набране посилання", "Next: ~\n");
	ASSERT_TRUE(world.Access.has_value());
	world.Type("Next", "/Project/Інше.frt");
	ImGui::ClearActiveID();   // as before a save, or by a click into another panel
	(void)world.Draw("Next");
	const FString value = world.Read("Next");
	EXPECT_TRUE(value.View().Contains(EverythingGuid)) << value.CStr();
	(void)world.Draw("Next");
	(void)world.Draw("Next");
	EXPECT_FALSE(world.Documents.HasPending()) << "it is taken once";

	// What names nothing stays to be put right, with what is wrong.
	world.Type("Next", "/Project/Нема.frt");
	ImGui::ClearActiveID();
	(void)world.Draw("Next");
	EXPECT_FALSE(world.Documents.HasPending());
	FString drawn = world.Draw("Next");
	EXPECT_TRUE(drawn.View().Contains("no such asset: /Project/Нема.frt")) << drawn.CStr();
	EXPECT_TRUE(drawn.View().Contains("{ /Project/Нема.frt }")) << "in the field: " << drawn.CStr();

	// Esc brings it back, and asks for nothing.
	world.Type("Next", "/Project/Інше.frt");
	world.Press("Next", ImGuiKey_Escape);
	EXPECT_FALSE(world.Documents.HasPending());
	drawn = world.Draw("Next");
	EXPECT_TRUE(drawn.View().Contains("{ /Project/Нема.frt }")) << drawn.CStr();

	// Another object in the same place has nothing of it.
	world.References.Host.Object = "/Project/Другий.frt";
	drawn = world.Draw("Next");
	EXPECT_FALSE(drawn.View().Contains("Нема.frt")) << drawn.CStr();

	(void)world.Draw("Next", true);
	(void)world.Draw("Next");
	ImGui::ClearActiveID();
	(void)world.Draw("Next");
	EXPECT_FALSE(world.Documents.HasPending()) << "an empty field clears no reference by itself";
}
#endif

#endif
