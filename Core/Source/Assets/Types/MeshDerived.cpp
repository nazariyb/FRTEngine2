#include "Assets/Types/MeshDerived.h"


// A mesh's derived data (MeshDerived.h; M9a decision 18). S0b's stub of K9a's file: nothing is computed ("arrives with
// K9a": Out is empty and the sections are left as given); nothing calls it before K9a lifts EnsureModel's CPU part into it.
namespace frt::assets
{
void ComputeMeshDerived (std::span<const graphics::SVertex> /*Vertices*/, std::span<const uint32> /*Indices*/,
	std::span<graphics::SMeshSection> /*InOutSections*/, SMeshDerived& Out)
{
	Out = SMeshDerived {};
}
}
