#pragma once

// An IGeometryPool that records what frt.Mesh's loader tells it (Assets/Types/MeshType.h; M9a decisions 23, 25, 33; piece
// R9b), for MeshTypeTest and ModelTypeTest: every Admit with its owner, issue order, debug name and stream spans (kept, one
// reference each, as the real pool keeps them), every Remove and CancelReplacement. Its resident bytes are a fixed charge
// per admitted owner, dropped at Remove, so the streamable manager's eviction walk can evict a Cached mesh through it (what
// the real pool's GpuGeometry charge does once a mesh is published). No GPU, no renderer: Headless builds compile it too.
// Main thread.

#include <map>
#include <vector>

#include "Assets/Runtime/AssetType.h"
#include "Assets/Types/MeshType.h"
#include "Containers/String.h"


namespace frt::test
{
class CRecordingGeometryPool final : public assets::IGeometryPool
{
public:
	static constexpr uint64 ChargePerMesh = 64u * 1024u;


	struct SAdmit
	{
		assets::HAsset Owner;
		assets::SIssueOrder Order;
		assets::SGeometryStreams Streams;   // DebugName cleared: it is valid during Admit only (Name keeps a copy)
		FString Name;
	};


	// ---- IResidencyPool ----
	[[nodiscard]] virtual FStringLiteral GetName () const override { return "GpuGeometry"; }
	[[nodiscard]] virtual uint64 GetBudgetBytes () const override { return Budget; }
	[[nodiscard]] virtual uint64 GetResidentBytes () const override { return Resident; }
	virtual void TickCpu (const assets::SResidencyContext& /*Context*/) override {}
	virtual uint64 Trim (uint64 /*BytesToFree*/, assets::ETrimReason /*Reason*/) override { return 0u; }
	[[nodiscard]] virtual bool IsIdle () const override { return true; }

	// ---- IGeometryPool ----
	virtual void Admit (
		assets::HAsset Owner,
		assets::SIssueOrder Order,
		const assets::SGeometryStreams& Streams) override
	{
		SAdmit& admit = Admits.emplace_back();
		admit.Owner = Owner;
		admit.Order = Order;
		admit.Streams = Streams;
		admit.Streams.DebugName = FStringView();
		admit.Name = FString(Streams.DebugName);
		Charge(Owner, ChargePerMesh);
	}

	virtual void Remove (assets::HAsset Owner) override
	{
		Removes.push_back(Owner);
		Charge(Owner, 0u);
	}

	virtual void CancelReplacement (assets::HAsset Owner) override { Cancels.push_back(Owner); }

	[[nodiscard]] virtual assets::SGeometryPoolSlotState GetSlotState (assets::HAsset /*Owner*/) const override
	{
		return {};
	}

	[[nodiscard]] virtual assets::SGeometryPoolStats GetStats () const override { return {}; }

	std::vector<SAdmit> Admits;
	std::vector<assets::HAsset> Removes;
	std::vector<assets::HAsset> Cancels;
	uint64 Budget = ~0ull;
	uint64 Resident = 0u;

private:
	void Charge (assets::HAsset Owner, uint64 Bytes)
	{
		uint64& charge = Charges[(static_cast<uint64>(Owner.Generation) << 32u) | Owner.Index];
		Resident = Resident - charge + Bytes;
		charge = Bytes;
	}

	std::map<uint64, uint64> Charges;
};
}
