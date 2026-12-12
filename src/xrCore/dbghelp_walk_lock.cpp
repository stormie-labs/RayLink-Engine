#include "stdafx.h"
#include "dbghelp_walk_lock.h"

std::recursive_timed_mutex& dbghelp_walk_lock()
{
	static std::recursive_timed_mutex* const lock = new std::recursive_timed_mutex();
	return *lock;
}
