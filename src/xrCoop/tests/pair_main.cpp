// M1-B (NET-02): two separate OS processes of the ported xrCoop core talk to each other.
// The host process listens on a fixed 127.0.0.1 port, the client process connects, runs the
// protocol-37 handshake, exchanges application messages both ways (Chat, PlayerState,
// TimeRequest client->host; Chat, PlayerState, OnlineSetComplete host->client), leaves with a
// graceful Bye and reconnects with the same player key (the host must recognise it).
// One binary, three roles, so the shared logging and payload helpers stay in one place:
//   coop_node_pair host   <port>
//   coop_node_pair client <port>
//   coop_node_pair probe  <port>   (driver readiness check: a real connect + Welcome, then Bye)
// The processes pump their own Session from their own main thread; nothing is shared.
#include "coop_protocol.h"
#include "coop_session.h"
#include "coop_wire.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>

using namespace std::chrono_literals;

// ------------------------------------------------------------------ logging with a timestamp

static std::string timestamp()
{
	timespec ts{};
	clock_gettime(CLOCK_REALTIME, &ts);
	tm tmv{};
	localtime_r(&ts.tv_sec, &tmv);
	char buf[40];
	std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec,
		int(ts.tv_nsec / 1000000));
	return buf;
}

#define LOGF(...)                                                                                  \
	do                                                                                             \
	{                                                                                              \
		std::printf("[%s] ", timestamp().c_str());                                                 \
		std::printf(__VA_ARGS__);                                                                  \
		std::printf("\n");                                                                         \
		std::fflush(stdout);                                                                       \
	} while (0)

static int g_failed = 0;

#define CHECK(cond, name)                                                                          \
	do                                                                                             \
	{                                                                                              \
		if (cond)                                                                                  \
			LOGF("ok   %s", name);                                                                 \
		else                                                                                       \
		{                                                                                          \
			LOGF("FAIL %s (%s:%d)", name, __FILE__, __LINE__);                                     \
			++g_failed;                                                                            \
		}                                                                                          \
	} while (0)

// The Session's own time source: any monotonic ms count, pumped from this process's main loop.
static uint64_t pump_ms_since(const std::chrono::steady_clock::time_point& t0)
{
	return 1 + uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
					   std::chrono::steady_clock::now() - t0)
					   .count());
}

static constexpr const char* kBuildId = "b73-m1b";

// ------------------------------------------------------------------ host process

static int run_host(uint16_t port)
{
	coop::Session s;
	coop::SessionConfig cfg;
	cfg.mode = coop::SessionMode::Coop;
	cfg.max_players = 2;
	cfg.build_id = kBuildId;
	cfg.nick = "host";
	cfg.key = coop::generate_player_key();
	cfg.port = port; // a fixed port from the command line: Session::listen_port() reports the
					 // configured port, an ephemeral 0 would not be discoverable

	std::string err;
	if (!s.host(cfg, &err))
	{
		LOGF("FAIL host() refused: %s", err.c_str());
		return 2;
	}
	LOGF("READY port=%u role=host build=%s", unsigned(s.listen_port()), kBuildId);

	// what the host counts across the whole run (both client visits)
	int joins = 0, leaves = 0, hello_chats = 0, chat_acks_sent = 0;
	int ps_recv = 0, tr_recv = 0, os_sent = 0, ps_replies_sent = 0;
	bool saw_seq1 = false, saw_seq2 = false, same_key_rejoin = false, stop = false;
	std::vector<coop::PlayerKey> joined_keys;

	s.set_log([](const char* line) { LOGF("[session] %s", line); });
	s.on_peer_joined = [&](const coop::PeerInfo& p) {
		++joins;
		for (const auto& k : joined_keys)
			if (k == p.key)
				same_key_rejoin = true;
		joined_keys.push_back(p.key);
		LOGF("peer joined slot=%u nick=%s (visit #%d)", unsigned(p.id), p.nick.c_str(), joins);
	};
	s.on_peer_left = [&](coop::PeerId id, const std::string& reason) {
		++leaves;
		LOGF("peer left slot=%u reason=\"%s\" (leave #%d)", unsigned(id), reason.c_str(), leaves);
	};
	s.on_chat = [&](coop::PeerId from, const std::string& text) {
		LOGF("recv Chat from peer %u: \"%s\"", unsigned(from), text.c_str());
		if (text.rfind("hello-", 0) == 0)
		{
			++hello_chats;
			s.send_chat("host-ack " + text);
			++chat_acks_sent;
		}
		if (text == "m1b-stop")
			stop = true;
	};
	// The movement snapshot: the client sends seq + 3xf32 on the unreliable lane; the host
	// answers with the authority's OnlineSetComplete (HostOnly) on the reliable lane, carrying
	// the received seq as its epoch so the client can match the roundtrip.
	s.on(coop::Msg::PlayerState, [&](coop::PeerId from, coop::Reader& r) {
		const uint32_t seq = r.u32();
		float pos[3] = {0.f, 0.f, 0.f};
		r.vec3(pos);
		if (!r.ok())
		{
			LOGF("FAIL malformed PlayerState payload from peer %u", unsigned(from));
			++g_failed;
			return;
		}
		++ps_recv;
		saw_seq1 = saw_seq1 || seq == 1;
		saw_seq2 = saw_seq2 || seq == 2;
		LOGF("recv PlayerState seq=%u pos=(%.2f, %.2f, %.2f)", unsigned(seq), pos[0], pos[1], pos[2]);
		coop::OnlineSetCompleteMsg os;
		os.epoch = seq;
		os.level = 7;
		os.ids = {11, 22, 33};
		coop::Writer w;
		(void)os.write(w); // always fits: a fixed small message
		s.send(from, coop::Lane::Reliable, coop::Msg::OnlineSetComplete, w);
		++os_sent;
	});
	// A client-only request: u32 minutes; the host answers with a PlayerState of its own.
	s.on(coop::Msg::TimeRequest, [&](coop::PeerId from, coop::Reader& r) {
		const uint32_t minutes = r.u32();
		if (!r.ok())
		{
			LOGF("FAIL malformed TimeRequest payload from peer %u", unsigned(from));
			++g_failed;
			return;
		}
		++tr_recv;
		LOGF("recv TimeRequest minutes=%u from peer %u", unsigned(minutes), unsigned(from));
		coop::Writer w;
		w.u32(1000u + minutes);
		const float pos[3] = {4.f, 5.f, 6.f};
		w.vec3(pos);
		// the reply rides the unreliable lane like a real snapshot; three copies, latest wins
		for (int i = 0; i < 3; ++i)
			s.send(from, coop::Lane::Unreliable, coop::Msg::PlayerState, w);
		++ps_replies_sent;
	});

	const auto t0 = std::chrono::steady_clock::now();
	while (!stop)
	{
		s.update(pump_ms_since(t0));
		if (pump_ms_since(t0) > 60000)
		{
			LOGF("FAIL host timed out waiting for the client scenario");
			++g_failed;
			break;
		}
		std::this_thread::sleep_for(1ms);
	}

	CHECK(joins >= 2, "host: the client joined twice");
	CHECK(leaves >= 2, "host: the client left twice (Bye)");
	CHECK(same_key_rejoin, "host: the reconnect used the same player key (known character)");
	CHECK(hello_chats >= 2, "host: received Chat from both visits");
	CHECK(saw_seq1 && saw_seq2, "host: received PlayerState seq 1 and 2");
	CHECK(tr_recv >= 2, "host: received TimeRequest from both visits");
	CHECK(os_sent >= 2 && ps_replies_sent >= 2 && chat_acks_sent >= 2,
		"host: sent replies of all three kinds");

	s.shutdown("m1b host done");
	LOGF("M1B-RESULT: %s", g_failed ? "FAIL" : "PASS");
	return g_failed ? 1 : 0;
}

// ------------------------------------------------------------------ client process

// One visit: connect (with retries until the host is up and its slot is free), handshake,
// exchange, verify the replies. A fresh Session per attempt; `key` stays the same across
// visits, so the host sees the same character reconnect.
static bool run_client_visit(uint16_t port, int visit, const coop::PlayerKey& key)
{
	const std::string tag = "client#" + std::to_string(visit);
	const uint32_t my_seq = uint32_t(visit);
	const uint32_t want_ps = 1000u + my_seq * 10u; // the host echoes TimeRequest minutes + 1000

	coop::SessionConfig cfg;
	cfg.mode = coop::SessionMode::Coop;
	cfg.max_players = 2;
	cfg.build_id = kBuildId;
	cfg.nick = "client";
	cfg.key = key;
	cfg.connect_timeout_ms = 4000;

	for (int attempt = 1; attempt <= 20; ++attempt)
	{
		coop::Session s;
		s.set_log([](const char* line) { LOGF("[session] %s", line); });

		bool welcomed = false;
		std::string reject, disc;
		coop::WelcomeMsg welcome{};
		int chat_acks = 0;
		uint32_t ps_seq = 0;
		float ps_z = 0.f;
		int os_seen = 0;
		uint32_t os_epoch = 0;
		uint16_t os_level = 0;
		size_t os_ids = 0;

		s.on_welcome = [&](const coop::WelcomeMsg& w) { welcomed = true; welcome = w; };
		s.on_rejected = [&](const coop::RejectMsg& r, const coop::ManifestDiff&) { reject = r.text; };
		s.on_disconnected = [&](const std::string& reason) { disc = reason; };
		s.on_chat = [&](coop::PeerId from, const std::string& text) {
			if (text.rfind("host-ack", 0) == 0)
			{
				++chat_acks;
				LOGF("%s recv Chat ack #%d from peer %u: \"%s\"", tag.c_str(), chat_acks,
					unsigned(from), text.c_str());
			}
		};
		s.on(coop::Msg::PlayerState, [&](coop::PeerId, coop::Reader& r) {
			const uint32_t seq = r.u32();
			float pos[3] = {0.f, 0.f, 0.f};
			r.vec3(pos);
			if (!r.ok())
				return;
			if (seq >= 1000u) // the host's TimeRequest reply, not an echo of my own snapshot
			{
				ps_seq = seq;
				ps_z = pos[2];
				LOGF("%s recv PlayerState reply seq=%u", tag.c_str(), unsigned(seq));
			}
		});
		s.on(coop::Msg::OnlineSetComplete, [&](coop::PeerId, coop::Reader& r) {
			coop::OnlineSetCompleteMsg m;
			if (!m.read(r))
				return;
			if (m.epoch == my_seq)
			{
				++os_seen;
				os_epoch = m.epoch;
				os_level = m.level;
				os_ids = m.ids.size();
				LOGF("%s recv OnlineSetComplete epoch=%u level=%u ids=%zu", tag.c_str(),
					unsigned(m.epoch), unsigned(m.level), m.ids.size());
			}
		});

		std::string err;
		if (!s.connect(cfg, "127.0.0.1", port, &err))
		{
			LOGF("%s attempt %d: connect() refused: %s", tag.c_str(), attempt, err.c_str());
			std::this_thread::sleep_for(150ms);
			continue;
		}

		const auto t0 = std::chrono::steady_clock::now();
		while (!welcomed && reject.empty() && disc.empty() && pump_ms_since(t0) <= 8000)
		{
			s.update(pump_ms_since(t0));
			std::this_thread::sleep_for(1ms);
		}
		if (!welcomed)
		{
			LOGF("%s attempt %d: no Welcome (reject=\"%s\" disc=\"%s\")", tag.c_str(), attempt,
				reject.c_str(), disc.c_str());
			s.shutdown("retry");
			std::this_thread::sleep_for(150ms);
			continue;
		}

		LOGF("%s handshake done: protocol %u Welcome slot=%u mode=%s epoch=%u nick=%s", tag.c_str(),
			unsigned(coop::kProtocolVersion), unsigned(welcome.slot),
			coop::session_mode_name(welcome.mode), unsigned(welcome.world_epoch),
			welcome.host_nick.c_str());
		CHECK(welcome.slot != coop::kInvalidPeer, (tag + ": Welcome gives a slot").c_str());
		CHECK(welcome.mode == coop::SessionMode::Coop,
			(tag + ": Welcome says the session mode").c_str());

		// --- application exchange, client -> host ---
		coop::Writer state;
		state.u32(my_seq);
		const float pos[3] = {float(visit), 1.f, 2.f};
		state.vec3(pos);
		for (int i = 0; i < 3; ++i) // unreliable, sequenced: latest wins
			s.send(coop::kHostPeer, coop::Lane::Unreliable, coop::Msg::PlayerState, state);
		LOGF("%s sent PlayerState seq=%u (unreliable x3)", tag.c_str(), unsigned(my_seq));

		coop::Writer tr;
		tr.u32(my_seq * 10u);
		s.send(coop::kHostPeer, coop::Lane::Reliable, coop::Msg::TimeRequest, tr);
		LOGF("%s sent TimeRequest minutes=%u", tag.c_str(), unsigned(my_seq * 10u));

		s.send_chat("hello-" + std::to_string(visit));
		LOGF("%s sent Chat \"hello-%d\"", tag.c_str(), visit);

		// --- wait for the three host's replies ---
		bool got_all = false;
		const auto t1 = std::chrono::steady_clock::now();
		while (pump_ms_since(t1) <= 8000)
		{
			s.update(pump_ms_since(t1));
			got_all = chat_acks >= 1 && ps_seq == want_ps && os_seen >= 1;
			if (got_all)
				break;
			std::this_thread::sleep_for(1ms);
		}

		CHECK(got_all, (tag + ": received all three reply types (Chat/PlayerState/OnlineSetComplete)")
						   .c_str());
		if (got_all)
		{
			CHECK(ps_seq == want_ps && ps_z == 6.f,
				(tag + ": PlayerState reply roundtrip value").c_str());
			CHECK(os_epoch == my_seq && os_level == 7 && os_ids == 3,
				(tag + ": OnlineSetComplete roundtrip value").c_str());
		}

		if (visit == 2)
		{
			s.send_chat("m1b-stop");
			const auto t2 = std::chrono::steady_clock::now();
			for (int i = 0; i < 50; ++i) // pump briefly so the stop chat flushes before the Bye
			{
				s.update(pump_ms_since(t2));
				std::this_thread::sleep_for(1ms);
			}
		}
		LOGF("%s graceful disconnect (Bye: \"m1b-bye #%d\")", tag.c_str(), visit);
		s.shutdown("m1b-bye");
		return got_all;
	}

	LOGF("%s FAIL: never joined", tag.c_str());
	++g_failed;
	return false;
}

static int run_client(uint16_t port)
{
	const coop::PlayerKey key = coop::generate_player_key(); // the same identity across reconnects

	LOGF("client starts: 127.0.0.1:%u build=%s", unsigned(port), kBuildId);
	const bool first = run_client_visit(port, 1, key);
	LOGF("client: first visit %s, reconnecting with the same key", first ? "done" : "FAILED");
	std::this_thread::sleep_for(300ms); // let the host free the slot
	const bool second = run_client_visit(port, 2, key);
	LOGF("client: reconnect visit %s", second ? "done" : "FAILED");

	CHECK(first, "client: first visit complete");
	CHECK(second, "client: reconnect with the same key complete");
	LOGF("M1B-RESULT: %s", g_failed ? "FAIL" : "PASS");
	return g_failed ? 1 : 0;
}

// ------------------------------------------------------------------ probe (driver readiness)

// A real connect check for the shell driver: full transport connect + protocol-37 Welcome, then
// an immediate graceful Bye. Exit 0 = the host is listening and admits a player.
static int run_probe(uint16_t port)
{
	coop::Session s;
	coop::SessionConfig cfg;
	cfg.mode = coop::SessionMode::Coop;
	cfg.max_players = 2;
	cfg.build_id = kBuildId;
	cfg.nick = "probe";
	cfg.key = coop::generate_player_key();
	cfg.connect_timeout_ms = 2000;

	bool welcomed = false;
	s.on_welcome = [&](const coop::WelcomeMsg&) { welcomed = true; };

	std::string err;
	if (!s.connect(cfg, "127.0.0.1", port, &err))
		return 1;
	const auto t0 = std::chrono::steady_clock::now();
	while (!welcomed && pump_ms_since(t0) <= 4000)
	{
		s.update(pump_ms_since(t0));
		std::this_thread::sleep_for(1ms);
	}
	s.shutdown("probe done");
	return welcomed ? 0 : 1;
}

// ------------------------------------------------------------------

int main(int argc, char** argv)
{
	if (argc < 3)
	{
		std::fprintf(stderr, "usage: %s host|client|probe <port>\n", argv[0]);
		return 2;
	}
	const std::string role = argv[1];
	const int port = std::atoi(argv[2]);
	if (port <= 0 || port > 65535)
	{
		std::fprintf(stderr, "bad port: %s\n", argv[2]);
		return 2;
	}

	if (role == "host")
		return run_host(uint16_t(port));
	if (role == "client")
		return run_client(uint16_t(port));
	if (role == "probe")
		return run_probe(uint16_t(port));

	std::fprintf(stderr, "unknown role: %s\n", role.c_str());
	return 2;
}
