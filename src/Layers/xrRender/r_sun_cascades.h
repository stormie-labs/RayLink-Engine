#pragma once
#include "r__dsgraph_types.h"
#include "r__sector.h"
#ifdef RAYLINK_DX12
#include <cmath>
#endif

namespace sun
{
	struct ray
	{
		ray() = default;
		ray(Fvector3 const& _P, Fvector3 const& _D): P(_P), D(_D)
		{
		}
		~ray() = default;

		Fvector3 D;
		Fvector3 P;
	};

#ifdef RAYLINK_DX12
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
#endif

	struct cascade
	{
		cascade() : size(0.0f), bias(0.0f), reset_chain(false)
		{
		}
		cascade(const cascade& other)
		{
		}

		Fmatrix xform;
		xr_vector<ray> rays;
		float size;
		float bias;
		bool reset_chain;
#ifdef RAYLINK_DX12
		struct Grid { CascadeAxisPhase x, y; };
		Grid grids[2]{};
#endif

		CFrustum cull_frustum;
		Fvector3 cull_COP;
		Fmatrix cull_xform;

		CDSGraphManager GMCascade = CDSGraphManager(u32(0), u32(STYPE_RENDERABLE + STYPE_RENDERABLESHADOW), { true,false,false,false,true,false,false });
	};
} //namespace sun
