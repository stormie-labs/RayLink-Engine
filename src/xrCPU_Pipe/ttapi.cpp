#include "stdafx.h"
#pragma hdrstop

#include <cstdlib>
#include <thread>

namespace
{
struct Worker
{
	HANDLE thread;
	HANDLE ready;
	LPPTTAPI_WORKER_FUNC run;
	LPVOID argument;
};

// One producer builds each batch, runs its last slot and joins before reusing
// any slot. The helpers never retain the caller's stack arguments past the join.
Worker* workers = nullptr;
DWORD workerCount = 0;
DWORD assigned = 0;
HANDLE completed = nullptr;
LONG remaining = 0;

void signalEvent(HANDLE event)
{
	// The owner joins each helper before closing the handles it uses.
	// Continuing on a broken handle could strand a waiter or release live data.
	if (!SetEvent(event))
		std::abort();
}

void waitFor(HANDLE handle)
{
	if (WaitForSingleObject(handle, INFINITE) != WAIT_OBJECT_0)
		std::abort();
}

DWORD WINAPI runHelper(LPVOID parameter)
{
	Worker& worker = *static_cast<Worker*>(parameter);
	for (;;)
	{
		waitFor(worker.ready);
		if (!worker.run)
			return 0;

		worker.run(worker.argument);
		// The interlocked chain publishes every helper's writes to the last
		// finisher, which signals exactly once even if the caller is still busy.
		if (InterlockedDecrement(&remaining) == 0)
			signalEvent(completed);
	}
}
}

DWORD ttapi_Init(_processor_info*)
{
	if (workers)
		return workerCount;

	DWORD count = std::thread::hardware_concurrency();
	if (!count)
		count = 4;

	const char option[] = "-max-threads";
	if (const char* value = strstr(GetCommandLineA(), option))
	{
		unsigned limit;
		if (sscanf_s(value + strlen(option), "%u", &limit) == 1 && limit && limit < count)
			count = limit;
	}

	workers = static_cast<Worker*>(calloc(count, sizeof(Worker)));
	if (!workers)
		return 0;

	workerCount = count;
	if (count == 1)
		return count;

	// Auto-reset events retain a signal across the gap between two waits.
	completed = CreateEvent(nullptr, FALSE, FALSE, nullptr);
	if (!completed)
	{
		ttapi_Done();
		return 0;
	}

	for (DWORD i = 0; i + 1 < count; ++i)
	{
		Worker& worker = workers[i];
		worker.ready = CreateEvent(nullptr, FALSE, FALSE, nullptr);
		if (worker.ready)
			worker.thread = CreateThread(nullptr, 0, runHelper, &worker, 0, nullptr);
		if (!worker.thread)
		{
			ttapi_Done();
			return 0;
		}
	}
	return count;
}

DWORD ttapi_GetWorkersCount()
{
	return workerCount;
}

VOID ttapi_AddWorker(LPPTTAPI_WORKER_FUNC function, LPVOID argument)
{
	Worker& worker = workers[assigned++];
	worker.run = function;
	worker.argument = argument;
}

VOID ttapi_RunAllWorkers()
{
	if (!assigned)
		return;

	const DWORD helpers = assigned - 1;
	if (helpers)
	{
		InterlockedExchange(&remaining, static_cast<LONG>(helpers));
		for (DWORD i = 0; i < helpers; ++i)
			signalEvent(workers[i].ready);
	}

	Worker& caller = workers[helpers];
	caller.run(caller.argument);
	if (helpers)
		waitFor(completed);
	assigned = 0;
}

VOID ttapi_Done()
{
	// Also handles partial initialization. Join individually so large pools
	// do not exceed the Win32 limit on simultaneous waits.
	for (DWORD i = 0; i + 1 < workerCount; ++i)
	{
		Worker& worker = workers[i];
		if (worker.thread)
		{
			worker.run = nullptr;
			signalEvent(worker.ready);
		}
	}
	for (DWORD i = 0; i + 1 < workerCount; ++i)
	{
		Worker& worker = workers[i];
		if (worker.thread)
		{
			waitFor(worker.thread);
			CloseHandle(worker.thread);
		}
		if (worker.ready)
			CloseHandle(worker.ready);
	}
	if (completed)
		CloseHandle(completed);
	completed = nullptr;
	free(workers);
	workers = nullptr;
	workerCount = 0;
	assigned = 0;
}
