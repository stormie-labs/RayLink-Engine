#include "stdafx.h"
#include "coop_console_port.h"

#include "../XR_IOConsole.h"
#include "../../xrCoop/coop_console_port_rules.h"

#include <winsock2.h> // windows.h comes without winsock.h (WIN32_LEAN_AND_MEAN)

#include <atomic>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace coop_console_port
{
namespace
{
using namespace coop::console_port;

constexpr long kPollUs = 200000; // how often the port's thread looks at its stop flag while it waits
// A tool that stops reading its answers holds a reply this long at most: the thread goes on and the exit never waits on it.
constexpr DWORD kSendTimeoutMs = 1000;
// Early in the frame list, before the frame's own work, as a typed line runs from the input's frame.
constexpr int kFramePriority = REG_PRIORITY_HIGH;

// In Device.seqFrame once the port is open: OnFrame runs the lines that came since the previous frame. The end of the device
// loop (Device.seqAppEnd) stops and joins its thread and closes the socket.
struct Port : public pureFrame, public pureAppEnd
{
	void _BCL OnFrame() override;
	void OnAppEnd() override;

	SOCKET listener = INVALID_SOCKET;
	std::thread thread;
	std::atomic<bool> stop{false};
	std::atomic<bool> pending{false}; // set after a push: the main thread takes the lock only then
	xrCriticalSection lock; // the queue
	Queue queue;
	std::vector<std::string> taken; // the main thread's, reused every frame
	uint32_t refused_told = 0;
	char token[kTokenSize] = {}; // made at the open, read by the port's thread only after it starts
	char token_file[MAX_PATH] = {};
};

// Made when the port opens and never freed: the device's lists name it until the process ends.
Port* g_port = nullptr;

// False: the tool did not take it (gone, or not reading within kSendTimeoutMs); the connection ends.
bool send_text(SOCKET s, const char* text)
{
	size_t n = std::strlen(text);
	while (n)
	{
		const int sent = send(s, text, int(n), 0);
		if (sent <= 0)
			return false;
		text += sent;
		n -= size_t(sent);
	}
	return true;
}

// select() with the poll timeout: true when `s` can be read, false on a timeout or a failure (`failed`).
bool readable(SOCKET s, bool& failed)
{
	fd_set set;
	FD_ZERO(&set);
	FD_SET(s, &set);
	timeval wait{0, kPollUs};
	const int ready = select(0, &set, nullptr, nullptr, &wait);
	failed = ready < 0;
	return ready > 0;
}

void serve(Port& port, SOCKET client)
{
	Talk talk(port.token, GetTickCount64());
	const auto send = [client](const char* text) { return send_text(client, text); };
	char buffer[1024];
	while (!port.stop.load())
	{
		bool failed = false;
		if (!readable(client, failed))
		{
			if (failed || !talk.waiting(GetTickCount64(), send))
				return;
			continue;
		}
		const int got = recv(client, buffer, int(sizeof(buffer)), 0);
		if (got <= 0)
			return;
		const bool goes_on = talk.feed(buffer, size_t(got),
			[&](std::string_view line) {
				bool queued;
				{
					xrCriticalSectionGuard guard(&port.lock);
					queued = port.queue.push(line);
				}
				if (queued)
					port.pending.store(true);
				return queued;
			},
			send, [&] { return port.stop.load(); });
		if (!goes_on || !talk.waiting(GetTickCount64(), send))
			return;
	}
}

void run(Port* port)
{
	while (!port->stop.load())
	{
		bool failed = false;
		if (!readable(port->listener, failed))
		{
			if (failed)
				return;
			continue;
		}
		const SOCKET client = accept(port->listener, nullptr, nullptr);
		if (client == INVALID_SOCKET)
			continue;
		const DWORD timeout = kSendTimeoutMs;
		setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
		serve(*port, client);
		closesocket(client);
	}
}

void Port::OnAppEnd()
{
	Device.seqFrame.Remove(this);
	stop.store(true);
	if (thread.joinable())
		thread.join();
	closesocket(listener);
	listener = INVALID_SOCKET;
	WSACleanup();
	DeleteFileA(token_file); // the token dies with the port
}

// The token's bytes from the system's random source (bcrypt.dll, bound at run time like DbgHelp). False: none, and no port.
bool random_token(char (&out)[kTokenSize])
{
	using GenRandom = LONG(WINAPI*)(void*, PUCHAR, ULONG, ULONG);
	constexpr ULONG kSystemPreferredRng = 0x00000002; // BCRYPT_USE_SYSTEM_PREFERRED_RNG
	HMODULE dll = GetModuleHandleW(L"bcrypt.dll");
	if (!dll)
		dll = LoadLibraryExW(L"bcrypt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
	const auto gen = dll ? reinterpret_cast<GenRandom>(GetProcAddress(dll, "BCryptGenRandom")) : nullptr;
	uint8_t bytes[kTokenBytes];
	if (!gen || gen(nullptr, bytes, ULONG(sizeof(bytes)), kSystemPreferredRng) < 0)
		return false;
	token_text(bytes, out);
	SecureZeroMemory(bytes, sizeof(bytes));
	return true;
}

// The token into its file beside the log, readable by this PC user's tools; the log names the file, never the token.
bool write_token(const char* path, const char* token)
{
	const HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;
	DWORD written = 0;
	const DWORD size = DWORD(std::strlen(token));
	const bool ok = WriteFile(file, token, size, &written, nullptr) && written == size;
	CloseHandle(file);
	if (!ok)
		DeleteFileA(path);
	return ok;
}

// Main thread: the token is written and the socket is bound and listening before the thread starts, so every failure is told
// here.
void open(const Options& options)
{
	char token[kTokenSize];
	char token_file[MAX_PATH];
	if (!token_path(xrLogger::GetLogPath(), token_file, sizeof(token_file)) || !random_token(token) ||
	    !write_token(token_file, token))
	{
		Msg("! console port: cannot make its token beside the log, the port stays closed");
		return;
	}
	WSADATA wsa;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
	{
		Msg("! console port: sockets are unavailable, the port stays closed");
		DeleteFileA(token_file);
		return;
	}
	const SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	BOOL exclusive = TRUE; // no other process can bind the same port over ours and read the lines
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_port = htons(options.port);
	address.sin_addr.s_addr = htonl(kListenAddress);
	if (s == INVALID_SOCKET
	    || setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) != 0
	    || bind(s, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 || listen(s, 1) != 0)
	{
		Msg("! console port: cannot listen on 127.0.0.1:%u (error %d), the port stays closed", u32(options.port),
			WSAGetLastError());
		if (s != INVALID_SOCKET)
			closesocket(s);
		WSACleanup();
		DeleteFileA(token_file);
		return;
	}
	g_port = new Port();
	g_port->listener = s;
	std::memcpy(g_port->token, token, sizeof(token));
	std::memcpy(g_port->token_file, token_file, sizeof(token_file));
	SecureZeroMemory(token, sizeof(token));
	g_port->thread = std::thread(run, g_port);
	Device.seqFrame.Add(g_port, kFramePriority);
	Device.seqAppEnd.Add(g_port);
	Msg("* console port: listening on 127.0.0.1:%u", u32(options.port));
	Msg("* console port token in %s", token_file);
}

void Port::OnFrame()
{
	if (!pending.exchange(false))
		return;
	uint32_t refused_now;
	{
		xrCriticalSectionGuard guard(&lock);
		queue.take(taken);
		refused_now = queue.refused();
	}
	if (refused_now != refused_told)
	{
		Msg("! console port: %u line(s) refused so far, the queue was full", refused_now);
		refused_told = refused_now;
	}
	for (const std::string& line : taken)
	{
		Msg("~ console port: %s", line.c_str());
		Console->Execute(line.c_str());
	}
	taken.clear();
}

// The port opens at the start of the device loop, not while the game module loads: sockets must not start under the loader's
// lock.
struct Opener : public pureAppStart
{
	Options options;

	void OnAppStart() override
	{
		Device.seqAppStart.Remove(this);
		open(options);
	}
};

// Made only when the port is asked for, never freed.
Opener* g_opener = nullptr;
} // namespace

void install()
{
	Options options;
	const char* error = nullptr;
	if (!parse_options(Core.Params, options, error))
		Msg("! console port: %s, the port stays closed", error);
	else if (options.on && !g_opener)
	{
		g_opener = xr_new<Opener>();
		g_opener->options = options;
		Device.seqAppStart.Add(g_opener);
	}
}
} // namespace coop_console_port
