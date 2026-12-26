#pragma once

#include "Enum.h"
#include "Assets/AssetRef.h"
#include "Containers/Array.h"
#include "Containers/String.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/ScopedTestTypes.h"


/**
 * The reflected types of the runtime queries' tests, chosen for what a query does over several types at once (the asset
 * manager's test types, ManagerTestTypes.h, have one cooked key of each kind):
 *
 * - CatalogTest.Gear and CatalogTest.Helmet, derived from it: a term on the base finds both, and the base's keys are the
 *   derived type's. Armor was called Defence.
 * - CatalogTest.Shield, unrelated: it has an Armor that is not cooked, and an Element of another enum.
 * - CatalogTest.Relic, primary ("TestRelic"): text, a multi-value key, a real, a bool, a reference, an enum, a key that is not
 *   cooked, a cooked computed one and an EditorOnly one.
 * - CatalogTest.StatRow, a row type with meta::CookRowTags; CatalogTest.PlainRow, one without.
 */
namespace frt::test::catalog
{
enum class EElement : uint8
{
	None,
	Fire,
	Ice
};

enum class EShape : uint8
{
	Round,
	Tower
};


struct SGear
{
	int32 Armor = 1;
	double Weight = 1.0;
	FString Vendor;
};


struct SHelmet : SGear
{
	EElement Element = EElement::None;
};


struct SShield
{
	int32 Armor = 1;
	EShape Element = EShape::Round;
};


struct SRelic
{
	FString Title;
	TArray<FString> Traits;
	double Power = 0.0;
	bool bCursed = false;
	assets::TAssetRef<SGear> Holder;
	EElement Element = EElement::None;
	int32 Secret = 0;
	FString Notes;
};


struct SStatRow
{
	int32 Points = 0;
	double Ratio = 0.0;
	FString Title;
	assets::TAssetRef<SGear> Gear;
	int32 Cost = 0;
};


struct SPlainRow
{
	int32 Points = 0;
};


// Every type above in the process-wide type registry for the length of a scope.
class CCatalogTestTypes final
{
public:
	CCatalogTestTypes ();

	[[nodiscard]] bool IsRegistered () const noexcept { return Types.IsRegistered(); }

	reflect::TypeId Gear;
	reflect::TypeId Helmet;
	reflect::TypeId Shield;
	reflect::TypeId Relic;
	reflect::TypeId StatRow;
	reflect::TypeId PlainRow;

private:
	CScopedTestTypes Types;
};
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::test::catalog::EElement,
	FRT_ENUM_ENTRY(frt::test::catalog::EElement, None),
	FRT_ENUM_ENTRY(frt::test::catalog::EElement, Fire),
	FRT_ENUM_ENTRY(frt::test::catalog::EElement, Ice));
FRT_ENUM_FORMER_NAMES(frt::test::catalog::EElement, Fire, "Burn");
FRT_DECLARE_ENUM_REFLECTION(
	frt::test::catalog::EShape,
	FRT_ENUM_ENTRY(frt::test::catalog::EShape, Round),
	FRT_ENUM_ENTRY(frt::test::catalog::EShape, Tower));

FRT_DECLARE_TYPE(frt::test::catalog::EElement, "CatalogTest.Element");
FRT_DECLARE_TYPE(frt::test::catalog::EShape, "CatalogTest.Shape");
FRT_DECLARE_TYPE(frt::test::catalog::SGear, "CatalogTest.Gear");
FRT_DECLARE_TYPE(frt::test::catalog::SHelmet, "CatalogTest.Helmet");
FRT_DECLARE_TYPE(frt::test::catalog::SShield, "CatalogTest.Shield");
FRT_DECLARE_TYPE(frt::test::catalog::SRelic, "CatalogTest.Relic");
FRT_DECLARE_TYPE(frt::test::catalog::SStatRow, "CatalogTest.StatRow");
FRT_DECLARE_TYPE(frt::test::catalog::SPlainRow, "CatalogTest.PlainRow");
