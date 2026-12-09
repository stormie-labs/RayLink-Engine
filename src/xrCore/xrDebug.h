#ifndef xrDebugH
#define xrDebugH
#pragma once
#include <atomic>

typedef void crashhandler(void);
typedef void on_dialog(bool before);
// RayLink: the renderer's note on why its D3D device was lost (gpu_device_lost.h). It writes a
// terminated note into out and answers true, or answers false. The crash path calls it: no exceptions, no heavy work, no
// call into Debug. code is the HRESULT the failed call returned.
typedef bool device_lost_note(long code, char* out, unsigned int out_size);

class XRCORE_API xrDebug
{
private:
	// coop: a worker can take a crash callback while the main thread detaches a session.
	std::atomic<crashhandler*> handler{nullptr};
	on_dialog* m_on_dialog;
	bool m_silent_fatal; // Anomaly Coop: set_silent_fatal

public:
	void _initialize(const bool& dedicated);
	void _destroy();

	// Anomaly Coop: for a process with no window and nobody at its screen (a map server): a fatal error goes to the log and the
	// process leaves at once with a non-zero code, no dialog, no crash save, the player's clipboard left alone.
	void set_silent_fatal();
	bool silent_fatal() const { return m_silent_fatal; }

public:
	crashhandler* get_crashhandler()
	{
		return handler.load();
	};

	void set_crashhandler(crashhandler* _handler)
	{
		handler.store(_handler);
	};

	on_dialog* get_on_dialog()
	{
		return m_on_dialog;
	}

	void set_on_dialog(on_dialog* on_dialog)
	{
		m_on_dialog = on_dialog;
	}

	LPCSTR error2string(long code);

	// RayLink: xrCore knows no D3D. The renderer sets its note after it creates its device and
	// clears it (nullptr) before it releases it; a process without a hardware device never sets one. error2string appends the
	// note to the system's text of DXGI_ERROR_DEVICE_REMOVED / _RESET / _HUNG; every other code keeps its text as it was.
	void set_device_lost_note(device_lost_note* note);
	// The note for code into out: true when one was written; false (out empty) for any other code or without a note.
	bool device_lost_note_of(long code, char* out, unsigned int out_size);

	void gather_info(const char* expression, const char* description, const char* argument0, const char* argument1,
	                 const char* file, int line, const char* function, LPSTR assertion_info,
	                 unsigned int assertion_info_size);

	template <int count>
	inline void gather_info(const char* expression, const char* description, const char* argument0,
	                        const char* argument1, const char* file, int line, const char* function,
	                        char (&assertion_info)[count])
	{
		gather_info(expression, description, argument0, argument1, file, line, function, assertion_info, count);
	}

	void fail(const char* e1, const char* file, int line, const char* function, bool& ignore_always);
	void fail(const char* e1, const std::string& e2, const char* file, int line, const char* function,
	          bool& ignore_always);
	void fail(const char* e1, const char* e2, const char* file, int line, const char* function, bool& ignore_always);
	void fail(const char* e1, const char* e2, const char* e3, const char* file, int line, const char* function,
	          bool& ignore_always);
	void fail(const char* e1, const char* e2, const char* e3, const char* e4, const char* file, int line,
	          const char* function, bool& ignore_always);
	//AVO: print, dont crash
	void soft_fail(LPCSTR e1, LPCSTR file, int line, LPCSTR function);
	void soft_fail(LPCSTR e1, const std::string& e2, LPCSTR file, int line, LPCSTR function);
	void soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR file, int line, LPCSTR function);
	void soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR e3, LPCSTR file, int line, LPCSTR function);
	void soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR e3, LPCSTR e4, LPCSTR file, int line, LPCSTR function);
	void soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR e3, LPCSTR e4, LPCSTR e5, LPCSTR file, int line, LPCSTR function);
	//-AVO
	void error(long code, const char* e1, const char* file, int line, const char* function, bool& ignore_always);
	void error(long code, const char* e1, const char* e2, const char* file, int line, const char* function,
	           bool& ignore_always);
	void _cdecl fatal(const char* file, int line, const char* function, const char* F, ...);
	void backend(const char* reason, const char* expression, const char* argument0, const char* argument1,
	             const char* file, int line, const char* function, bool& ignore_always);
	void do_exit(const std::string& message);
};

// warning
// this function can be used for debug purposes only
IC std::string __cdecl make_string(LPCSTR format, ...)
{
	va_list args;
	va_start(args, format);

	char temp[4096];
	vsprintf(temp, format, args);

	return std::string(temp);
}

extern XRCORE_API xrDebug Debug;

// The header line, then (printStack) the Lua and C++ stacks; any thread, the crash handler too (xrDebugNew.cpp).
XRCORE_API void LogStackTrace(LPCSTR header = nullptr, bool printStack = false);

#include "xrDebug_macros.h"

#endif // xrDebugH
