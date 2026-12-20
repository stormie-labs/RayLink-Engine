// M1 smoke test of the ported coop core (macOS, no graphics): the platform crypto (SEC-01), the
// wire roundtrips, the manifest fingerprint (NET-01) and a real host + client Session over the
// ENet loopback (NET-01 / transport). Run standalone: cmake --build build/coop-core --target coop_smoke.
#include "coop_hash.h"
#include "coop_manifest.h"
#include "coop_protocol.h"
#include "coop_session.h"
#include "coop_wire.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

static int g_failed = 0;

#define CHECK(cond, name)                                    \
	do                                                       \
	{                                                        \
		if (cond)                                            \
			std::printf("ok   %s\n", name);                  \
		else                                                 \
		{                                                    \
			std::printf("FAIL %s (%s:%d)\n", name, __FILE__, __LINE__); \
			++g_failed;                                      \
		}                                                    \
	} while (0)

static void test_crypto()
{
	// SEC-01: SHA-256 must match the standard vector (the BCrypt one is byte-identical, so the save
	// digests do not change).
	coop::Sha256 d;
	const bool hashed = coop::sha256("abc", 3, d);
	CHECK(hashed, "sha256 succeeds");
	const std::string hex = coop::to_hex(d.data(), d.size());
	CHECK(hex == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "sha256(\"abc\") vector");

	// A failure leaves zeros: the all-zero digest reads as "no digest".
	coop::Sha256 zero{};
	CHECK(coop::sha256(nullptr, 0, zero) && zero != d, "sha256 accepts empty input");

	// SEC-01: random_bytes through generate_player_key; two keys differ, digests are 64 hex digits.
	const coop::PlayerKey k1 = coop::generate_player_key();
	const coop::PlayerKey k2 = coop::generate_player_key();
	CHECK(k1 != k2, "generate_player_key returns distinct keys");
	coop::PlayerKey all_zero{};
	CHECK(k1 != all_zero, "player key is not all zero (SecRandomCopyBytes path)");
	std::string digest;
	CHECK(coop::key_digest_hex(k1, digest) && digest.size() == coop::kKeyDigestHexDigits, "key_digest_hex");
}

static void test_wire()
{
	// HelloMsg: write -> read -> compare, field by field.
	coop::HelloMsg out;
	out.build_id = "b73-smoke";
	out.content_fp = 0x1234567890ABCDEFull;
	for (size_t i = 0; i < out.key.size(); ++i)
		out.key[i] = static_cast<uint8_t>(i * 17 + 1);
	out.nick = "tester";
	out.role = coop::kHelloRolePlayer;

	coop::Writer w;
	out.write(w);
	CHECK(w.size() > 0, "HelloMsg writes");

	coop::HelloMsg in;
	coop::Reader r(w.ptr(), w.size());
	CHECK(in.read(r), "HelloMsg reads back");
	CHECK(in.build_id == out.build_id && in.nick == out.nick && in.key == out.key &&
			  in.content_fp == out.content_fp && in.protocol == coop::kProtocolVersion &&
			  in.role == out.role,
		"HelloMsg roundtrip matches");

	// OnlineSetCompleteMsg: a second message type, both directions.
	coop::OnlineSetCompleteMsg so;
	so.epoch = 7;
	so.level = 3;
	so.ids = {10, 20, 30};
	coop::Writer w2;
	CHECK(so.write(w2), "OnlineSetCompleteMsg writes");
	coop::OnlineSetCompleteMsg si;
	coop::Reader r2(w2.ptr(), w2.size());
	CHECK(si.read(r2) && si.epoch == so.epoch && si.level == so.level && si.ids == so.ids,
		"OnlineSetCompleteMsg roundtrip");

	// NET-01: size_hash must equal FNV-1a 64 over exactly 4 little-endian bytes — the bytes the
	// b73 Windows build hashed (raw bytes of a 32-bit long), whatever sizeof(long) is here.
	const uint32_t v = 0xA1B2C3D4u;
	const uint8_t le[4] = {0xD4, 0xC3, 0xB2, 0xA1};
	CHECK(coop::content::size_hash(v) == coop::fnv1a64(le, sizeof(le)), "size_hash is the fixed LE u32 form");
	CHECK(coop::content::size_hash(uint32_t(12345)) == coop::content::size_hash(uint32_t(12345)),
		"size_hash deterministic");
}

static void test_manifest_fingerprint()
{
	// The fingerprint is order-independent and stable, and NET-01's size_hash feeds it.
	coop::Manifest a = {{"gamedata\\config\\system.ltx", 111}, {"gamedata\\scripts\\test.script", 222}};
	coop::Manifest b = {{"gamedata\\scripts\\test.script", 222}, {"gamedata\\config\\system.ltx", 111}};
	CHECK(coop::manifest_fingerprint(a) == coop::manifest_fingerprint(b), "manifest fingerprint is order-independent");

	coop::Manifest c = a;
	c[0].hash = 999;
	CHECK(coop::manifest_fingerprint(a) != coop::manifest_fingerprint(c), "fingerprint sees a hash change");

	// write -> read roundtrip of the whole manifest.
	coop::Writer w;
	coop::write_manifest(w, a);
	coop::Manifest back;
	coop::Reader r(w.ptr(), w.size());
	CHECK(coop::read_manifest(r, back) && back.size() == a.size() && back[0].path == a[0].path &&
			  back[0].hash == a[0].hash && back[1].hash == a[1].hash,
		"manifest wire roundtrip");
}

static void test_session_loopback()
{
	// A real host and a real client on 127.0.0.1 over the ENet unix backend: the transport, the
	// handshake (Hello/Welcome, protocol 37) and the guarded-call contract all come alive here.
	uint64_t now = 1;

	coop::Session h;
	coop::SessionConfig hcfg;
	hcfg.mode = coop::SessionMode::Coop;
	hcfg.max_players = 2;
	hcfg.build_id = "b73-smoke";
	hcfg.nick = "host";
	hcfg.key = coop::generate_player_key();
	hcfg.port = 0; // Session::listen_port() reports the configured port, not the bound one: pick one ourselves
	std::string err;
	bool hosting = false;
	for (uint16_t p = 44100; p < 44200 && !hosting; ++p)
	{
		hcfg.port = p;
		hosting = h.host(hcfg, &err);
	}
	CHECK(hosting, "host() starts listening");
	CHECK(h.role() == coop::Role::Host && h.listen_port() != 0, "host session is listening");

	coop::Session client;
	coop::SessionConfig ccfg;
	ccfg.mode = coop::SessionMode::Coop;
	ccfg.max_players = 2;
	ccfg.build_id = hcfg.build_id;
	ccfg.nick = "client";
	ccfg.key = coop::generate_player_key();
	ccfg.connect_timeout_ms = 5000;
	bool welcomed = false;
	coop::WelcomeMsg welcome{};
	client.on_welcome = [&](const coop::WelcomeMsg& w) {
		welcomed = true;
		welcome = w;
	};
	std::string disconnect_reason;
	client.on_disconnected = [&](const std::string& reason) { disconnect_reason = reason; };
	std::string rejected;
	client.on_rejected = [&](const coop::RejectMsg& r, const coop::ManifestDiff&) { rejected = r.text; };

	CHECK(client.connect(ccfg, "127.0.0.1", h.listen_port(), &err), "client() starts connecting");

	// Pump both until the Welcome or the deadline. now_ms is the session's time: real wall time.
	const auto t0 = std::chrono::steady_clock::now();
	while (!welcomed && rejected.empty() && disconnect_reason.empty())
	{
		const uint64_t ms = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - t0).count());
		if (ms > 6000)
			break;
		h.update(now + ms);
		client.update(now + ms);
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	CHECK(welcomed, "client is welcomed by the host");
	CHECK(rejected.empty() && disconnect_reason.empty(), "no reject and no disconnect");
	CHECK(client.role() == coop::Role::Client && client.is_active(), "client session is joined");
	CHECK(welcome.slot != coop::kInvalidPeer, "Welcome gives a slot");
	CHECK(welcome.mode == coop::SessionMode::Coop, "Welcome says the session mode");
	CHECK(h.joined_count() == 1, "host sees one joined client");

	client.shutdown("smoke done");
	h.shutdown("smoke done");
}

int main()
{
	test_crypto();
	test_wire();
	test_manifest_fingerprint();
	test_session_loopback();
	if (g_failed)
	{
		std::printf("\n%d check(s) FAILED\n", g_failed);
		return 1;
	}
	std::printf("\nall smoke checks passed\n");
	return 0;
}
