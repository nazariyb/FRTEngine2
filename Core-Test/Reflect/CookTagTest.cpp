// meta::CookTag against meta::EditorOnly (Reflect/TypeRegistry.cpp; asset manager design §10.6): a package has nothing of an
// EditorOnly field, so its tag cannot ship either. Both on one field, or on one computed tag, is refused at registration with
// the type and the field named. A field that gets one of them from the struct field around it is editor data.
#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

#include "Assets/Registry/RegistryTypes.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/ScopedTestTypes.h"
#include "Reflect/TypeRegistry.h"
#include "TestCommon.h"

using namespace frt;
using namespace frt::reflect;


namespace cooktagtest
{
struct SInner
{
	int32 Shown = 1;
	int32 Notes = 2;
};


struct SOuter
{
	int32 Damage = 3;
	SInner Cooked;
	SInner Editor;
};


double ComputeDouble (const SInner& Inner)
{
	return Inner.Shown * 2.0;
}
}


FRT_DECLARE_TYPE(cooktagtest::SInner, "CookTagTest.Inner");
FRT_DECLARE_TYPE(cooktagtest::SOuter, "CookTagTest.Outer");

FRT_REFLECT_STRUCT(
	cooktagtest::SInner, meta::DataAsset, meta::ComputedTag<&cooktagtest::ComputeDouble>("Double", meta::CookTag))
	FRT_FIELD(Shown)
	FRT_FIELD(Notes, meta::EditorOnly)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(cooktagtest::SOuter, meta::DataAsset)
	FRT_FIELD(Damage, meta::CookTag)
	FRT_FIELD(Cooked, meta::CookTag)
	FRT_FIELD(Editor, meta::EditorOnly)
FRT_REFLECT_END()


namespace
{
// Desc registered in a registry of its own; the refusal's message, or empty.
[[nodiscard]] FString Register (const STypeDesc& Desc)
{
	CTypeRegistry registry;
	(void)registry.RegisterCore(Int32TypeDesc);
	(void)registry.RegisterCore(DoubleTypeDesc);
	uint8 image[16] = {};
	SRegisterContext context;
	context.Image = platform::SModuleImage { image, image + sizeof(image) };
	context.ModuleName = "CookTagTest.Module";
	return registry.Register(Desc, context) == InvalidTypeId ? FString(registry.GetLastErrorText()) : FString();
}
}


TEST(CookTagTest, AFieldThatIsEditorOnlyAndCookedIsRefusedByName)
{
	const STypeDesc& inner = *test::TypeDescOf<cooktagtest::SInner>();
	EXPECT_EQ(Register(inner), "");
	std::vector<SFieldDesc> fields(inner.Fields.begin(), inner.Fields.end());
	fields[1].Flags |= EFieldFlags::CookTag;
	STypeDesc both = inner;
	both.Fields = fields;
	EXPECT_EQ(
		Register(both),
		"type 'CookTagTest.Inner': field 'Notes': meta::CookTag on an EditorOnly field: a package does not have the field");
}

TEST(CookTagTest, AComputedTagThatIsEditorOnlyAndCookedIsRefusedByName)
{
	const STypeDesc& inner = *test::TypeDescOf<cooktagtest::SInner>();
	std::vector<SComputedTagDesc> computed(inner.ComputedTags.begin(), inner.ComputedTags.end());
	computed[0].Flags |= EFieldFlags::EditorOnly;
	STypeDesc both = inner;
	both.ComputedTags = computed;
	EXPECT_EQ(
		Register(both),
		"type 'CookTagTest.Inner': computed tag 'Double': meta::CookTag on an EditorOnly tag: a package does not have the tag");
}

TEST(CookTagTest, AKeyIsEditorOnlyWhenAnyFieldOnItsPathIs)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types(
		{ test::TypeDescOf<cooktagtest::SInner>(), test::TypeDescOf<cooktagtest::SOuter>() }, "Core-Test.CookTag");
	ASSERT_TRUE(types.IsRegistered()) << FString(CTypeRegistry::Get().GetLastErrorText()).CStr();
	std::vector<FString> keys;
	for (const STagKeyInfo& key :
		CTypeRegistry::Get().Get(test::CScopedTestTypes::Find<cooktagtest::SOuter>())->TagKeys)
	{
		keys.push_back(FString::Format(
			"{}{}{}", key.Name, HasAnyFlags(key.Flags, assets::ETagFlags::CookTag) ? " cooked" : "",
			HasAnyFlags(key.Flags, assets::ETagFlags::EditorOnly) ? " editor" : ""));
	}
	std::sort(keys.begin(), keys.end());
	EXPECT_EQ(
		keys,
		(std::vector<FString> {
			"Cooked.Notes editor", "Cooked.Shown cooked", "Damage cooked", "Editor.Notes editor", "Editor.Shown editor"
		}));
}
