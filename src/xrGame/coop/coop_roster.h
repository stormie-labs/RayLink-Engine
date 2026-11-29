#pragma once

#include "xrCoop/coop_protocol.h"

class CSE_ALifeDynamicObject;

namespace coop::entities
{
// Hints ask the authority; they make no change to the local NPC. Ids are in local numbering.
void client_probe_mirror(u16 id);
void client_forget_mirror_probe(u16 id);
void client_on_state_dump(PeerId from, Reader& r);
void client_apply_mirror_remove(u16 id);
void client_apply_mirror_offline(CSE_ALifeDynamicObject& entity);
} // namespace coop::entities
