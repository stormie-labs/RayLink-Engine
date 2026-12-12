// A constant write that the GPU copy already holds leaves the constant buffer clean.
// The buffer keeps a CPU shadow of its contents and Flush uploads the whole shadow when the buffer is dirty. While the
// buffer is clean the shadow equals the uploaded copy, so a write of the bytes the shadow already holds changes neither
// and needs no upload. A dirty buffer is written as before. A pointer handed out for direct writes can change the shadow
// unseen, so such a buffer always takes the write. The comparison is bitwise: -0 and +0 differ, equal NaN bits match.
//
// Header-only, no D3D, no engine calls: the unit tests include this file as it is
// (anomaly-coop tests/test_dx10_constant_shadow.cpp).
#pragma once

#include <stdint.h>
#include <string.h>

namespace dx10_constant_shadow
{
// Whether writing bytes of value at offset into a shadow of size bytes leaves the buffer as it is.
inline bool unchanged(const void* shadow, uint32_t size, bool dirty, bool direct, uint32_t offset, const void* value,
	uint32_t bytes)
{
	return !dirty && !direct && bytes != 0 && offset <= size && bytes <= size - offset &&
		memcmp(static_cast<const unsigned char*>(shadow) + offset, value, bytes) == 0;
}

// The rows a transposed matrix constant stores: row r holds column r of a (a.m[0][r], a.m[1][r], a.m[2][r], a.m[3][r]).
// Fills rows * 4 floats of out and answers out.
template <class Matrix>
const float* matrix_rows(const Matrix& a, uint32_t rows, float (&out)[16])
{
	for (uint32_t r = 0; r < rows && r < 4; ++r)
	{
		out[r * 4 + 0] = a.m[0][r];
		out[r * 4 + 1] = a.m[1][r];
		out[r * 4 + 2] = a.m[2][r];
		out[r * 4 + 3] = a.m[3][r];
	}
	return out;
}
}
