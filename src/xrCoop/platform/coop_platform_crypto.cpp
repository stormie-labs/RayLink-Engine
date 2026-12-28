// Anomaly Coop — the macOS implementation of the platform crypto primitives (SEC-01):
// SecRandomCopyBytes (Security.framework) for random bytes, CommonCrypto CC_SHA256 for the digest.
// The bool contract, the zeroed output on failure and the wiped key block are the b73 ones
// (the BCrypt versions in coop_session.cpp). The SHA-256 context
// itself is wiped on every exit path too (a review fix): it buffers a partial copy of the input
// (the player key), and on an Update failure CC_SHA256_Final is skipped — nothing else would
// clear it.
#include "coop_platform_crypto.h"

#if defined(__APPLE__)

#define __STDC_WANT_LIB_EXT1__ 1
#include <CommonCrypto/CommonDigest.h>
#include <Security/SecRandom.h>
#include <cstring>

namespace coop::platform
{
namespace
{
// The macOS SecureZeroMemory: the wipe the optimizer may not remove. memset_s (C11 Annex K) is
// preferred, but recent Apple SDKs stopped declaring it in <cstring>; when unavailable (or on any
// other platform), fall back to the volatile-store loop, which the compiler is not allowed to elide.
void wipe(void* p, size_t n)
{
#if defined(__STDC_LIB_EXT1__)
	memset_s(p, n, 0, n);
#else
	volatile uint8_t* v = static_cast<volatile uint8_t*>(p);
	while (n-- != 0)
		*v++ = 0;
#endif
	}

	// Wipes the SHA-256 context on scope exit, whatever the result: the context buffers up to 64 bytes
	// of the input (the player key), and on a failed Update CC_SHA256_Final is never called, so an
	// unwiped context would keep a copy of the key on the stack. The optimizer may not elide it —
	// wipe() is the same barrier the key block goes through.
	struct ctx_wipe
	{
		CC_SHA256_CTX* ctx;
		~ctx_wipe() { wipe(ctx, sizeof(CC_SHA256_CTX)); }
	};
} // namespace

bool random_bytes(void* out, size_t size)
{
	// On failure only `false` is promised: SecRandomCopyBytes (like BCryptGenRandom before it) does
	// not guarantee anything about the buffer contents on a refusal.
	return SecRandomCopyBytes(kSecRandomDefault, size, out) == errSecSuccess;
}

bool sha256(const void* data, size_t size, std::array<uint8_t, 32>& out)
{
	// `out` is zeroed independently of everything below: on any failure path the caller must see
	// "no digest" (key_digest_hex), and the context wipe must not depend on it.
	out.fill(0);
	CC_SHA256_CTX ctx;
	ctx_wipe ctx_guard{&ctx};
	if (CC_SHA256_Init(&ctx) != 1)
		return false;
	// CC_SHA256_Update takes the bytes piecewise: the input goes through a stack block, wiped after
	// (it is a key) — the same shape the BCrypt version had with its 64-byte block.
	uint8_t block[64];
	const uint8_t* p = static_cast<const uint8_t*>(data);
	bool ok = true;
	for (size_t left = size; ok && left > 0;)
	{
		const size_t n = left < sizeof(block) ? left : sizeof(block);
		std::memcpy(block, p, n);
		ok = CC_SHA256_Update(&ctx, block, static_cast<CC_LONG>(n)) == 1;
		p += n;
		left -= n;
	}
	wipe(block, sizeof(block));
	if (ok)
		ok = CC_SHA256_Final(out.data(), &ctx) == 1;
	if (!ok)
		out.fill(0);
	return ok;
	// ctx_wipe::~ctx_wipe clears the context here, on every path (success, Update refusal,
	// Final refusal).
}
} // namespace coop::platform

#else // !__APPLE__

// Only macOS is wired for now; Windows keeps its BCrypt code in coop_session.cpp and never builds
// this file (it is not in xrCoop.vcxproj). A new platform fails loudly instead of silently
// returning false and pushing every player onto the deterministic key fallback.
#error "coop_platform_crypto.cpp: no crypto backend for this platform"

#endif // __APPLE__
