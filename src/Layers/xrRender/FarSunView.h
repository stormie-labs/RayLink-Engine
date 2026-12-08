#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>

namespace sun
{
inline bool finiteMatrix(const Fmatrix& matrix)
{
    for (const auto& row : matrix.m)
        for (float value : row)
            if (!std::isfinite(value)) return false;
    return true;
}

inline bool validFarTransform(const Fmatrix& matrix)
{
    if (!finiteMatrix(matrix)) return false;
    const auto& m = matrix.m;
    const float det = m[0][0]*(m[1][1]*m[2][2]-m[1][2]*m[2][1])
                    - m[0][1]*(m[1][0]*m[2][2]-m[1][2]*m[2][0])
                    + m[0][2]*(m[1][0]*m[2][1]-m[1][1]*m[2][0]);
    return std::isfinite(det) && det != 0.f && m[3][3] == 1.f;
}

struct FarSunView
{
    unsigned frame{}, resolution{}, quality{}, width{}, height{};
    std::uint64_t ms{};
    bool enabled{}, shafts{}, minmax{};
    float fov{}, nearSize{}, middleSize{}, farSize{};
    Fvector position{}, direction{}, up{}, sun{};
    Fmatrix projection{};

    static bool unit(const Fvector& v)
    {
        const float length2 = v.x*v.x + v.y*v.y + v.z*v.z;
        return length2 > .99f && length2 < 1.01f;
    }

    bool valid() const
    {
        return enabled && resolution && fov > 0.f && fov < 180.f &&
            nearSize > 0.f && middleSize > nearSize && farSize > middleSize && std::isfinite(farSize) &&
            std::isfinite(position.x) && std::isfinite(position.y) && std::isfinite(position.z) &&
            unit(direction) && unit(up) && unit(sun) && finiteMatrix(projection) &&
            projection.m[0][0] != 0.f && projection.m[1][1] != 0.f;
    }

    bool follows(const FarSunView& old) const
    {
        const auto close = [](const Fvector& a, const Fvector& b, float limit)
        {
            const float x = a.x-b.x, y = a.y-b.y, z = a.z-b.z;
            return x*x + y*y + z*z <= limit*limit;
        };
        // At most 50 ms of real time, half a metre, about 0.23 degrees of
        // camera rotation and 0.057 degrees of sunlight rotation.
        return valid() && old.valid() && frame == old.frame + 1 && ms >= old.ms && ms-old.ms <= 50 &&
            resolution == old.resolution && quality == old.quality && shafts == old.shafts && minmax == old.minmax &&
            width == old.width && height == old.height && fov == old.fov && nearSize == old.nearSize &&
            middleSize == old.middleSize && farSize == old.farSize &&
            !std::memcmp(projection.m, old.projection.m, sizeof(projection.m)) &&
            close(position, old.position, .5f) && close(direction, old.direction, .004f) &&
            close(up, old.up, .004f) && close(sun, old.sun, .001f);
    }
};

struct FarSunCadence
{
    FarSunView previous{};

    bool observe(const FarSunView& view)
    {
        // A miss is still an observation. Only capture after two consecutive
        // stable views, so sustained movement does not copy unusable depth.
        const bool stable = view.follows(previous);
        previous = view;
        return stable;
    }
};
}
