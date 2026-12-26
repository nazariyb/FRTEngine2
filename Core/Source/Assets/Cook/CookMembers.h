#pragma once

#include <memory>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Targets.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Functional/FunctionRef.h"


namespace frt::assets
{
class CMountTable;
class CRulesEngine;


// A file's cook rule for the cook's target: the rule files with that target's Targets: blocks, then its meta (importer
// default < rules < meta, as explain resolves them), with the provenance of the rule. Its Chunk: is not read: cook v0
// cooks everything into chunk 0 (decision 32; chunks are M12's paks).
struct SCookRule
{
	ECookRule Rule = ECookRule::Auto;
	FString Source;
};


enum class ECookMembership : uint8
{
	Member,           // the cook converts it
	Unavailable,      // a member whose importer cannot run on this machine (IMP010): the cook fails on it
	Excluded,         // left out, for every target or by its rule for this one
	TargetExcluded,   // left out because its builder needs an RHI that the target has not
};


/**
 * The cook rules of one target for a host that asks about every revision of its registry (the dev catalog). The registry's
 * CookRule column is the answer as long as no rule file gives a target or a type a rule of its own
 * (CRulesEngine::IsCookRuleSameForEveryTarget); where one does, the rule is resolved as the cook resolves it, once per
 * revision of the record and of its file's meta. It keeps the rule files it read: make a new one when one of them changes.
 * RegistryRules, the registry's own engine, outlives it. Not thread safe.
 */
class FRT_CORE_API CStoredCookRules final
{
public:
	CStoredCookRules (const CRulesEngine& RegistryRules, ETarget Target);
	~CStoredCookRules ();

	CStoredCookRules (const CStoredCookRules&) = delete;
	CStoredCookRules& operator= (const CStoredCookRules&) = delete;

	// How many rules were resolved in full so far.
	[[nodiscard]] uint32 GetResolvedCount () const noexcept;
	/**
	 * Adds the files whose rule was resolved in full and whose meta is another in View, or that are gone, and forgets them. A
	 * meta edited alone changes a record only where it changes the registry's own column (CAssetRegistry::ForEachChangeSince
	 * lists records), so a rule for a target may change with no record changed.
	 */
	void TakeEditedMetas (const CRegistryView& View, std::vector<SAssetId64>& Out);

private:
	friend class CCookMembers;
	struct SImpl;
	std::unique_ptr<SImpl> Impl;
};


// One asset or sub-asset of a kind the cook converts, and what the cook does with it.
struct SCookMember
{
	SAssetData Data;
	ECookMembership Membership = ECookMembership::Member;
	SCookRule Rule;   // its file's cook rule; set for Member and Unavailable (without its Source from CStoredCookRules)
	FString Reason;   // why it is no Member, as the cook's report prints it (Unavailable: IMP010's text without its code)
};


/**
 * The cook's member rule (AssetManager-Design §11.1; Cooker.h lists what is left out), for one target over one registry
 * view: which assets a cook of that target converts, and why it leaves out the others. It writes nothing and builds
 * nothing, so whoever must know what a package would hold asks here instead of cooking.
 *
 * A cook set has the Member ones; a cook fails while there is an Unavailable one, so both are what a package of this
 * registry holds. Rule files and metas are read at the first question about a folder or a file and kept: one object
 * answers for one state of the files. The mounts and the view must outlive it. Not thread safe.
 */
class FRT_CORE_API CCookMembers final
{
public:
	// bDevelopmentContent: DevelopmentOnly assets are members too (--development-content).
	CCookMembers (const CMountTable& Mounts, const CRegistryView& View, ETarget Target, bool bDevelopmentContent);
	// The same answers for the target of Rules, which outlives this and keeps what it read for the next revision's object.
	CCookMembers (const CRegistryView& View, CStoredCookRules& Rules, bool bDevelopmentContent);
	~CCookMembers ();

	CCookMembers (const CCookMembers&) = delete;
	CCookMembers& operator= (const CCookMembers&) = delete;

	/**
	 * Visits the assets of File, a file's record (not a sub-entry), whose kind the cook converts (GetCookKind): its main
	 * asset, then its sub-assets in the view's order. A sub-asset that nothing builds is not visited: it is no asset of a
	 * package. The visitor may move from what it is given.
	 */
	void VisitFile (SRecordId File, TFunctionRef<void(SCookMember& Member)> Visit);
	// Gives a validator's result the severity that the Validation: lists of its subject's folder give it, as `validate` does.
	void ApplyValidation (SDiagnostic& Result);

private:
	struct SImpl;
	std::unique_ptr<SImpl> Impl;
};
}
