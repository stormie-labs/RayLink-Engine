// The relay of the voice: the process that leads the speaker's level checks his frame, decides how far his voice carries (by its
// loudness), who hears it through the air and who through a radio, and keeps the radios of its players (the set in their hands,
// its frequency, the hops of an emission or a psi storm). A walkie frame goes to the other levels of the world through the mode.
#include "stdafx.h"
#include "coop_voice.h"
#include "coop_voice_parts.h"
#include "xrCoop/coop_lua_errors.h"
#include "xrCoop/coop_mode.h"
#include "coop_manager.h"
#include "coop_net.h"
#include "coop_world.h"
#include "CustomZone.h"
#include "Level.h"
#include "xrServer_Objects_ALife_Items.h"
#include <algorithm>
#include <map>
#include <string>

namespace coop
{
namespace voice
{
namespace
{
using voice_radio::Kind;
struct Tuned
{
	voice_radio::Tuning tuning; // as the player said it last
	Kind kind = Kind::None; // what the decider found of it at his last word
	float rf_limit = 0.f;
	u16 held = kNoId; // the last set the decider found in his inventory
	bool holds = false; // the set of `tuning` is still his working radio, as the check of relay frame `checked` found
	u32 checked = 0;
	voice_radio::HopState hop;
	u64 seen = 0; // his last word
	u64 sample_due = 0; // the next look for electric anomalies around him
	u8 interference = 0;
};
// What the voice's own sections say of an item section: [coop_voice_radios] its kind (1: an Rf set, 2: a walkie),
// [coop_voice_rf_min] / [coop_voice_rf_max] the frequencies it takes, power_critical the battery an Rf set needs.
struct RadioSection
{
	Kind kind = Kind::None;
	int lowest = int(voice_radio::kMinFrequency), highest = int(voice_radio::kMaxFrequency);
	float power_critical = 0.f, rf_base = 0.f;
};
// What the decider finds of the set a player names. Gone (of the set it found his before) and Discharged come in honest play: the
// set just left his inventory, its battery ran down while he spoke. The rest only from a client that names what he has not.
enum class Holding : u8
{
	Radio,
	Gone,
	Discharged,
	NotRadio,
	OffBand
};
// The section cache holds this many sections; past it a section is read each time (counted). A client names items, so a lying one
// could name many sections.
constexpr size_t kMaxSections = 128;

std::map<PeerId, Tuned> g_tuned; // the radios of the players of this level, by peer
std::map<PeerId, float> g_envelope; // the loudness of each speaker, smoothed (voice_radio::smooth)
voice_radio::Event g_event = voice_radio::Event::None;
// The sections read, by name. Its inputs (system.ltx and the voice's sections) do not change in a process; it is forgotten with the
// world all the same (relay_forget_world).
std::map<std::string, RadioSection, std::less<>> g_sections;
RadioSection g_section_past_room;
u32 g_relay_frame = 1; // the relay's frames: a set is checked once a frame (Tuned::checked)
Fanout g_fanout; // the listeners of the frame in hand by route; its room is kept
Writer g_audio_out, g_walkie_out, g_sync_out; // the packets in hand: cleared, their buffers kept
Drops g_relay;
u64 g_radio_refused = 0, g_radio_declined = 0, g_radio_stale = 0, g_radio_malformed = 0, g_walkie_up = 0, g_walkie_in = 0,
	g_walkie_refused = 0;
// The relay's own work, for a measure of its cost (coop_status): the sets looked up, the sections read from the ini, the listeners
// a frame had no room for.
u64 g_set_checks = 0, g_section_reads = 0, g_sections_past_room = 0, g_fanout_full = 0;
lua_errors::LogBudget g_trust_log{3}, g_decline_log{3};
xr_vector<CObject*> g_nearby_zones;

bool plays_here(PeerId from)
{
	if (mode().where(from) != Where::Here)
	{
		return false;
	}
	const PeerInfo* sender = mgr().session().peer(from);
	const bool own = from == mgr().self() && mode().actor_is_player();
	return own || (sender && sender->plays && sender->state == PeerState::Joined);
}
// The voice's sections of an item section, read from the ini the first time it is asked of (no item section is patched).
const RadioSection& section_of(LPCSTR name)
{
	const auto known = g_sections.find(name);
	if (known != g_sections.end())
	{
		return known->second;
	}
	++g_section_reads;
	RadioSection s;
	const int kind = READ_IF_EXISTS(pSettings, r_s32, "coop_voice_radios", name, 0);
	if (kind == int(Kind::Rf) || kind == int(Kind::Walkie))
	{
		s.kind = Kind(kind);
		s.lowest = READ_IF_EXISTS(pSettings, r_s32, "coop_voice_rf_min", name, int(voice_radio::kMinFrequency));
		s.highest = READ_IF_EXISTS(pSettings, r_s32, "coop_voice_rf_max", name, int(voice_radio::kMaxFrequency));
		if (s.kind == Kind::Rf)
		{
			s.rf_base = READ_IF_EXISTS(pSettings, r_float, "coop_voice_rf_base", name, 0.f);
			s.power_critical = READ_IF_EXISTS(pSettings, r_float, name, "power_critical", 0.f);
		}
	}
	if (g_sections.size() >= kMaxSections)
	{
		++g_sections_past_room;
		g_section_past_room = s;
		return g_section_past_room;
	}
	return g_sections.emplace(name, s).first->second;
}
// Only the decider reads installed upgrades. The client never supplies the range.
float receiver_range(const CSE_ALifeInventoryItem& detector, float base)
{
	if (base <= 0.f)
	{
		return 0.f;
	}
	static const shared_str antenna("up_firsta_coop_rf");
	static const shared_str amplifier("up_firstc_coop_rf");
	static const shared_str calibrated("up_firste_coop_rf");
	const auto& upgrades = detector.m_upgrades;
	if (std::find(upgrades.begin(), upgrades.end(), calibrated) != upgrades.end())
	{
		return 300.f;
	}
	if (std::find(upgrades.begin(), upgrades.end(), amplifier) != upgrades.end())
	{
		return 230.f;
	}
	return std::find(upgrades.begin(), upgrades.end(), antenna) != upgrades.end() ? 160.f : base;
}
// The set of a tuning, as `owner` (host numbering) holds it. The decider checks that it lies in his inventory: which slot it is
// in it does not know in either mode (the co-op host's and the map server's character of a player fill their slots by
// themselves, and the layout of his things is his own report, coop_gear.h), so the slot stays the player's word.
Holding holding(u16 owner, const voice_radio::Tuning& tuning, Kind& kind, float& rf_limit)
{
	rf_limit = 0.f;
	kind = Kind::None;
	++g_set_checks;
	const CSE_Abstract* item = owner == kNoId ? nullptr : world::server_entity(tuning.device);
	if (!item || item->ID_Parent != owner)
	{
		return Holding::Gone;
	}
	const RadioSection& s = section_of(item->s_name.c_str());
	const auto* set = s.kind == Kind::Rf ? smart_cast<const CSE_ALifeInventoryItem*>(item) : nullptr;
	if (s.kind == Kind::None || (s.kind == Kind::Rf && !set))
	{
		return Holding::NotRadio;
	}
	if (int(tuning.frequency) < s.lowest || int(tuning.frequency) > s.highest)
	{
		return Holding::OffBand;
	}
	if (s.kind == Kind::Rf && set->m_fCondition < s.power_critical)
	{
		return Holding::Discharged;
	}
	rf_limit = set ? receiver_range(*set, s.rf_base) : 0.f;
	kind = s.kind;
	return Holding::Radio;
}
// The electric anomalies around a point take a part of a radio's signal; one in its blowout more.
u8 interference_at(const Fvector& point)
{
	const float range = settings().electro_range;
	Level().ObjectSpace.GetNearest(g_nearby_zones, point, range, nullptr);
	float quality = 1.f;
	for (CObject* object : g_nearby_zones)
	{
		auto* zone = smart_cast<CCustomZone*>(object);
		if (!zone || !zone->IsEnabled() || zone->GetHitType() != ALife::eHitTypeShock)
		{
			continue;
		}
		const float pulse = zone->ZoneState() == CCustomZone::eZoneStateBlowout ? 1.3f : 1.f;
		quality *= 1.f - std::min(1.f, voice_radio::electro(point.distance_to(zone->Position()), range) * pulse);
	}
	g_nearby_zones.clear();
	return voice_radio::quantize(1.f - quality);
}
// The radio of `peer` at this moment: none when he said nothing for kStateLifeMs or the set is no working radio of his now.
voice_radio::Radio radio_of(PeerId peer, const Fvector* pos, u64 now)
{
	auto it = g_tuned.find(peer);
	if (it == g_tuned.end() || it->second.kind == Kind::None || now - it->second.seen > voice_radio::kStateLifeMs)
	{
		return {};
	}
	Tuned& t = it->second;
	if (t.checked != g_relay_frame) // once a frame: between two frames the set may leave him or its battery run down
	{
		Kind kind = Kind::None;
		t.holds = holding(character_of(peer), t.tuning, kind, t.rf_limit) == Holding::Radio && kind == t.kind;
		t.checked = g_relay_frame;
	}
	if (!t.holds)
	{
		return {};
	}
	if (pos && now >= t.sample_due)
	{
		t.interference = interference_at(*pos);
		t.sample_due = now + settings().interference_sample_ms;
	}
	return {t.kind, t.hop.effective_frequency, t.hop.routing_revision, voice_radio::combine_interference(t.interference, t.hop.event), t.rf_limit};
}
void send_sync(PeerId peer, const Tuned& t)
{
	voice_radio::TuningSync sync;
	if (t.kind != Kind::None)
	{
		sync.device = t.tuning.device;
		sync.tuned_frequency = t.hop.tuned_frequency;
		sync.effective_frequency = t.hop.effective_frequency;
	}
	sync.intent_revision = t.tuning.revision;
	sync.routing_revision = t.hop.routing_revision;
	sync.event_epoch = t.hop.event_epoch;
	sync.event = t.hop.event;
	g_sync_out.clear();
	sync.write(g_sync_out);
	mode().deliver_filtered(Msg::VoiceRadioSync, g_sync_out, Lane::Reliable, kInvalidPeer, [peer](PeerId to) { return to == peer; });
}
u32 hop_seed(PeerId peer, u64 now)
{
	return u32(now * 2654435761ull) ^ (u32(peer) * 40503u) ^ 0x9E3779B9u;
}
void add_listener(const Route& route, PeerId to)
{
	if (!g_fanout.add(route, to))
	{
		++g_fanout_full;
	}
}
// The frame to the listeners of g_fanout, one delivery of the mode per route: it is written once, each next route rewrites only
// its own bytes.
void deliver_fanout(Audio& audio)
{
	for (size_t i = 0; i < g_fanout.size(); ++i)
	{
		audio.set_route(g_fanout.route(i));
		if (i == 0)
		{
			g_audio_out.clear();
			audio.write(g_audio_out);
		}
		else
		{
			audio.rewrite_route(g_audio_out, 0);
		}
		mode().deliver_filtered(Msg::VoiceAudio, g_audio_out, Lane::Unreliable, kInvalidPeer,
								[i](PeerId to) { return g_fanout.has(i, to); });
	}
}
// The players of this level who may hear: the session's joined players, and this process's own when it plays.
template <class F> void for_each_listener(F fn)
{
	if (mode().actor_is_player())
	{
		fn(mgr().self());
	}
	mgr().session().for_each_joined(
		[&](const PeerInfo& p)
		{
			if (p.plays && p.id != mgr().self() && mode().where(p.id) == Where::Here)
			{
				fn(p.id);
			}
		});
}
Drop relay(PeerId from, Reader& r)
{
	// The relay does not inherit the decider machine's personal enable/mute/device settings.
	if (!mode().leads_level() || !world_up())
	{
		return Drop::NotRelay;
	}
	if (mode().where(from) != Where::Here)
	{
		return Drop::SpeakerAway;
	}
	if (!plays_here(from))
	{
		return Drop::NotPlaying;
	}
	Frame frame;
	if (!frame.read(r))
	{
		return Drop::Malformed;
	}
	if (frame.map != map_stamp())
	{
		return Drop::OtherMap;
	}
	const u16 speaker = character_of(from);
	if (speaker == kNoId)
	{
		return Drop::NoCharacter;
	}
	Fvector source;
	if (!position_of(from, source))
	{
		return Drop::NoPosition;
	}
	const Settings& set = settings();
	const u64 now = mgr().now_ms();
	source.y += set.mouth_height;
	// The reach is the relay's word, from the audio itself: a client cannot claim a shout.
	float& envelope = g_envelope[from];
	envelope = voice_radio::smooth(envelope, float(voice_radio::level(rms_of(frame.audio), set.speech_normal_db, set.speech_floor_db)));
	const u8 speech = u8(std::lround(std::clamp(envelope, 0.f, 255.f)));
	const float reach = set.immersive ? voice_radio::range(speech, set.reach) : set.radius;
	const voice_radio::Radio tx = frame.talk ? radio_of(from, &source, now) : voice_radio::Radio{};
	g_fanout.clear();
	for_each_listener(
		[&](PeerId to)
		{
			Fvector ears;
			if (!position_of(to, ears))
			{
				return;
			}
			const float distance = source.distance_to(ears);
			const voice_radio::Radio rx = to == from ? voice_radio::Radio{} : radio_of(to, &ears, now);
			Route r;
			r.paths = voice_radio::paths(distance, reach, true, tx, rx, set.rf_range);
			if (r.paths & voice_radio::RadioPath)
			{
				r.kind = tx.kind == Kind::Rf || rx.kind == Kind::Rf ? Kind::Rf : Kind::Walkie;
				r.quality = voice_radio::quantize(voice_radio::signal(distance, tx, rx, true, set.rf_range));
				r.frequency = rx.frequency;
				r.revision = rx.revision;
				if (!r.quality)
				{
					r.paths &= ~voice_radio::RadioPath;
					r.kind = Kind::None;
					r.frequency = 0;
					r.revision = 0;
				}
			}
			if ((r.paths & voice_radio::Acoustic) && !set.immersive)
			{
				r.paths |= voice_radio::Legacy;
			}
			if (r.paths & (voice_radio::Acoustic | voice_radio::RadioPath))
			{
				add_listener(r, to);
			}
		});
	if (g_fanout.size())
	{
		Audio base;
		base.speaker = speaker;
		base.pos[0] = source.x;
		base.pos[1] = source.y;
		base.pos[2] = source.z;
		base.reach = u8(std::clamp(std::lround(reach), 1L, 255L));
		base.frame = frame;
		base.frame.talk = 0;
		deliver_fanout(base);
	}
	if (tx.kind == Kind::Walkie)
	{
		Walkie w;
		w.peer = from;
		w.speaker = speaker;
		w.frequency = tx.frequency;
		w.interference = tx.interference;
		w.speech = speech;
		w.sequence = frame.sequence;
		w.audio = frame.audio;
		g_walkie_out.clear();
		w.write(g_walkie_out);
		if (mode().to_other_levels(Msg::VoiceRadioUp, g_walkie_out, Lane::Unreliable))
		{
			++g_walkie_up;
		}
	}
	return Drop::None;
}
// A set the decider does not take (BUG-20). Gone of a set it found his before and Discharged come in honest play: counted and
// logged without the error mark, which would reach the launcher's bug reports as a fault. The rest is a client naming what he has
// not.
void refuse(PeerId from, const voice_radio::Tuning& tuning, Holding why, bool was_his)
{
	if (why == Holding::Discharged || (why == Holding::Gone && was_his))
	{
		++g_radio_declined;
		if (g_decline_log.allow())
		{
			::Msg("[coop-trust] voice_radio_gone: player #%u tunes item %u, which is no working radio of his now (%s; declined, %llu in "
				  "all)",
				  u32(from), u32(tuning.device), why == Holding::Discharged ? "its battery is down" : "it left his inventory",
				  g_radio_declined);
		}
		return;
	}
	++g_radio_refused;
	if (g_trust_log.allow())
	{
		const char* reason = why == Holding::Gone ? "not his" : (why == Holding::NotRadio ? "no radio" : "off its band");
		::Msg("[coop-trust] ! voice_radio_owner: player #%u tunes item %u to %u, which is no radio of his (%s; refused, %llu in all)",
			  u32(from), u32(tuning.device), u32(tuning.frequency), reason, g_radio_refused);
	}
}
} // namespace

const Drops& relay_drops()
{
	return g_relay;
}
void relay_on_frame(PeerId from, Reader& r)
{
	g_relay.add(relay(from, r));
}
// VoiceRadioState: what a player of this level holds. The decider takes it only for a radio of his own (BUG-20), and no word of
// his older than the one it keeps (BUG-8).
void relay_on_radio_state(PeerId from, Reader& r)
{
	if (!mode().leads_level() || !world_up() || !plays_here(from))
	{
		return;
	}
	voice_radio::Tuning tuning;
	if (!tuning.read(r))
	{
		++g_radio_malformed;
		return;
	}
	auto known = g_tuned.find(from);
	if (known != g_tuned.end() && voice_radio::older_revision(tuning.revision, known->second.tuning.revision))
	{
		++g_radio_stale;
		return;
	}
	const u64 now = mgr().now_ms();
	Tuned& t = known != g_tuned.end() ? known->second : g_tuned[from];
	Kind kind = Kind::None;
	const Holding found = tuning.device == kNoId ? Holding::Radio : holding(character_of(from), tuning, kind, t.rf_limit);
	if (found != Holding::Radio)
	{
		refuse(from, tuning, found, t.held == tuning.device);
	}
	if (tuning.device != kNoId && found != Holding::Gone)
	{
		t.held = tuning.device;
	}
	if (t.tuning.device != tuning.device || t.kind != kind) // another set: its frames of before are told apart
	{
		voice_radio::reset_device(t.hop);
		if (kind != Kind::None && g_event != voice_radio::Event::None)
		{
			voice_radio::set_event(t.hop, g_event, now, hop_seed(from, now));
		}
	}
	if (kind != Kind::None)
	{
		voice_radio::set_tuned(t.hop, tuning.frequency);
	}
	t.tuning = tuning;
	t.kind = kind;
	t.holds = kind != Kind::None;
	t.checked = g_relay_frame;
	t.seen = now;
	send_sync(from, t);
}
// VoiceRadioDown: a walkie frame of another level, from the world server; the walkies of this level on that frequency hear it.
void relay_on_radio_down(PeerId from, Reader& r)
{
	Walkie w;
	if (from != kHostPeer || !mode().leads_level() || !world_up() || !w.read(r))
	{
		++g_walkie_refused;
		return;
	}
	++g_walkie_in;
	const u64 now = mgr().now_ms();
	const voice_radio::Radio tx{Kind::Walkie, w.frequency, 1, w.interference};
	g_fanout.clear();
	for_each_listener(
		[&](PeerId to)
		{
			Fvector ears;
			const bool placed = position_of(to, ears);
			const voice_radio::Radio rx = radio_of(to, placed ? &ears : nullptr, now);
			if (rx.kind != Kind::Walkie || rx.frequency != w.frequency)
			{
				return;
			}
			Route route;
			route.paths = voice_radio::RadioPath;
			route.kind = Kind::Walkie;
			route.quality = voice_radio::quantize(voice_radio::signal(0.f, tx, rx, false, settings().rf_range));
			route.frequency = rx.frequency;
			route.revision = rx.revision;
			if (route.quality)
			{
				add_listener(route, to);
			}
		});
	if (g_fanout.size())
	{
		Audio a;
		a.speaker = w.speaker;
		a.frame.map = map_stamp();
		a.frame.sequence = w.sequence;
		a.frame.audio = w.audio;
		deliver_fanout(a);
	}
}
void relay_frame(u64 now)
{
	if (++g_relay_frame == 0)
	{
		g_relay_frame = 1; // 0 is the frame of no check (Tuned::checked)
	}
	if (!mode().leads_level())
	{
		if (!g_tuned.empty() || !g_envelope.empty() || g_event != voice_radio::Event::None || !g_sections.empty())
		{
			relay_forget_world();
		}
		return;
	}
	for (auto it = g_tuned.begin(); it != g_tuned.end();)
	{
		// A player who left the level starts his words again when he is back (his revisions from 1): what he said here goes.
		if (now - it->second.seen > voice_radio::kStateLifeMs || mode().where(it->first) != Where::Here)
		{
			it = g_tuned.erase(it);
			continue;
		}
		if (it->second.kind != Kind::None && voice_radio::advance(it->second.hop, now))
		{
			send_sync(it->first, it->second);
		}
		++it;
	}
}
// The world's emission and psi storm, as the Lua of the level's decider sees them (coop_env.script).
void set_radio_events(bool emission, bool psi_storm)
{
	if (!mode().leads_level())
	{
		return;
	}
	const voice_radio::Event event = voice_radio::strongest_event(emission, psi_storm);
	if (event == g_event)
	{
		return;
	}
	g_event = event;
	const u64 now = mgr().now_ms();
	for (auto& entry : g_tuned)
	{
		if (entry.second.kind != Kind::None && voice_radio::set_event(entry.second.hop, event, now, hop_seed(entry.first, now)))
		{
			send_sync(entry.first, entry.second);
		}
	}
}
void relay_peer_left(PeerId peer)
{
	g_tuned.erase(peer);
	g_envelope.erase(peer);
}
// Everything the relay keeps of the world it leads: the radios of its players, the loudness of each speaker, the event of its level
// and the sections read. A new world (the co-op's level change, a load), the end of leading a level and the session's end forget it
// here (BUG-7); the next words of the players and of the level's Lua bring it back.
void relay_forget_world()
{
	g_tuned.clear();
	g_envelope.clear();
	g_event = voice_radio::Event::None;
	g_sections.clear();
}
void relay_reset()
{
	relay_forget_world();
	g_relay.clear();
	g_radio_refused = g_radio_declined = g_radio_stale = g_radio_malformed = g_walkie_up = g_walkie_in = g_walkie_refused = 0;
	g_set_checks = g_section_reads = g_sections_past_room = g_fanout_full = 0;
	g_trust_log = lua_errors::LogBudget{3};
	g_decline_log = lua_errors::LogBudget{3};
}
void relay_status(char* out, size_t size)
{
	xr_sprintf(out, size,
			   "radios %u, refused %llu, declined %llu, stale %llu, malformed %llu; walkie frames to other levels %llu, from them %llu "
			   "(refused %llu); sets checked %llu, sections read %llu (past the room %llu), listeners past the room %llu",
			   u32(g_tuned.size()), g_radio_refused, g_radio_declined, g_radio_stale, g_radio_malformed, g_walkie_up, g_walkie_in,
			   g_walkie_refused, g_set_checks, g_section_reads, g_sections_past_room, g_fanout_full);
}
} // namespace voice
} // namespace coop
