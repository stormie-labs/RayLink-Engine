#include "stdafx.h"
#pragma hdrstop

// coop: one producer owns the skinning batch until all helpers finish.
#include "BatchWorkers.h"

namespace
{
	skinning::BatchWorkers pool;
}

DWORD ttapi_Init(_processor_info*)
{
	return pool.initialize();
}

DWORD ttapi_GetWorkersCount()
{
	return pool.workerCount();
}

VOID ttapi_AddWorker(LPPTTAPI_WORKER_FUNC function, LPVOID argument)
{
	pool.add(function, argument);
}

VOID ttapi_RunAllWorkers()
{
	pool.run();
}

VOID ttapi_Done()
{
	pool.stop();
}
