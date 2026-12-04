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
// An entity the authority has and this copy lacks: ask for it as the roster's missing-entity repair, paced per id.
void client_ask_missing(u16 id);
} // namespace coop::entities
