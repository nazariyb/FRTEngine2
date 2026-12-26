// DrawReflectedObject (design §12.3; M6 decision 45, piece J6; UI/ReflectedObjectWidgets.h), drawn without a device in an
// ImGui context of the test's own: a value with a field of every kind the inspector has a widget for (bool, integers,
// floats with a slider and a unit, an enum, flags, strings, a colour, a vector, a nested struct under a category, an
// Instanceable struct, a plain list, a keyed list, a map, optionals, references) draws every row, open, through the
// document accessor (editable) and through a typed instance (read-only), frame after frame, with ImGui's own checks of
// its stacks at every frame's end, and drawing alone asks for no edit. Headless builds have no ImGui: the test is not
// compiled there. Types are registered per test (CScopedTestTypes); one document under a non-ASCII scratch tree.
#include <gtest/gtest.h>

#if !defined(FRT_HEADLESS)

#include <optional>

#include "imgui.h"

#include "TestCommon.h"
#include "Assets/Meta/AssetWriterTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetRef.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSet.h"
#include "Containers/Array.h"
#include "Containers/StringMap.h"
#include "Graphics/SColor.h"
#include "Math/Math.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/ReflectedAccess.h"
#include "Reflect/TypeRegistry.h"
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
FRT_REFLECT_END()


namespace
{
constexpr FStringLiteral EverythingGuid = "5e1a7a3b9c0f42d68e1a2b3c4d5e6f73";
constexpr FStringLiteral EverythingPath = "/Project/Віджети/Усе.frt";


// An ImGui context of the test's own with its font atlas built (no renderer: draw data is made and dropped), current
// while it lives.
class CImGuiFrames
{
public:
	CImGuiFrames ()
		: Previous(ImGui::GetCurrentContext())
		, Context(ImGui::CreateContext())
	{
		ImGui::SetCurrentContext(Context);
		ImGuiIO& io = ImGui::GetIO();
		io.DisplaySize = ImVec2(1280.0f, 900.0f);
		io.DeltaTime = 1.0f / 60.0f;
		io.IniFilename = nullptr;
		unsigned char* pixels = nullptr;
		int width = 0;
		int height = 0;
		io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
	}

	~CImGuiFrames ()
	{
		ImGui::DestroyContext(Context);
		ImGui::SetCurrentContext(Previous);
	}

	CImGuiFrames (const CImGuiFrames&) = delete;
	CImGuiFrames& operator= (const CImGuiFrames&) = delete;

private:
	ImGuiContext* Previous = nullptr;
	ImGuiContext* Context = nullptr;
};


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

	CImGuiFrames frames;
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

#endif
