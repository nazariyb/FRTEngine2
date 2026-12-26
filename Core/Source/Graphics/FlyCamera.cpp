#include "Graphics/FlyCamera.h"

#include <DirectXMath.h>

#include "Graphics/Camera.h"
#include "Math/MathUtility.h"


namespace frt::graphics
{
void UpdateFlyCamera (CCamera& Camera, const SFlyCameraInput& Input, float DeltaSeconds, float ViewAspect)
{
	if (!Input.bActive)
	{
		return;
	}

	// Look
	const Vector2f look = Input.LookDelta * Camera.RotationSpeed;
	const float aspect = math::Max(ViewAspect, 1e-3f);
	Vector3f rotation = Camera.Transform.GetRotation();
	rotation += Vector3f::LeftVector * (look.y * DeltaSeconds);
	rotation += Vector3f::DownVector * ((look.x / aspect) * DeltaSeconds);
	constexpr float PitchLimit = math::PI_OVER_TWO - 0.001f;
	rotation.x = math::Clamp(rotation.x, -PitchLimit, PitchLimit);
	Camera.Transform.SetRotation(rotation);

	// Move, in camera space
	using namespace DirectX;
	const Vector3f rot = Camera.Transform.GetRotation();   // pitch, yaw, roll (radians)
	const XMMATRIX rotM = XMMatrixRotationRollPitchYaw(rot.x, rot.y, rot.z);
	const XMVECTOR local = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(&Input.Move));
	Vector3f worldMove {};
	XMStoreFloat3(reinterpret_cast<XMFLOAT3*>(&worldMove), XMVector3TransformNormal(local, rotM));

	Camera.MovementSpeed = math::Max(Camera.MovementSpeed + Input.Wheel * 0.3f, 0.001f);
	Camera.Transform.MoveBy(worldMove * DeltaSeconds * Camera.MovementSpeed);
}
}
