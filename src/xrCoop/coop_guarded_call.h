// Anomaly Coop — stops a C++ exception at a call whose caller could never catch it, and says what it was.
// The renderer's texture loads are such a call: they run in a task group nobody waits on, so what they throw stays in the
// group and the texture reads as loading for ever. SEH, because the render projects build without C++ exceptions.
// Anything that is not a C++ exception (an access violation, say) goes on to the crash handler.
// No engine dependencies: used by the engine and by the unit-test exe.
//
// Two implementations behind one contract (`call` below: true if fn came back, false with `why` if a C++ exception left it):
//   _MSC_VER — SEH, as in b73, verbatim.
//   others (macOS clang) — an ordinary try/catch with catch(...) as the last line of defence. This is a semantic
//   replacement, not a mechanical one: SEH does not exist here and @try/@catch covers no more of it, but the contract is
//   what matters — a C++ exception must not kill the network thread. A fault that is not a C++ exception (an access
//   violation) still goes on to the system's crash handler, as in the original: catch(...) does not catch signals.
//   The `why` text comes from the active exception itself: the demangled type name, then what() of a std::exception.
#pragma once

#ifdef _MSC_VER

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>

namespace coop::guard
{
constexpr DWORD kCppException = 0xE06D7363;

// What MSVC's throw leaves behind on x64: all links are offsets from the image base in ExceptionInformation[3].
struct ThrowInfoView
{
	uint32_t attributes;
	int32_t unwind;
	int32_t forward;
	int32_t types;
};
struct CatchableView
{
	uint32_t properties;
	int32_t type;
	int32_t mdisp, pdisp, vdisp;
	int32_t size;
	int32_t copy;
};

// The decorated name of the type, then what() if it is a std::exception.
inline void describe(const EXCEPTION_RECORD& r, char* out, size_t cap)
{
	const auto* info = r.NumberParameters >= 4 ? reinterpret_cast<const ThrowInfoView*>(r.ExceptionInformation[2]) : nullptr;
	if (!info)
	{
		snprintf(out, cap, "C++ exception of unknown type");
		return;
	}
	const uintptr_t base = r.ExceptionInformation[3];
	const auto* list = reinterpret_cast<const int32_t*>(base + info->types);
	const char* top = "";
	const std::exception* std_exc = nullptr;
	for (int32_t i = 0; i < list[0]; ++i)
	{
		const auto& c = *reinterpret_cast<const CatchableView*>(base + list[1 + i]);
		const char* name = reinterpret_cast<const char*>(base + c.type) + 2 * sizeof(void*); // past type_info's two pointers
		if (i == 0) top = name;
		if (!strcmp(name, ".?AVexception@std@@"))
			std_exc = reinterpret_cast<const std::exception*>(r.ExceptionInformation[1] + c.mdisp);
	}
	snprintf(out, cap, "%s%s%s", top, std_exc ? ": " : "", std_exc ? std_exc->what() : "");
}

inline int filter(const EXCEPTION_POINTERS* e, char* why, size_t cap)
{
	if (e->ExceptionRecord->ExceptionCode != kCppException) return EXCEPTION_CONTINUE_SEARCH;
	describe(*e->ExceptionRecord, why, cap);
	return EXCEPTION_EXECUTE_HANDLER;
}

// True if fn came back on its own; false with `why` filled if a C++ exception left it.
inline bool call(void (*fn)(void*), void* arg, char* why, size_t cap)
{
	__try
	{
		fn(arg);
		return true;
	}
	__except (filter(GetExceptionInformation(), why, cap))
	{
		return false;
	}
}
} // namespace coop::guard

#else // !_MSC_VER

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <typeinfo>

#if defined(__APPLE__) || defined(__GLIBC__)
#include <cxxabi.h>
#endif

namespace coop::guard
{
// The demangled type name of the exception, then what() if it is a std::exception.
inline void describe(const std::exception_ptr& e, char* out, size_t cap)
{
	try
	{
		std::rethrow_exception(e);
	}
	catch (const std::exception& ex)
	{
		const char* name = typeid(ex).name();
		char* dem = nullptr;
		int status = 0;
#if defined(__APPLE__) || defined(__GLIBC__)
		dem = abi::__cxa_demangle(name, nullptr, nullptr, &status);
#endif
		snprintf(out, cap, "%s%s%s", status == 0 && dem ? dem : name, *ex.what() ? ": " : "", ex.what());
		std::free(dem);
	}
	catch (...)
	{
		snprintf(out, cap, "C++ exception of unknown type");
	}
}

// True if fn came back on its own; false with `why` filled if a C++ exception left it.
inline bool call(void (*fn)(void*), void* arg, char* why, size_t cap)
{
	try
	{
		fn(arg);
		return true;
	}
	catch (...)
	{
		// The last line of defence: whatever left fn, the caller learns of it and the network thread lives on.
		// A signal (SIGSEGV and the like) is not caught here: it goes to the crash handler, as in b73.
		describe(std::current_exception(), why, cap);
		return false;
	}
}
} // namespace coop::guard

#endif // _MSC_VER
