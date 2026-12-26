// The descriptors of the runtime queries' test types (CatalogTestTypes.h).
#include "Assets/Catalog/CatalogTestTypes.h"


namespace frt::test::catalog
{
namespace
{
double ComputeWorth (const SRelic& Relic)
{
	return Relic.Power * 10.0;
}
}


CCatalogTestTypes::CCatalogTestTypes ()
	: Types(
		{
			TypeDescOf<SGear>(), TypeDescOf<SHelmet>(), TypeDescOf<SShield>(), TypeDescOf<SRelic>(),
			TypeDescOf<SStatRow>(), TypeDescOf<SPlainRow>()
		},
		"Core-Test.CatalogTypes")
{
	Gear = CScopedTestTypes::Find<SGear>();
	Helmet = CScopedTestTypes::Find<SHelmet>();
	Shield = CScopedTestTypes::Find<SShield>();
	Relic = CScopedTestTypes::Find<SRelic>();
	StatRow = CScopedTestTypes::Find<SStatRow>();
	PlainRow = CScopedTestTypes::Find<SPlainRow>();
}
}


FRT_REFLECT_STRUCT(frt::test::catalog::SGear, meta::DataAsset)
	FRT_FIELD(Armor, meta::CookTag, meta::FormerNames("Defence"))
	FRT_FIELD(Weight, meta::CookTag)
	FRT_FIELD(Vendor, meta::CookTag, meta::TagAsName)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::catalog::SHelmet, meta::DataAsset, meta::Base<frt::test::catalog::SGear>())
	FRT_FIELD(Element, meta::CookTag)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::catalog::SShield, meta::DataAsset)
	FRT_FIELD(Armor)
	FRT_FIELD(Element, meta::CookTag)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	frt::test::catalog::SRelic,
	meta::Primary("TestRelic"),
	meta::ComputedTag<&frt::test::catalog::ComputeWorth>("Worth", meta::CookTag))
	FRT_FIELD(Title, meta::CookTag)
	FRT_FIELD(Traits, meta::CookTag, meta::TagAsName)
	FRT_FIELD(Power, meta::CookTag)
	FRT_FIELD(bCursed, meta::CookTag)
	FRT_FIELD(Holder, meta::CookTag)
	FRT_FIELD(Element, meta::CookTag)
	FRT_FIELD(Secret)
	FRT_FIELD(Notes, meta::EditorOnly)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::catalog::SStatRow, meta::TableRow, meta::CookRowTags)
	FRT_FIELD(Points, meta::CookTag)
	FRT_FIELD(Ratio, meta::CookTag)
	FRT_FIELD(Title, meta::CookTag)
	FRT_FIELD(Gear, meta::CookTag)
	FRT_FIELD(Cost)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::catalog::SPlainRow, meta::TableRow)
	FRT_FIELD(Points, meta::CookTag)
FRT_REFLECT_END()
