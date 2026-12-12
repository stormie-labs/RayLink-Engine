// The constant buffer's equal-write test and its matrix write for a clean buffer. Included once, by
// xrRenderDX10/dx10ConstantBuffer_impl.h, after the class and the constant classes (RC_*) are declared.
#pragma once

#include "../../xrRenderDX10/dx10ConstantShadow.h"
#include "state_reuse.h"

// A write equal to the uploaded copy keeps the buffer clean (dx10ConstantShadow.h).
// Page retirement and binding restoration remain independent of the dirty flag.
IC bool dx10ConstantBuffer::Matches(u32 offset, const void* value, u32 bytes) const
{
	return state_reuse::constants &&
		dx10_constant_shadow::unchanged(m_pBufferData, m_uiBufferSize, m_bChanged, m_directAccess, offset, value, bytes);
}

// Writes element `element` of a transposed matrix constant of class cls into a clean buffer and answers true: the rows
// are packed once, an equal matrix leaves the buffer clean, a different one is copied and marks it. Answers false, with
// nothing done, for a dirty buffer, an escaped pointer, r__reuse_constants 0, a class that is not a matrix and a range
// outside the buffer: the caller's stock write then runs, with its own checks.
IC bool dx10ConstantBuffer::WriteMatrix(u32 offset, u16 cls, u32 element, const Fmatrix& A)
{
	if (m_bChanged || m_directAccess || !state_reuse::constants)
		return false;
	const u32 rows = cls == RC_2x4 ? 2 : cls == RC_3x4 ? 3 : cls == RC_4x4 ? 4 : 0;
	const u32 bytes = rows * lineSize;
	const u32 base = offset + bytes * element;
	if (!rows || base > m_uiBufferSize || bytes > m_uiBufferSize - base)
		return false;
	float packed[16];
	dx10_constant_shadow::matrix_rows(A, rows, packed);
	if (!Matches(base, packed, bytes))
		memcpy(Access(u16(base)), packed, bytes);
	return true;
}
