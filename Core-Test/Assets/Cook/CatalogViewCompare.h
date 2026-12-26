#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <span>

#include "Assets/AssetTypes.h"
#include "Assets/Catalog/CatalogView.h"
#include "Containers/String.h"


namespace frt::test
{
/**
 * Whether a mounted cooked registry's view is the one it was written from: every table and every column in the same order,
 * and every array element for element. Only its strings may be more, after the built ones: other sections keep theirs there.
 */
[[nodiscard]] inline ::testing::AssertionResult IsSameView (
	const assets::SCatalogView& Built,
	const assets::SCatalogView& Mounted)
{
	const auto same = [] (auto A, auto B) { return std::equal(A.begin(), A.end(), B.begin(), B.end()); };
	const auto sameKeyIds = [] (std::span<const assets::SCatalogKeyId> A, std::span<const assets::SCatalogKeyId> B)
	{
		return std::equal(
			A.begin(), A.end(), B.begin(), B.end(), [] (const assets::SCatalogKeyId& X, const assets::SCatalogKeyId& Y)
		{
			return X.KeyHash == Y.KeyHash && X.RowId == Y.RowId;
		});
	};
	if (Mounted.Strings.size() < Built.Strings.size()
		|| !same(Built.Strings, Mounted.Strings.first(Built.Strings.size())))
	{
		return ::testing::AssertionFailure() << "the built strings are no prefix of the mounted ones";
	}
	for (const bool bRows : { false, true })
	{
		const std::span<const assets::SCatalogTable> built = bRows ? Built.Rows : Built.Types;
		const std::span<const assets::SCatalogTable> mounted = bRows ? Mounted.Rows : Mounted.Types;
		if (built.size() != mounted.size())
		{
			return ::testing::AssertionFailure() << (bRows ? "row" : "type") << " tables: " << built.size()
				<< " built, " << mounted.size() << " mounted";
		}
		for (size_t t = 0u; t < built.size(); ++t)
		{
			const assets::SCatalogTable& a = built[t];
			const assets::SCatalogTable& b = mounted[t];
			const FString name =
				FString::Format("the {} table {} of {}", bRows ? "row" : "type", t, assets::GetTypeName(a.Type));
			if (a.Type != b.Type || a.Owner != b.Owner || a.bRowColumns != b.bRowColumns || !same(a.Ids, b.Ids)
				|| (!bRows && !same(a.SubAssets, b.SubAssets)) || !sameKeyIds(a.KeyIds, b.KeyIds)
				|| a.Columns.size() != b.Columns.size())
			{
				return ::testing::AssertionFailure() << name.CStr() << " differs";
			}
			for (size_t c = 0u; c < a.Columns.size(); ++c)
			{
				const assets::SCatalogColumn& x = a.Columns[c];
				const assets::SCatalogColumn& y = b.Columns[c];
				if (x.Name != y.Name || x.Type != y.Type || x.bMultiValue != y.bMultiValue || !same(x.Cells, y.Cells)
					|| !same(x.Present, y.Present) || !same(x.Ranges, y.Ranges) || !same(x.Pool, y.Pool))
				{
					return ::testing::AssertionFailure()
						<< name.CStr() << ": column " << FString(x.Name).CStr() << " differs";
				}
			}
		}
	}
	return ::testing::AssertionSuccess();
}
}
