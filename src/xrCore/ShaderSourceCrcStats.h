#pragma once

// Counts top-level requests on the calling thread, including all nested reads.
struct ShaderSourceCrcStats
{
    u64 calls;
    u64 us;
    bool fast;
};

XRCORE_API ShaderSourceCrcStats shaderSourceCrcStats();
