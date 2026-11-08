// The BLAS layout and compaction check (Source/CompactionCheck.cpp): one inline ray per thread over a dense
// grid, against a TLAS over the BLAS under test, writing the committed hit so that the BLASes can be compared
// bit for bit. A non-opaque triangle counts only where it passes an alpha test that depends on the candidate's
// barycentrics and primitive, so the sections' opaque flags change the result; the number of non-opaque
// candidates the traversal offers is a fingerprint of the traversal itself.

struct SPush
{
	uint Size;      // rays per side of the grid
	uint3 Pad;
};

ConstantBuffer<SPush> g_Push : register(b0);
RaytracingAccelerationStructure g_Tlas : register(t0);

struct SHitRecord
{
	uint Status;        // 0 for a miss, 1 for a triangle hit
	uint T;             // the committed hit's distance, as bits
	uint Primitive;
	uint Geometry;
	uint BaryU;         // the committed hit's barycentrics, as bits
	uint BaryV;
	uint FrontFace;
	uint Candidates;    // non-opaque candidates the traversal offered
};

RWStructuredBuffer<SHitRecord> g_Output : register(u0);

bool PassesAlphaTest (float2 Barycentrics, uint Primitive)
{
	return Barycentrics.x + 0.2f * float(Primitive % 3u) < 0.65f;
}

[numthreads(8, 8, 1)]
void main (uint3 Id : SV_DispatchThreadID)
{
	if (Id.x >= g_Push.Size || Id.y >= g_Push.Size)
	{
		return;
	}
	const float2 uv = (float2(Id.xy) + 0.5f) / float(g_Push.Size) * 2.0f - 1.0f;
	RayDesc ray;
	ray.Origin = float3(uv * 1.35f, -3.0f);
	ray.Direction = normalize(float3(uv.x * 0.2f + 0.05f, uv.y * -0.15f, 1.0f));
	ray.TMin = 0.0f;
	ray.TMax = 100.0f;

	RayQuery<RAY_FLAG_NONE> query;
	query.TraceRayInline(g_Tlas, RAY_FLAG_NONE, 0xFF, ray);
	uint candidates = 0u;
	while (query.Proceed())
	{
		if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
		{
			++candidates;
			if (PassesAlphaTest(query.CandidateTriangleBarycentrics(), query.CandidatePrimitiveIndex()))
			{
				query.CommitNonOpaqueTriangleHit();
			}
		}
	}

	SHitRecord record = (SHitRecord)0;
	if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
	{
		record.Status = 1u;
		record.T = asuint(query.CommittedRayT());
		record.Primitive = query.CommittedPrimitiveIndex();
		record.Geometry = query.CommittedGeometryIndex();
		record.BaryU = asuint(query.CommittedTriangleBarycentrics().x);
		record.BaryV = asuint(query.CommittedTriangleBarycentrics().y);
		record.FrontFace = query.CommittedTriangleFrontFace() ? 1u : 0u;
	}
	record.Candidates = candidates;
	g_Output[Id.y * g_Push.Size + Id.x] = record;
}
