#ifndef _XR_POOL_H
#define _XR_POOL_H

#include <stddef.h>

// В сталкере x64 беда с luajit`ом - из-за того, что луаджит непременно требуется память из младших адресов,
// на больших локациях луаджит не может выделить память, так как она уже занята под другие ресурсы игры.
// Как вариант попробую выделить большой кусок памяти(128МБ) в начале игры и буду его потихоньку выдавать луаджиту

#ifdef __cplusplus
extern "C" {
#endif

void XR_INIT();
void* XR_MMAP(size_t size);
void XR_DESTROY(void* p, size_t size);

void XR_EARLY_INIT();

// Requests may be retried by LuaJIT. Keep the last failed size even when its log sample was suppressed.
typedef struct XR_ARENA_STATS
{
	int chunks; // the reservation, in chunks (0: nothing reserved)
	int chunk_kb; // the size of a chunk, KB
	int used_chunks; // chunks LuaJIT holds
	int free_chunks;
	int longest_free; // the longest run of free chunks
	unsigned failures; // XR_MMAP calls that gave no memory
	size_t last_failed_bytes;
} XR_ARENA_STATS;
void XR_STATS(XR_ARENA_STATS* out);

// The game's log for the arena's line (this library has no log of its own: the engine gives its Msg). The line goes out at the
// first failure and then at every XR_ARENA_LOG_EVERY-th, so a script that catches the error and tries again cannot flood the log.
#define XR_ARENA_LOG_EVERY 100
void XR_SET_LOG(void (*log)(const char* line));

#ifdef __cplusplus
}
#endif

#endif