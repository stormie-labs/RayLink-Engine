#ifndef r_backend_treeH
#define r_backend_treeH
#pragma once

class ECORE_API R_tree
{
public:
	R_constant* c_m_xform_v;
	R_constant* c_m_xform;
	R_constant* c_consts;
	R_constant* c_wave;
	R_constant* c_wind;
	R_constant* c_c_scale;
	R_constant* c_c_bias;
	R_constant* c_c_sun;

public:
#ifdef RAYLINK_DX12
	// Only names are stable for the lifetime of a bound constant table.
	// Resolve missing uniforms once too. Values and buffers remain per draw.
	struct Bindings
	{
		R_constant *prevWave = nullptr, *prevWind = nullptr, *setup = nullptr;
		R_constant *current = nullptr, *previous = nullptr;
		bool resolved = false;

		void invalidate() { resolved = false; }

		template<class Backend, class Name>
		void resolve(Backend& backend, Name& wave, Name& wind, Name& settings, Name& now, Name& prev)
		{
			if (resolved)
				return;
			prevWave = backend.get_c(wave);
			prevWind = backend.get_c(wind);
			setup = backend.get_c(settings);
			current = backend.get_c(now);
			previous = backend.get_c(prev);
			resolved = true;
		}
	} bindings;
#endif

	R_tree();
	void unmap();

	void set_c_m_xform_v(R_constant* C) { c_m_xform_v = C; }
	void set_c_m_xform(R_constant* C) { c_m_xform = C; }
	void set_c_consts(R_constant* C) { c_consts = C; }
	void set_c_wave(R_constant* C) { c_wave = C; }
	void set_c_wind(R_constant* C) { c_wind = C; }
	void set_c_c_scale(R_constant* C) { c_c_scale = C; }
	void set_c_c_bias(R_constant* C) { c_c_bias = C; }
	void set_c_c_sun(R_constant* C) { c_c_sun = C; }

	void set_m_xform_v(Fmatrix& mat);
	void set_m_xform(Fmatrix& mat);
	void set_consts(float x, float y, float z, float w);
	void set_wave(Fvector4& vec);
	void set_wind(Fvector4& vec);
	void set_c_scale(float x, float y, float z, float w);
	void set_c_bias(float x, float y, float z, float w);
	void set_c_sun(float x, float y, float z, float w);
};
#endif
