// Anomaly Coop — private ENet wrapper used by Session (not part of the public API).
// Keeps <enet/enet.h> and the Windows headers out of coop_session.cpp.
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "coop_link_hold.h"
#include "coop_protocol.h"

struct _ENetEvent;
struct _ENetHost;
struct _ENetPeer;
struct _ENetPacket;

namespace coop
{
namespace net
{
using PeerHandle = _ENetPeer*;

// Bytes of Bulk-lane packets that are alive (queued in Session or in ENet, not yet acknowledged).
// A packet holds a shared reference, so the counter outlives the connection that owns it.
// Atomic: ENet may free an acknowledged packet on the keep-alive thread (see Transport::hold).
struct ByteCounter
{
	std::atomic<size_t> bytes{0};
};
using ByteCounterPtr = std::shared_ptr<ByteCounter>;

// Owning, move-only handle of a not yet submitted ENet packet.
class Packet
{
public:
	Packet() noexcept = default;
	Packet(Packet&& o) noexcept : m_p(o.m_p) { o.m_p = nullptr; }
	Packet& operator=(Packet&& o) noexcept;
	Packet(const Packet&) = delete;
	Packet& operator=(const Packet&) = delete;
	~Packet();

	explicit operator bool() const { return m_p != nullptr; }
	size_t size() const;

private:
	friend class Transport;
	_ENetPacket* m_p = nullptr;
};

struct Event
{
	enum class Type : uint8_t
	{
		None,
		Connect,
		Disconnect,
		Receive
	};
	Type type = Type::None;
	PeerHandle peer = nullptr;
	uint8_t channel = 0;
	uint32_t data = 0;
	std::vector<uint8_t> bytes; // Receive: full packet (u16 type + payload)
	// Disconnect: the other side closed the link (its transport's disconnect_now / disconnect_later); false: ENet gave up on a
	// silent link (nothing acknowledged within the peer's silence timeout, set_timeouts) or a connect that was never answered.
	bool goodbye = false;
};

// Thread safety: every call that touches the ENet state of this transport takes its I/O lock, so the owner thread and the
// keep-alive thread never run its host at the same time. ENet hosts share no state, so each transport has a lock of its own; a
// peer is only ever handed to the transport whose host it belongs to. Everything else (events, Session) stays on the owner thread.
class Transport
{
public:
	Transport() = default;
	~Transport() { destroy(); }
	Transport(const Transport&) = delete;
	Transport& operator=(const Transport&) = delete;

	// Server socket on 0.0.0.0:port with room for max_peers simultaneous transport connections.
	bool listen(uint16_t port, uint32_t max_peers, std::string* err);
	// Client socket; starts connecting. Returns the (only) peer or nullptr.
	PeerHandle connect(const std::string& address, uint16_t port, std::string* err);
	void destroy();
	bool active() const { return m_host != nullptr; }

	// Non-blocking (wait_ms == 0) event poll: 1 = event filled, 0 = nothing, -1 = transport error.
	int service(Event& ev, uint32_t wait_ms = 0);
	void flush();

	// Builds [u16 type][a][b] with the right ENet flags for the lane. `counter` (optional) tracks live bytes.
	static Packet make_packet(Lane lane, uint16_t type, const uint8_t* a, size_t na, const uint8_t* b, size_t nb,
		const ByteCounterPtr& counter);
	// Submits the packet. Ownership passes to ENet on success; on failure the packet is destroyed. false = not sent (also for a
	// peer of another transport).
	bool send(PeerHandle peer, Lane lane, Packet&& packet);

	// One packet of `lane` (make_packet) for several peers of this transport, a broadcast's: built once, it goes to each peer
	// as send() would hand it over. ENet counts the peers that still need it and frees it after the last one; the Fanout holds
	// one more reference until it goes.
	class Fanout
	{
	public:
		Fanout(Transport& transport, Lane lane, Packet&& packet);
		~Fanout();
		Fanout(const Fanout&) = delete;
		Fanout& operator=(const Fanout&) = delete;

		explicit operator bool() const { return m_p != nullptr; }
		// false = not sent: no packet, or the peer is not a connected peer of this transport.
		bool send(PeerHandle peer);

	private:
		Transport& m_tp;
		Lane m_lane;
		_ENetPacket* m_p = nullptr;
	};

	struct Traffic
	{
		uint64_t out_bytes = 0, in_bytes = 0;
		uint64_t out_5s = 0, in_5s = 0;
	};
	// ENet payload bytes (including the message type), in the order requested.
	// All peers share the same window, ending on the last completed 250 ms boundary.
	std::vector<Traffic> traffic(const std::vector<PeerHandle>& peers) const;

	// The calls on one peer take a peer of this transport.
	// Silence timeout for the peer; also switches ENet's unreliable-dropping congestion throttle off.
	void set_timeouts(PeerHandle peer, uint32_t timeout_ms);
	// Both close the link with a goodbye: the other side's Disconnect event has `goodbye` set.
	void disconnect_later(PeerHandle peer);
	void disconnect_now(PeerHandle peer);
	void reset(PeerHandle peer);

	void* user(PeerHandle peer) const;
	void set_user(PeerHandle peer, void* p);
	bool outgoing_idle(PeerHandle peer) const; // every queued command was transmitted at least once
	bool all_acked(PeerHandle peer) const; // idle and no reliable command awaiting acknowledgement
	uint32_t rtt_ms(PeerHandle peer) const;
	float packet_loss(PeerHandle peer) const; // 0..1
	// Milliseconds since the peer last acknowledged anything; UINT32_MAX if it never did. ENet pings an idle link
	// every 500 ms, so a live peer stays under a second plus its RTT; a process that is gone or stuck goes silent.
	uint32_t ms_since_receive(PeerHandle peer) const;
	std::string address_of(PeerHandle peer) const; // "ip:port"

	// A helper thread services ENet every millisecond while the owner lives (it called service() within the last
	// 1 s) or while held: acks and pings go out at once, so the RTT is the network's, not the frame times'. Events it
	// takes wait for the owner's next service(), in ENet's order; it never hands out a DISCONNECT (ENet frees the
	// peer's slot then, and the owner must see the goodbye before a newcomer can take the slot).
	// Keep-alive for long blocking work on the owner thread (a level load does not pump the network for tens of
	// seconds): hold(ms) keeps the helper going for `ms` from now (a new call replaces the deadline), hold(0)
	// releases. A process that stops pumping without a hold (stuck on a crash dialog, hung) goes silent 1 s later
	// and its peers drop it after the silence timeout. Safe to call from any thread.
	void hold(uint32_t ms);
	// A crash: the hold is released at once and every later hold() is refused, for the life of this transport (a new
	// listen/connect does not lift it). Atomic with hold() (link_hold::HoldWord): a hold racing with it cannot re-arm.
	// Safe to call from any thread, also mid-crash.
	void seal_hold() { m_hold.seal(); }
	uint64_t keepalive_services() const { return m_ka_services.load(std::memory_order_relaxed); }

	// A stretch in which the owner did not call service() for kOwnerAliveMs or more (a frame or a window message that blocked its
	// thread): from then on only a hold keeps the helper going, and the peers of a process that holds nothing hear nothing of it.
	// Times are steady-clock ms, the clock every process of this machine shares, so that their logs can be laid side by side.
	struct OwnerStall
	{
		uint64_t from_ms = 0; // the owner's last service() before the stretch
		uint32_t ms = 0; // to the service() that ended it; 0 = none
		uint32_t quiet_ms = 0; // its last part, in which neither the owner nor the helper serviced ENet
	};
	// The longest stretch since the last take, then none. Owner thread (service() notes them there).
	OwnerStall take_owner_stall();

private:
	// One slot per ENet peer. CONNECT clears the slot before either thread counts any packets for a new link.
	// The I/O lock protects the rolling buckets and gives the reader a consistent snapshot.
	static constexpr uint64_t kTrafficBucketMs = 250;
	static constexpr size_t kTrafficBuckets = 5000 / kTrafficBucketMs + 1; // five complete seconds and the current bucket
	struct TrafficSlot
	{
		struct Bucket
		{
			uint64_t tick = 0, out_bytes = 0, in_bytes = 0;
		};
		std::atomic<uint64_t> out_bytes{0}, in_bytes{0};
		std::array<Bucket, kTrafficBuckets> buckets{};
	};
	using IoLock = std::lock_guard<std::mutex>;
	// Under the I/O lock.
	bool owns(PeerHandle peer) const;
	bool submit(PeerHandle peer, Lane lane, _ENetPacket* packet);
	void count_traffic(PeerHandle peer, uint64_t out, uint64_t in);
	void count_traffic_event(const _ENetEvent& event);

	void keepalive_start();
	void keepalive_stop();
	void keepalive_loop();
	// Owner thread: service() came at `now`, the one before at `last`.
	void note_owner_stall(uint64_t last, uint64_t now);

	mutable std::mutex m_io; // the I/O lock: this transport's ENet host, its traffic slots and the inbox
	_ENetHost* m_host = nullptr;
	std::unique_ptr<TrafficSlot[]> m_traffic;
	bool m_enet_ref = false;

	std::thread m_ka_thread;
	std::mutex m_ka_mutex; // guards m_ka_stop for the condition variable
	std::condition_variable m_ka_cv;
	bool m_ka_stop = false;
	std::atomic<uint64_t> m_last_service_ms{0}; // steady clock of the owner's last service()
	// Events the helper took out of ENet, in ENet's order (the helper pumps between the owner's frames).
	// `link` is the peer's ENet connectID then: a packet of a link the owner has since reset is not handed out.
	// Guarded by the I/O lock.
	struct Taken
	{
		Event ev;
		uint32_t link = 0;
	};
	std::deque<Taken> m_inbox;
	link_hold::HoldWord m_hold; // steady clock deadline; released; or sealed by a crash
	std::atomic<uint64_t> m_ka_services{0};
	std::atomic<uint64_t> m_ka_last_ms{0}; // steady clock of the helper's last service
	OwnerStall m_stall; // owner thread only
};
} // namespace net
} // namespace coop
