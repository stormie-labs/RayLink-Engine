// Text rules shared by both session modes. The sender limits chat length before
// transmission. Receivers clean untrusted lines before displaying or relaying them.
#pragma once

#include <cstddef>
#include <string>

namespace coop::session_text
{
inline void utf8_truncate(std::string& s, std::size_t max_bytes)
{
	if (s.size() <= max_bytes)
		return;
	std::size_t cut = max_bytes;
	while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80)
		--cut;
	s.resize(cut);
}

inline std::string sanitize_nick(const std::string& in, const char* fallback)
{
	constexpr std::size_t kMaxNickBytes = 48;
	std::string s;
	s.reserve(in.size());
	// The proxy writes nicknames unquoted into its INI data. An unmatched quote
	// makes the reader consume the rest of the file.
	for (unsigned char ch : in)
		if (ch >= 0x20 && ch != 0x7F && ch != '"')
			s.push_back(char(ch));
	utf8_truncate(s, kMaxNickBytes);
	return s.empty() ? std::string(fallback) : s;
}

inline void limit_chat(std::string& text)
{
	constexpr std::size_t kMaxChatBytes = 1024;
	utf8_truncate(text, kMaxChatBytes);
}

// Chat and operator log lines must fit on one line. Keep printable bytes,
// including UTF-8, and preserve the separation between words.
inline void clean_line(std::string& s)
{
	std::string out;
	out.reserve(s.size());
	for (unsigned char ch : s)
	{
		if (ch == '\t' || ch == '\n' || ch == '\r')
			out.push_back(' ');
		else if (ch >= 0x20 && ch != 0x7F)
			out.push_back(char(ch));
	}
	s.swap(out);
}

inline bool chat_blank(const std::string& s)
{
	return s.find_first_not_of(' ') == std::string::npos;
}
} // namespace coop::session_text
