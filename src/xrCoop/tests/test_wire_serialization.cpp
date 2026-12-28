#include "coop_protocol.h"
#include <algorithm>
#include <cassert>
#include <iostream>

#ifdef NDEBUG
#error Для этих тестов нужны активные assert
#endif

using namespace coop;
using Bytes = std::vector<uint8_t>;
static_assert(kProtocolVersion == 37);

// Сверяем запись с независимым эталоном. Читаем сам эталон, а не результат записи.
template<class Put, class Get>
void sample(Msg id, Bytes golden, Put put, Get get, size_t required = SIZE_MAX)
{
	Writer w;
	w.u16(static_cast<uint16_t>(id));
	put(w);
	assert(w.data() == golden);
	auto decode = [&](size_t n) {
		Reader r(golden.data(), n);
		return r.u16() == static_cast<uint16_t>(id) && get(r) && r.ok() && r.remaining() == 0;
	};
	assert(decode(golden.size()));
	for (size_t n = 0; n < std::min(required, golden.size()); ++n)
		assert(!decode(n));
}

template<class T, class Check>
void message(Msg id, const Bytes& golden, const T& src, Check check)
{
	sample(id, golden, [&](Writer& w) { (void)src.write(w); }, [&](Reader& r) {
		T dst{};
		if (!dst.read(r)) return false;
		// Даже частично заполненный объект не должен считаться успешно прочитанным.
		assert(r.remaining() == 0 && check(dst));
		return true;
	});
}

void primitives()
{
	const float xyz[] = {1.f, -2.5f, .5f};
	const std::string text = std::string("a\0", 2) + std::string(126, 'x');
	Writer w;
	w.u8(0xfe); w.u16(0x1234); w.u32(0x89abcdef); w.u64(0x0102030405060708ULL);
	w.i32(-2); w.boolean(true); w.boolean(false); w.vec3(xyz); w.angle16(0.f); w.str(text);
	Bytes g{0xfe,0x34,0x12,0xef,0xcd,0xab,0x89,8,7,6,5,4,3,2,1,0xfe,0xff,0xff,0xff,1,0,
	        0,0,0x80,0x3f,0,0,0x20,0xc0,0,0,0,0x3f,0,0,0x80,1};
	g.insert(g.end(), text.begin(), text.end());
	assert(w.data() == g);
	Reader r(g.data(), g.size());
	assert(r.u8()==0xfe && r.u16()==0x1234 && r.u32()==0x89abcdef && r.u64()==0x0102030405060708ULL);
	assert(r.i32()==-2 && r.boolean() && !r.boolean());
	float out[3]; r.vec3(out);
	assert(std::equal(out,out+3,xyz) && r.angle16()==0.f && r.str()==text && r.ok() && !r.remaining());
	const uint8_t leb[]{0x80};
	Reader short_len(leb,1);
	(void)short_len.str();
	assert(!short_len.ok());
}

void typed_messages()
{
	HelloMsg h;
	h.build_id="b"; h.nick="N"; h.content_fp=0x0102030405060708ULL; h.role=kHelloRoleMapServer;
	for (unsigned i=0;i<16;++i) { h.key[i]=i; h.token[i]=16+i; }
	message(Msg::Hello, {1,0,37,0,0,0,1,'b',8,7,6,5,4,3,2,1,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,
	        1,'N',1,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,0,0}, h, [&](auto& d) {
		return d.protocol==37 && d.build_id=="b" && d.nick=="N" && d.content_fp==h.content_fp &&
		       d.key==h.key && d.role==1 && std::equal(d.token,d.token+16,h.token) && d.rules==h.rules;
	});
	WelcomeMsg welcome{3,0x0102030405060708ULL,"H",8,0x12345678,1,SessionMode::Coop};
	message(Msg::Welcome,{2,0,3,0,0,0,8,7,6,5,4,3,2,1,1,'H',8,0,0,0,0x78,0x56,0x34,0x12,1,1},welcome,
	        [&](auto& d){return d.slot==3 && d.session_token==welcome.session_token && d.host_nick=="H" &&
	                            d.max_players==8 && d.world_epoch==welcome.world_epoch && d.flags==1 && d.mode==welcome.mode;});
	ContentRules rules{{"a"},{"b"}};
	message(Msg::ContentRules,{12,0,1,1,'a',1,1,'b'},ContentRulesMsg{rules},[&](auto& d){return d.rules==rules;});
	message(Msg::ContentFp,{13,0,1,1,'a',1,1,'b',8,7,6,5,4,3,2,1},ContentFpMsg{rules,h.content_fp},
	        [&](auto& d){return d.rules==rules && d.content_fp==h.content_fp;});
	message(Msg::Reject,{3,0,1,1,'v'},RejectMsg{RejectReason::ProtocolMismatch,"v",{},{}},
	        [](auto& d){return d.reason==RejectReason::ProtocolMismatch && d.text=="v" && d.host_manifest.empty();});
	message(Msg::Reject,{3,0,3,1,'x',1,1,'a',1,1,'b',1,1,'p',8,7,6,5,4,3,2,1},
	        RejectMsg{RejectReason::ContentMismatch,"x",rules,{{"p",h.content_fp}}},[&](auto& d){
		return d.reason==RejectReason::ContentMismatch && d.text=="x" && d.rules==rules && d.host_manifest.size()==1 &&
		       d.host_manifest[0].path=="p" && d.host_manifest[0].hash==h.content_fp;
	});
	message(Msg::OperatorCommand,{11,0,2,'l','s'},OperatorCommandMsg{"ls"},[](auto& d){return d.line=="ls";});
	message(Msg::AvatarList,{7,1,1,0x34,0x12,2,0,0,0},AvatarListMsg{{{0x1234,2}}},
	        [](auto& d){return d.owners.size()==1 && d.owners[0].avatar==0x1234 && d.owners[0].peer==2;});
	message(Msg::CharOffer,{8,1,2,3,0,0,0,1,1,'l',0,1,'f'},CharOfferMsg{2,3,1,"l","","f"},
	        [](auto& d){return d.eco==2 && d.points==3 && d.flags==1 && d.level=="l" && d.refusal.empty() && d.faction=="f";});
	message(Msg::CharChoice,{9,1,1,'f',1,1,'i'},CharChoiceMsg{"f",{"i"}},
	        [](auto& d){return d.faction=="f" && d.buy==std::vector<std::string>{"i"};});
	message(Msg::EntityVisual,{0x2d,1,7,0,1,'v'},EntityVisualMsg{7,"v"},[](auto& d){return d.object==7 && d.visual=="v";});
	message(Msg::OnlineSetComplete,{0xb2,1,3,0,0,0,2,0,1,0,0,0,7,0},OnlineSetCompleteMsg{3,2,{7}},
	        [](auto& d){return d.epoch==3 && d.level==2 && d.ids==std::vector<uint16_t>{7};});
}

// У этих сообщений Session собирает поля напрямую; используем те же публичные примитивы.
void composite_messages()
{
	auto text=[](Writer& w){w.str("x");};
	auto read_text=[](Reader& r){return r.str()=="x";};
	sample(Msg::Bye,{4,0,1,'x'},text,read_text);
	sample(Msg::Chat,{9,0,1,'x'},text,read_text);
	sample(Msg::Chat,{9,0,2,0,0,0,1,'x'},[](Writer& w){w.u32(2);w.str("x");},
	       [](Reader& r){return r.u32()==2 && r.str()=="x";});
	auto word=[](Writer& w){w.u32(0x12345678);};
	auto read_word=[](Reader& r){return r.u32()==0x12345678;};
	sample(Msg::WorldEpoch,{10,0,0x78,0x56,0x34,0x12},word,read_word);
	sample(Msg::BlobEnd,{7,0,0x78,0x56,0x34,0x12},word,read_word);
	sample(Msg::BlobBegin,{5,0,1,0,0,0,2,0,0,0,3,0,0,0,0,0,0,0,4,0,0,0,5,0,0,0},
	       [](Writer& w){w.u32(1);w.u32(2);w.u64(3);w.u32(4);w.u32(5);},
	       [](Reader& r){return r.u32()==1 && r.u32()==2 && r.u64()==3 && r.u32()==4 && r.u32()==5;});
	// Длина фрагмента берётся из транспорта: обрыв внутри данных не обнаружим по одному пакету.
	sample(Msg::BlobChunk,{6,0,1,0,0,0,0xab},[](Writer& w){w.u32(1);w.u8(0xab);},
	       [](Reader& r){return r.u32()==1 && r.u8()==0xab;},6);
	sample(Msg::PeerList,{8,0,1,2,0,0,0,1,'n',8,7,6,5,1,1,3,0,0,0,1,'x'},[](Writer& w){
		w.varu(1); PeerListEntry{2,"n",0x05060708,1}.write(w); w.varu(1); w.u32(3); w.str("x");
	},[](Reader& r){
		PeerListEntry p;
		return r.varu()==1 && p.read(r) && p.slot==2 && p.nick=="n" && p.key_hash==0x05060708 && p.flags==1 &&
		       r.varu()==1 && r.u32()==3 && r.str()=="x";
	});
	NpcSound sound{7,15,"s",8,9,10,{1.f,-2.f,.5f},99};
	sample(Msg::EntitySound,{0x2c,1,1,7,0,15,1,'s',8,0,9,0,10,0,0,0,0,0,0x80,0x3f,0,0,0,0xc0,0,0,0,0x3f,99},
	       [&](Writer& w){w.u8(1);sound.write(w);},[&](Reader& r){
		NpcSound d;
		return r.u8()==1 && d.read(r) && d.object==7 && d.flags==15 && d.path=="s" && d.delay_ms==8 &&
		       d.bone==9 && d.mask==10 && std::equal(d.offset,d.offset+3,sound.offset) && d.volume==99;
	});
}

int main()
{
	primitives();
	typed_messages();
	composite_messages();
	std::cout << "Формат v37: проверки пройдены\n";
}
