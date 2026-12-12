// Anomaly Coop — the local console port (xrEngine/coop/coop_console_port.cpp): a tool on the same PC (a stand script, an agent)
// sends console lines over TCP and the game's main thread runs them as typed ones.
//   - parse_options  -console_port [port] on the command line; without the key there is no port at all;
//   - kListenAddress the port listens on the loopback address and nowhere else: no setting opens it to the network;
//   - LineSplitter   bytes from the socket into whole lines: a line too long or with a control byte is refused whole;
//   - Queue          the lines between the port's thread and the main thread, bounded; a line it cannot take is refused;
//   - token_text, token_path  the port's token, made anew at every start, and its file beside the process's log;
//   - looks_like_http a line of an HTTP request (a web page sending to the loopback address);
//   - Talk           one connection: the token first, then lines; no token, HTTP, a reply not taken or the port stopping
//                    ends it.
// Every refusal is answered on the socket (reply_of): nothing is dropped silently, nothing runs in part.
// Pure C++17, header-only, no engine dependencies: used by the engine and by the unit-test exe (tests/test_console_port_rules.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

#include "coop_text.h"

namespace coop
{
namespace console_port
{
constexpr const char* kKey = "-console_port";
constexpr uint16_t kDefaultPort = 47390;
constexpr uint16_t kMinPort = 1024; // below it a port needs rights the game does not have
constexpr uint32_t kListenAddress = 0x7f000001u; // 127.0.0.1, host byte order
constexpr size_t kMaxLine = 1024; // the console's own line is no longer than that in practice
constexpr size_t kMaxQueued = 64; // lines waiting for the main thread
constexpr size_t kTokenBytes = 16; // random bytes of the token
constexpr size_t kTokenSize = kTokenBytes * 2 + 1; // its text: lower-case hex and the terminator
constexpr const char* kTokenExt = ".console_port_token";
constexpr uint64_t kTokenWaitMs = 5000; // a connection without the token holds the port's one place this long at most

struct Options
{
	bool on = false;
	uint16_t port = kDefaultPort;
};

// `params`: the lower-cased command line (Core.Params). The key alone takes kDefaultPort, a number after it that port. A value that
// is no port in [kMinPort, 65535] leaves the port off: `error` says why and the caller logs it. A word after the key that does
// not start with a digit is the next key.
inline bool parse_options(const char* params, Options& out, const char*& error)
{
	out = Options();
	error = nullptr;
	const char* p = params ? ascii::find_key(params, kKey) : nullptr;
	if (!p)
		return true;
	while (ascii::space_or_tab(*p))
		++p;
	if (!ascii::digit(*p))
	{
		out.on = true;
		return true;
	}
	const char* end = p;
	while (*end && !ascii::space_or_tab(*end))
		++end;
	uint64_t port = 0;
	if (!ascii::parse_decimal(std::string_view(p, size_t(end - p)), 65535, port, 5, false) || port < kMinPort)
	{
		error = "-console_port takes a port number from 1024 to 65535";
		return false;
	}
	out.on = true;
	out.port = uint16_t(port);
	return true;
}

enum class Refusal : uint8_t
{
	TooLong,
	ControlByte,
	QueueFull,
};

inline const char* reply_of(Refusal why)
{
	switch (why)
	{
	case Refusal::TooLong: return "! refused: the line is too long\n";
	case Refusal::ControlByte: return "! refused: the line has a control byte\n";
	case Refusal::QueueFull: return "! refused: busy, the game has not run the lines before it yet\n";
	}
	return "! refused\n";
}

// Lines end at LF; a CR before it and blanks around the text are dropped, an empty line is skipped. A tab inside is a blank.
// Any other byte below 0x20 or 0x7f refuses the line. A line past kMaxLine is refused once, at its end; its bytes are not kept.
class LineSplitter
{
public:
	template <class Line, class Refuse> void feed(const char* data, size_t n, Line&& line, Refuse&& refuse)
	{
		for (size_t i = 0; i < n; ++i)
		{
			const char c = data[i];
			if (c == '\n')
			{
				finish(line, refuse);
				continue;
			}
			if (m_long)
				continue;
			if (m_part.size() == kMaxLine + 1) // CR may still come: the limit counts the text without it
			{
				m_long = true;
				m_part.clear();
				continue;
			}
			m_part.push_back(c);
		}
	}

	void reset()
	{
		m_part.clear();
		m_long = false;
	}

private:
	template <class Line, class Refuse> void finish(Line& line, Refuse& refuse)
	{
		if (!m_part.empty() && m_part.back() == '\r')
			m_part.pop_back();
		const bool too_long = m_long || m_part.size() > kMaxLine;
		bool control = false;
		for (char& c : m_part)
		{
			if (c == '\t')
				c = ' ';
			else if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f)
				control = true;
		}
		std::string_view text(m_part);
		while (!text.empty() && text.front() == ' ')
			text.remove_prefix(1);
		while (!text.empty() && text.back() == ' ')
			text.remove_suffix(1);
		if (too_long)
			refuse(Refusal::TooLong);
		else if (control)
			refuse(Refusal::ControlByte);
		else if (!text.empty())
			line(text);
		reset();
	}

	std::string m_part;
	bool m_long = false;
};

// Not locked: its owner holds one lock around push and take.
class Queue
{
public:
	bool push(std::string_view line)
	{
		if (m_lines.size() >= kMaxQueued)
		{
			++m_refused;
			return false;
		}
		m_lines.emplace_back(line);
		return true;
	}

	// Moves every waiting line into `out` (appended) in the order they came.
	void take(std::vector<std::string>& out)
	{
		for (std::string& s : m_lines)
			out.push_back(std::move(s));
		m_lines.clear();
	}

	uint32_t refused() const { return m_refused; }

private:
	std::deque<std::string> m_lines;
	uint32_t m_refused = 0;
};
// The token as text: two lower-case hex digits a byte.
inline void token_text(const uint8_t (&bytes)[kTokenBytes], char (&out)[kTokenSize])
{
	static const char kHex[] = "0123456789abcdef";
	for (size_t i = 0; i < kTokenBytes; ++i)
	{
		out[2 * i] = kHex[bytes[i] >> 4];
		out[2 * i + 1] = kHex[bytes[i] & 15];
	}
	out[kTokenSize - 1] = '\0';
}

// The token's file: the log's path with kTokenExt for its extension. False: no log path yet, or `out` is too small.
inline bool token_path(const char* log_path, char* out, size_t size)
{
	if (!log_path || !*log_path)
		return false;
	const char* name = log_path;
	for (const char* p = log_path; *p; ++p)
		if (*p == '\\' || *p == '/')
			name = p + 1;
	const char* dot = std::strrchr(name, '.');
	const size_t stem = dot ? size_t(dot - log_path) : std::strlen(log_path);
	const int n = std::snprintf(out, size, "%.*s%s", int(stem), log_path, kTokenExt);
	return n > 0 && size_t(n) < size;
}

// A line of an HTTP request: a request line (a method and a space, or HTTP/<digit> as its last word) or a header ("Name:" as
// its first word). No console command looks like that; a browser's request to the loopback address does from its first line.
inline bool looks_like_http(std::string_view line)
{
	static const char* const kMethods[] = {"GET ", "HEAD ", "POST ", "PUT ", "DELETE ", "CONNECT ", "OPTIONS ", "TRACE ",
		"PATCH ", "PRI "};
	for (const char* method : kMethods)
		if (line.substr(0, std::strlen(method)) == method)
			return true;
	const size_t last = line.rfind(' ');
	if (last != std::string_view::npos)
	{
		const std::string_view word = line.substr(last + 1);
		if (word.size() > 5 && word.substr(0, 5) == "HTTP/" && ascii::digit(word[5]))
			return true;
	}
	size_t i = 0;
	while (i < line.size() && (ascii::name_char(line[i]) && line[i] != '.' && line[i] != '_'))
		++i;
	return i > 0 && i < line.size() && line[i] == ':' && (i + 1 == line.size() || ascii::space_or_tab(line[i + 1]));
}

// Why a connection was closed; the reply says so before the close.
enum class Close : uint8_t
{
	NoToken,
	TokenLate,
	Http,
};

inline const char* reply_of(Close why)
{
	switch (why)
	{
	case Close::NoToken: return "! closed: the first line must be the port's token (the file beside the game's log)\n";
	case Close::TokenLate: return "! closed: no token\n";
	case Close::Http: return "! closed: this port takes console lines, not HTTP\n";
	}
	return "! closed\n";
}

// One connection of the port. Its first line must be the token (answered "ok", never run); until then any other line, or one
// refused by its form, closes it. A line that looks like HTTP closes it at any time. After the token every line is queued
// (push) or refused with a reply, as before. The port stopping (stopping) and the first reply the tool does not take (send
// false) end it at once: the lines after it are not run. An empty token lets nobody in. Without the token kTokenWaitMs after
// the connection came (waiting), it is closed: the port has one place.
class Talk
{
public:
	// started_ms: when the connection came, on any monotonic ms clock (waiting reads the same one).
	explicit Talk(std::string_view token, uint64_t started_ms = 0) : m_token(token), m_started_ms(started_ms) {}

	bool open() const { return m_open; }

	// Asked while the connection is quiet, and after each read. False: close it now (the token is late, or it is closed).
	template <class Send> bool waiting(uint64_t now_ms, Send&& send)
	{
		if (!m_closed && !m_open && now_ms >= m_started_ms && now_ms - m_started_ms >= kTokenWaitMs)
			close(send, Close::TokenLate);
		return !m_closed;
	}

	// push(line) -> bool queued, send(text) -> bool sent, stopping() -> bool. False: close the connection now.
	template <class Push, class Send, class Stopping> bool feed(const char* data, size_t n, Push&& push, Send&& send,
		Stopping&& stopping)
	{
		m_split.feed(data, n,
			[&](std::string_view line) {
				if (m_closed)
					return;
				if (stopping())
				{
					m_closed = true;
					return;
				}
				if (looks_like_http(line))
					return close(send, Close::Http);
				if (!m_open)
				{
					if (!same(line, m_token))
						return close(send, Close::NoToken);
					m_open = true;
					m_closed = !send("ok\n");
					return;
				}
				const bool queued = push(line);
				m_closed = !send(queued ? "ok\n" : reply_of(Refusal::QueueFull));
			},
			[&](Refusal why) {
				if (m_closed)
					return;
				if (!m_open)
					return close(send, Close::NoToken);
				m_closed = !send(reply_of(why));
			});
		return !m_closed;
	}

private:
	template <class Send> void close(Send& send, Close why)
	{
		send(reply_of(why));
		m_closed = true;
	}

	// Every byte compared, whatever the first difference: the time says nothing of how much of the token was right.
	static bool same(std::string_view a, const std::string& token)
	{
		if (token.empty() || a.size() != token.size())
			return false;
		unsigned char diff = 0;
		for (size_t i = 0; i < a.size(); ++i)
			diff |= static_cast<unsigned char>(a[i] ^ token[i]);
		return diff == 0;
	}

	std::string m_token;
	uint64_t m_started_ms = 0;
	LineSplitter m_split;
	bool m_open = false;
	bool m_closed = false;
};
} // namespace console_port
} // namespace coop
