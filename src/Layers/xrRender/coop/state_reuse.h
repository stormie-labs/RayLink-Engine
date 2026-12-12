#pragma once

// Switches for the reuse of renderer state whose contents the GPU would receive unchanged. Each one only removes
// re-creation or re-upload of equal data, so the picture is the same with either value; they exist to compare frame
// times within one session. They are never saved to user.ltx: the default in this file always applies after a restart.
namespace state_reuse
{
// r__reuse_constants: a constant write equal to the uploaded copy keeps its buffer clean (dx10ConstantShadow.h).
inline int constants = 1;
// r__reuse_samplers: an anisotropy switch keeps or swaps sampler states instead of re-creating them
// (dx10SamplerVariants.h).
inline int samplers = 1;
}
