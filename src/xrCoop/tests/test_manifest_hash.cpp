// The manifest fingerprint must be platform-stable, and size_hash must
// produce the Windows b73 golden value from the 4 little-endian bytes of a u32 — regardless of
// the host's width of `long`. On the unfixed engine-b73 this test fails: hashing the raw bytes
// of an 8-byte macOS `long` gives a2c114ff60148f85 instead of b345225e3644edb5.
// In the apple port coop_manifest.h compiles on macOS directly (Prebuild::walk is templated on
// the path's character type), so no extraction shim is needed.
#include "coop_manifest.h"
#include "coop_protocol.h"
#include <cassert>
#include <cstdio>

#ifdef NDEBUG
#error Для этих тестов нужны активные assert
#endif

int main()
{
	using namespace coop;
	constexpr uint64_t fp = 0xd6037553f9307447ULL;
	assert(manifest_fingerprint({{"b",2},{"a",1}})==fp);
	assert(manifest_fingerprint({{"a",1},{"b",2}})==fp);
	assert(manifest_fingerprint({{"a",1},{"b",3}})!=fp);
	// FNV-1a 64 от 04 03 02 01 — golden-значение Windows-сборки b73.
	constexpr uint64_t windows = 0xb345225e3644edb5ULL;
	assert(content::size_hash(uint32_t{0x01020304})==windows);
	// Вызов с long (как это делают записи манифеста на b73): в порту сигнатура принимает
	// uint32_t, поэтому long усекается до тех же 4 LE-байт, что хэшировал LLP64-Windows.
	const auto actual = content::size_hash(0x01020304L);
	if (actual != windows)
		std::fprintf(stderr,"size_hash(long), sizeof(long)=%zu: получено %016llx, ожидалось %016llx\n",
		             sizeof(long),(unsigned long long)actual,(unsigned long long)windows);
	assert(actual==windows);
	std::printf("manifest hash: OK (windows golden b345225e3644edb5, sizeof(long)=%zu)\n", sizeof(long));
}
