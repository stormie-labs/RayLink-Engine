#pragma once

#include "state_reuse.h"

namespace state_reuse
{
// An on/off switch that is never written to user.ltx (state_reuse.h).
class CCC_SessionSwitch final : public CCC_Integer
{
public:
	CCC_SessionSwitch(LPCSTR name, int* value) : CCC_Integer(name, value, 0, 1) {}
	void Save(IWriter*) override {}
};

inline void register_console()
{
	CMD2(CCC_SessionSwitch, "r__reuse_constants", &constants);
	CMD2(CCC_SessionSwitch, "r__reuse_samplers", &samplers);
}
}
