#include "Graphics/SceneExtraction.h"

#include <cmath>

#include "ECS/CoreComponents.h"
#include "ECS/World.h"
#include "Graphics/Comp_Light.h"
#include "Graphics/Comp_Portal.h"
#include "Graphics/Model.h"


namespace frt::graphics
{
void ExtractLights (const CWorld& InWorld, TArray<SLight>& OutLights)
{
	for (auto [id, transform, source] : InWorld.View<const Comp_WorldTransform, const Comp_Light>())
	{
		(void)id;

		if (!source.bEnabled)
		{
			continue;
		}

		// World translation follows the configured precision; the GPU list is always
		// 32-bit, so narrow deliberately here rather than anywhere upstream.
		const Vector3f origin = math::VectorCast<float>(transform.Translation);

		SLight light;
		light.Position  = math::ToDirectXCoordinates(origin);
		light.Emission  = source.Color;
		light.Intensity = source.Intensity;

		// Direction and edges are authored in world space on the component and are NOT
		// rotated by the entity's basis, matching the CEntity scan this replaces.
		// Comp_WorldTransform now makes deriving them from the basis possible - that is a
		// deliberate change to make, not one to slip in during a migration.
		light.Direction = math::ToDirectXCoordinates(source.Direction);

		switch (source.Kind)
		{
			case Comp_Light::EKind::Directional:
				light.Type = static_cast<uint32>(ELightType::Directional);
				break;

			case Comp_Light::EKind::AreaQuad:
			{
				light.Type  = static_cast<uint32>(ELightType::AreaQuad);
				light.Edge1 = math::ToDirectXCoordinates(source.Edge1);
				light.Edge2 = math::ToDirectXCoordinates(source.Edge2);

				// Edges are half-extents.
				const float e1 = std::sqrt(source.Edge1.SizeSquared());
				const float e2 = std::sqrt(source.Edge2.SizeSquared());
				light.Area = 4.0f * e1 * e2;
				break;
			}

			case Comp_Light::EKind::Point:
			default:
				light.Type = static_cast<uint32>(ELightType::Point);
				break;
		}

		OutLights.Add(light);
	}
}

void ExtractPortals (const CWorld& InWorld, TArray<SPortal>& OutPortals)
{
	for (auto [id, transform, source] : InWorld.View<const Comp_WorldTransform, const Comp_Portal>())
	{
		(void)id;

		if (!source.bEnabled)
		{
			continue;
		}

		// Normal and half extents are authored in the entity's local frame and follow its
		// world basis, exactly like the portal visualisation quad built from the same fields;
		// before, only the centre followed the entity and a rotated portal tested a quad that
		// did not match the opening it marked.
		const Vector3f center = math::VectorCast<float>(transform.Translation);
		Vector3f normal = transform.TransformNormal(source.Normal);
		const float normalLength = std::sqrt(normal.SizeSquared());
		if (normalLength > 0.0f)
		{
			normal = normal * (1.0f / normalLength);
		}

		SPortal portal;
		portal.Center = math::ToDirectXCoordinates(center);
		portal.Normal = math::ToDirectXCoordinates(normal);
		portal.Edge1  = math::ToDirectXCoordinates(transform.TransformDirection(source.Edge1));
		portal.Edge2  = math::ToDirectXCoordinates(transform.TransformDirection(source.Edge2));
		portal.Flags  = (source.Shape == Comp_Portal::EShape::Ellipse)
			? portal_flags::Ellipse
			: 0u;

		OutPortals.Add(portal);
	}
}

void ExtractMeshInstances (const CWorld& InWorld, const Vector3r& InOrigin, TArray<SMeshInstance>& OutInstances)
{
	for (auto [id, transform, source] : InWorld.View<const Comp_WorldTransform, const Comp_RenderModel>())
	{
		// Matches the acceleration-structure build's filter: an entity with no model, a hidden one, or one whose model is not
		// Ready (a placeholder is never an instance, M9a decision 36), contributes no instance at all.
		if (!source.bVisible || !source.Model.IsReady())
		{
			continue;
		}

		SMeshInstance instance;
		instance.Entity = id;
		instance.Model = source.Model.Get();
		instance.ModelHandle = source.Model.GetHandle().Handle;

		// Subtract first, narrow second. With a double-precision build that is what keeps
		// an instance accurate far from the origin - the offset is small even when the
		// absolute position is not.
		instance.Transform = ToDirectXHandedness(transform.ToInstanceTransform(InOrigin));

		OutInstances.Add(instance);
	}
}

DirectX::XMFLOAT4X4 ToWorldMatrix (const DirectX::XMFLOAT3X4& InInstanceTransform)
{
	DirectX::XMFLOAT4X4 result = {};

	// Instance[row][col] == World[col][row] - the transpose GetRaytracingTransform applies.
	for (uint32 row = 0u; row < 3u; ++row)
	{
		for (uint32 col = 0u; col < 4u; ++col)
		{
			result.m[col][row] = InInstanceTransform.m[row][col];
		}
	}

	// The column the instance form drops. Constant for an affine transform.
	result.m[0][3] = 0.0f;
	result.m[1][3] = 0.0f;
	result.m[2][3] = 0.0f;
	result.m[3][3] = 1.0f;

	return result;
}
}
