#pragma once

#include <cmath>

namespace coop::map_heading
{
struct Direction
{
	float x;
	float z;
};

// Inverse of the engine's getH() on the horizontal plane: +Z is zero and +X is negative pi/2.
inline Direction direction_from_yaw(float yaw)
{
	return {-std::sin(yaw), std::cos(yaw)};
}
}
