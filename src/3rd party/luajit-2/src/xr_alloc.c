#include "xr_alloc.h"
#include "lj_def.h"
#include "lj_arch.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>

typedef long (*PNTAVM)(HANDLE handle, void **addr, ULONG zbits,
		       size_t *size, ULONG alloctype, ULONG prot);
extern PNTAVM ntavm;
/* Number of top bits of the lower 32 bits of an address that must be zero.
** Apparently 0 gives us full 64 bit addresses and 1 gives us the lower 2GB.
*/
#define NTAVM_ZEROBITS		1

#define MAX_SIZE_T		(~(size_t)0)
#define MFAIL			((void *)(MAX_SIZE_T))

// Луаджит выделяет память кусками, кратными 128К
// Поэтому сделаю два пула по эти размеры
#define CHUNK_SIZE (64 * 1024)
#ifndef CHUNK_COUNT // a test build of the bookkeeping takes a small arena
#define CHUNK_COUNT 8192
#endif

#define CHUNKS_FROM_SIZE(x) ((x + CHUNK_SIZE - 1) / CHUNK_SIZE)

static int inited = 0;
void* g_heap;
char g_heapMap[CHUNK_COUNT + 1];
char* g_firstFreeChunk;
char* find_free(int size);

static unsigned g_failures;
static size_t g_lastFailedBytes;
static void (*g_log)(const char* line);

void XR_SET_LOG(void (*log)(const char* line))
{
	g_log = log;
}

// From the map: the chunks held and free, and the longest free run (the biggest block LuaJIT can still get at once).
void XR_STATS(XR_ARENA_STATS* out)
{
	int used = 0, run = 0, longest = 0;
	if (g_heap)
		for (int i = 0; i < CHUNK_COUNT; i++)
		{
			if (g_heapMap[i] == 'x')
			{
				run++;
				if (run > longest)
					longest = run;
			}
			else
			{
				run = 0;
				used++;
			}
		}
	out->chunks = g_heap ? CHUNK_COUNT : 0;
	out->chunk_kb = CHUNK_SIZE / 1024;
	out->used_chunks = used;
	out->free_chunks = out->chunks - used;
	out->longest_free = longest;
	out->failures = g_failures;
	out->last_failed_bytes = g_lastFailedBytes;
}

// Repeated allocation retries can flood the log. Scan the map only when emitting a sample.
static void note_failure(size_t size, const char* why)
{
	XR_ARENA_STATS st;
	char line[320];
	g_failures++;
	g_lastFailedBytes = size;
	if (!g_log || (g_failures != 1 && g_failures % XR_ARENA_LOG_EVERY != 0))
		return;
	XR_STATS(&st);
	snprintf(line, sizeof(line),
	         "! [lua] arena: %s for %zu bytes (%zu chunks): %d of %d chunks used, %d free, the longest free run %d chunks "
	         "(%d KB a chunk), failure #%u",
	         why, size, size / CHUNK_SIZE + (size % CHUNK_SIZE != 0), st.used_chunks, st.chunks, st.free_chunks, st.longest_free,
	         st.chunk_kb, g_failures);
	g_log(line);
}

//#define DEBUG_MEM
#ifdef DEBUG_MEM
static char buf[100];
void dump_map(void* ptr, size_t size, char c);
#endif

void XR_INIT()
{
	if (inited)
		return;
	g_heap = NULL;
	size_t size = CHUNK_SIZE * CHUNK_COUNT;
	// RayLink 2026-11-13: the range is reserved here and a chunk is committed when LuaJIT takes it (XR_MMAP). It was committed
	// whole: 512 MB of commit in every process of the game, the client, the world server and each map server, while its Lua
	// uses 55 to 90 MB (the console's coop_memory_map shows the block). What LuaJIT needs is the low addresses, and the
	// reservation keeps them. A chunk LuaJIT gives back stays committed and is handed out again as it is, as before.
	long st = ntavm(INVALID_HANDLE_VALUE, &g_heap, NTAVM_ZEROBITS, &size,
	                MEM_RESERVE, PAGE_READWRITE);

	for (int i = 0; i < CHUNK_COUNT; i++)
		g_heapMap[i] = 'x';
	g_heapMap[CHUNK_COUNT] = 0;
	g_firstFreeChunk = g_heapMap;

#ifdef DEBUG_MEM	
	sprintf(buf, "XR_INIT create_block %p result=%X\r\n", g_heap, st);
	OutputDebugString(buf);
#endif
	inited = 1;
}

void* XR_MMAP(size_t size)
{
#ifdef DEBUG_MEM
	sprintf(buf, "XR_MMAP(%Iu)", size);
	OutputDebugString(buf);
#endif
	int chunks = CHUNKS_FROM_SIZE(size);
	char* s = g_heap ? find_free(chunks) : NULL; // no reservation: no memory, as when the range is used up
	void* ptr = MFAIL;
	if (s != NULL) {
		ptr = (char*)g_heap + CHUNK_SIZE * (s - g_heapMap);
		// commit what is handed out: nothing for a chunk that was committed before (its pages stay as they are), zero pages
		// for one used for the first time. No commit left in the system: no memory, the chunks stay free.
		if (!VirtualAlloc(ptr, (size_t)chunks * CHUNK_SIZE, MEM_COMMIT, PAGE_READWRITE))
		{
			note_failure(size, "commit failed");
			return MFAIL;
		}
		for (int i = 0; i < chunks; i++)
			s[i] = 'a';
		if (s == g_firstFreeChunk)
			g_firstFreeChunk = find_free(1);
	}
	else
		note_failure(size, g_heap ? "no free run" : "nothing reserved");
#ifdef DEBUG_MEM
	sprintf(buf, " ptr=%p chunks %d\r\n", ptr, chunks);
	OutputDebugString(buf);
	dump_map(ptr, size, 'U');
#endif
	return ptr;
}

// Судя по комментарию к CALL_MUNMAP, луаджит может объединять выделенные ему чанки
// и освобождать их как один. Надеюсь он не слепит вместе чанки из разных пулов
void XR_DESTROY(void* ptr, size_t size)
{
#ifdef DEBUG_MEM
	sprintf(buf, "XR_DESTROY(ptr=%p, size=%Iu)", ptr, size);
	OutputDebugString(buf);
#endif
	char* s = g_heapMap + ((char*)ptr - (char*)g_heap) / CHUNK_SIZE;
	int count = CHUNKS_FROM_SIZE(size);
	for (int i = 0; i < count; i++)
		s[i] = 'x';
	if (s < g_firstFreeChunk || !g_firstFreeChunk)
		g_firstFreeChunk = s;
#ifdef DEBUG_MEM	
	dump_map(ptr, size, 'X');
#endif
}

// Находит подряд идущие свободные чанки количеством size, начиная с первого свободного
// Возвращает указатель на группу из heapMap или NULL, если найти не удалось
char* find_free(int size)
{
	char* p = g_firstFreeChunk;
	if (!p) return NULL;

	int count = 0;
	while (*p != '\0') {
		if (*p == 'x')
			count++;
		else
			count = 0;
		p++;
		if (count >= size)
			return p - count;
	}
	return NULL;
}

void XR_EARLY_INIT()
{
	ntavm = (PNTAVM)GetProcAddress(GetModuleHandleA("ntdll.dll"),
	                               "NtAllocateVirtualMemory");
	XR_INIT();
}

static 	char temp[1025];
void dump_map(void* ptr, size_t size, char c)
{
#ifdef DEBUG_MEM
	OutputDebugString("heap:\r\n|-------|-------|-------|-------|-------|-------|-------|-------|-------|-------|-------|-------|-------|-------|-------|-------\r\n");
	strcpy(temp, g_heapMap);
	char *cur = temp + ((char*)ptr - (char*)g_heap) / CHUNK_SIZE;
	for (int i = 0; i < size / CHUNK_SIZE; i++)
		cur[i] = c;
	
	for (int i = 0; i < 8; i++)
	{
		char a = temp[i * 128 + 128];
		temp[i * 128 + 128] = '\0';
		OutputDebugString(temp + i * 128);
		temp[i * 128 + 128] = a;
		OutputDebugString("\r\n");
	}
	OutputDebugString("--------------------------------------------------------------------------------------------------------------------------------\r\n");
#endif
}
