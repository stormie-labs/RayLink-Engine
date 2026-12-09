#pragma once
#include <cmath>

namespace sun
{
struct CascadeAxisPhase
{
    Fvector previous{};
    unsigned resolution = 0;
    double phase = 0;

    double update(const Fvector& axis, const Fvector& eye, unsigned dimension)
    {
        // Transport the fractional grid at the eye through light rotation.
        // Camera translation alone contributes exactly zero, even across cells.
        if (dimension != resolution ||
            axis.x * previous.x + axis.y * previous.y + axis.z * previous.z <= 0.f)
            phase = 0;
        else
        {
            const double delta = (double(axis.x) - previous.x) * eye.x +
                (double(axis.y) - previous.y) * eye.y + (double(axis.z) - previous.z) * eye.z;
            phase = std::remainder(phase - delta * (0.5 * dimension), 1.0);
        }
        previous = axis;
        resolution = dimension;
        return phase;
    }
};

inline void snap_sun_cascade(Fmatrix& map, const Fmatrix& inverse, Fvector& shift, float resolution,
    double phaseX = 0, double phaseY = 0)
{
    const double half = resolution * 0.5;
    const auto snap = [half](float offset, float direction, double phase)
    {
        // Round towards the incoming rays so the next cascade still covers them.
        const double texels = offset * half - phase;
        return float(((direction > 0.f ? std::ceil(texels) : std::floor(texels)) + phase) / half);
    };
    Fvector direction = shift;
    map.transform_dir(direction);
    const float x = snap(map._41, direction.x, phaseX);
    const float y = snap(map._42, direction.y, phaseY);
    Fvector correction = {x - map._41, y - map._42, 0.f};
    inverse.transform_dir(correction);
    shift.sub(correction);
    map._41 = x;
    map._42 = y;
}

class CascadeGrid
{
    struct Axes { CascadeAxisPhase x, y; };
    Axes views[2]{};

public:
    void fit(bool second, const Fvector& eye, unsigned resolution, Fmatrix& map,
        const Fmatrix& inverse, Fvector& shift)
    {
        auto& axes = views[second ? 1 : 0];
        const double x = axes.x.update({map._11, map._21, map._31}, eye, resolution);
        const double y = axes.y.update({map._12, map._22, map._32}, eye, resolution);
        // Fitting changes only the translation. The inverse linear transform
        // still maps the rounding correction back to the caster volume.
        snap_sun_cascade(map, inverse, shift, float(resolution), x, y);
    }
};
}
