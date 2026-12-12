#pragma once

#include <d3d12.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// D3D11 drew a pixel shader whose input registers differ from the previous stage's outputs: position comes from the
// rasterizer and other inputs were linked by register. D3D12 refuses such a pipeline. Relink copies the pixel shader
// with its input signature and input registers moved onto the producer's, then signs the container again. The file
// bytecode stays as it was. Only the cases with a D3D11 equivalent are repaired:
// - a system value the producer writes (SV_Position) moves to the producer's register;
// - an input the shader never declares and the producer does not write on its register is removed;
// - another input takes the semantic of the single compatible output on its register, as D3D11 linked by register.
// Anything else keeps the original bytecode, which the driver refuses as before.
namespace dx12::native::linkage
{
enum class Result { Linked, Repaired, Unrepairable, Unknown };

namespace detail
{
constexpr UINT FourCC(char a, char b, char c, char d)
{
	return UINT(BYTE(a)) | UINT(BYTE(b)) << 8 | UINT(BYTE(c)) << 16 | UINT(BYTE(d)) << 24;
}

constexpr size_t kHeader = 32;          // tag, checksum, version, total size, chunk count
constexpr size_t kChecksumEnd = 20;     // the checksum covers every byte after it
constexpr UINT kMaxRegisters = 32;
constexpr UINT kSystemValuePrimitiveId = 7;
constexpr UINT kSystemValueFrontFace = 9;
constexpr UINT kSystemValueSampleIndex = 10;

// Program tokens. Opcode: bits 0-10, length 24-30, extended token 31.
constexpr UINT kOpCustomData = 0x35;
constexpr UINT kOpIndexRange = 0x5b;
constexpr UINT kOpInputFirst = 0x5f;    // dcl_input .. dcl_input_ps_siv
constexpr UINT kOpInputLast = 0x64;
constexpr UINT kOpInterfaceCall = 0x78;
constexpr UINT kOpFunctionBody = 0x90;  // dcl_function_body, dcl_function_table, dcl_interface
constexpr UINT kOpInterface = 0x92;
constexpr UINT kExtended = 0x80000000u;
// Operand: components 0-1, selection 2-3, mask 4-7, type 12-19, index count 20-21, index forms from 22 in 3 bits.
constexpr UINT kOperandInput = 1;
constexpr UINT kOperandImmediate32 = 4;
constexpr UINT kOperandImmediate64 = 5;
constexpr UINT kInvalidRegister = ~0u;

inline UINT Read32(const BYTE* p)
{
	UINT v;
	std::memcpy(&v, p, 4);
	return v;
}

inline void Put32(std::vector<BYTE>& out, UINT v)
{
	const auto* p = reinterpret_cast<const BYTE*>(&v);
	out.insert(out.end(), p, p + 4);
}

inline bool Declaration(UINT opcode)
{
	return (opcode >= 0x58 && opcode <= 0x6a) || (opcode >= 0x8f && opcode <= 0xa2) || opcode == 0xce;
}

struct Chunk
{
	UINT tag;
	const BYTE* data;
	UINT size;
};

inline bool Chunks(D3D12_SHADER_BYTECODE code, std::vector<Chunk>& out)
{
	const auto* bytes = static_cast<const BYTE*>(code.pShaderBytecode);
	const size_t size = code.BytecodeLength;
	if (!bytes || size < kHeader || Read32(bytes) != FourCC('D', 'X', 'B', 'C') || Read32(bytes + 24) != size)
		return false;
	const UINT count = Read32(bytes + 28);
	if (count > (size - kHeader) / 4)
		return false;
	for (UINT i = 0; i < count; ++i)
	{
		const UINT offset = Read32(bytes + kHeader + 4 * i);
		if (offset > size - 8 || Read32(bytes + offset + 4) > size - 8 - offset)
			return false;
		out.push_back({Read32(bytes + offset), bytes + offset + 8, Read32(bytes + offset + 4)});
	}
	return true;
}

inline const Chunk* Find(const std::vector<Chunk>& chunks, UINT tag)
{
	for (const auto& chunk : chunks)
		if (chunk.tag == tag)
			return &chunk;
	return nullptr;
}

struct Element
{
	std::string name;
	UINT stream, index, systemValue, type, reg;
	BYTE mask, used;
	UINT precision;
};

// ISGN/OSGN hold 24-byte elements, OSG5 adds a leading stream, ISG1/OSG1 a stream and a trailing minimum precision.
struct Format
{
	UINT tag;
	UINT size;
	bool stream, precision;
};

inline bool Parse(const Chunk& chunk, const Format& format, std::vector<Element>& out)
{
	if (chunk.size < 8)
		return false;
	const UINT count = Read32(chunk.data);
	if (count > kMaxRegisters * 4 || Read32(chunk.data + 4) != 8 || 8 + size_t(count) * format.size > chunk.size)
		return false;
	for (UINT i = 0; i < count; ++i)
	{
		const BYTE* e = chunk.data + 8 + i * format.size;
		const UINT base = format.stream ? 4 : 0;
		Element element{};
		element.stream = format.stream ? Read32(e) : 0;
		const UINT name = Read32(e + base);
		if (name >= chunk.size)
			return false;
		const auto* text = reinterpret_cast<const char*>(chunk.data + name);
		const size_t length = strnlen(text, chunk.size - name);
		if (name + length >= chunk.size)
			return false;
		element.name.assign(text, length);
		element.index = Read32(e + base + 4);
		element.systemValue = Read32(e + base + 8);
		element.type = Read32(e + base + 12);
		element.reg = Read32(e + base + 16);
		element.mask = e[base + 20];
		element.used = e[base + 21];
		element.precision = format.precision ? Read32(e + base + 24) : 0;
		out.push_back(std::move(element));
	}
	return true;
}

inline std::vector<BYTE> Write(const std::vector<Element>& elements, const Format& format)
{
	std::vector<BYTE> out;
	Put32(out, UINT(elements.size()));
	Put32(out, 8);
	UINT name = 8 + UINT(elements.size()) * format.size;
	for (const auto& e : elements)
	{
		if (format.stream)
			Put32(out, e.stream);
		Put32(out, name);
		Put32(out, e.index);
		Put32(out, e.systemValue);
		Put32(out, e.type);
		Put32(out, e.reg);
		out.push_back(e.mask);
		out.push_back(e.used);
		out.push_back(0);
		out.push_back(0);
		if (format.precision)
			Put32(out, e.precision);
		name += UINT(e.name.size() + 1);
	}
	for (const auto& e : elements)
		out.insert(out.end(), e.name.c_str(), e.name.c_str() + e.name.size() + 1);
	while (out.size() & 3)
		out.push_back(0);
	return out;
}

constexpr Format kInputs[] = {{FourCC('I', 'S', 'G', 'N'), 24, false, false}, {FourCC('I', 'S', 'G', '1'), 32, true, true}};
constexpr Format kOutputs[] = {{FourCC('O', 'S', 'G', 'N'), 24, false, false}, {FourCC('O', 'S', 'G', '5'), 28, true, false},
	{FourCC('O', 'S', 'G', '1'), 32, true, true}};

template<size_t N>
const Chunk* Signature(const std::vector<Chunk>& chunks, const Format (&formats)[N], const Format** format)
{
	for (const auto& f : formats)
		if (const Chunk* chunk = Find(chunks, f.tag))
		{
			*format = &f;
			return chunk;
		}
	return nullptr;
}

inline bool Same(const Element& a, const Element& b)
{
	return a.index == b.index && _stricmp(a.name.c_str(), b.name.c_str()) == 0;
}

// Input register numbers through the program. Fails on a form it cannot move: an indexed input, an index range or
// class linkage, unless every register keeps its number.
class Program
{
	std::vector<UINT> tokens;
	const UINT* map;
	bool identity;
	BYTE* declared;

	bool Operand(size_t& at, size_t end)
	{
		if (at >= end)
			return false;
		const UINT token = tokens[at++];
		for (UINT ext = token; ext & kExtended;)
		{
			if (at >= end)
				return false;
			ext = tokens[at++];
		}
		const UINT type = (token >> 12) & 0xff;
		const UINT components = token & 3;
		if (type == kOperandImmediate32 || type == kOperandImmediate64)
		{
			const size_t values = components == 2 ? 4 : components == 1 ? 1 : 0;
			at += values * (type == kOperandImmediate64 ? 2 : 1);
			return at <= end;
		}
		const UINT dimensions = (token >> 20) & 3;
		for (UINT d = 0; d < dimensions; ++d)
		{
			const UINT form = (token >> (22 + 3 * d)) & 7;
			const size_t index = at;
			switch (form)
			{
			case 0: at += 1; break;
			case 1: at += 2; break;
			case 2: if (!Operand(at, end)) return false; break;
			case 3: at += 1; if (!Operand(at, end)) return false; break;
			case 4: at += 2; if (!Operand(at, end)) return false; break;
			default: return false;
			}
			if (at > end)
				return false;
			if (type != kOperandInput)
				continue;
			if (dimensions != 1 || form != 0)
			{
				if (!identity)
					return false;
				continue;
			}
			const UINT reg = tokens[index];
			if (reg >= kMaxRegisters)
				return false;
			if (declared)
				declared[reg] |= components == 2 && (token & 0xc) == 0 ? BYTE((token >> 4) & 0xf) : BYTE(0xf);
			if (map[reg] == kInvalidRegister)
				return false;
			tokens[index] = map[reg];
		}
		return true;
	}

public:
	// map: new number for each old input register, kInvalidRegister for a removed one.
	Program(const Chunk& code, const UINT* registers, bool unchanged)
		: map(registers), identity(unchanged), declared(nullptr)
	{
		if (code.size >= 8 && code.size % 4 == 0)
			tokens.assign(reinterpret_cast<const UINT*>(code.data), reinterpret_cast<const UINT*>(code.data) + code.size / 4);
	}

	// declaredMasks receives the components each input declaration names.
	bool Remap(BYTE* declaredMasks)
	{
		if (tokens.size() < 2 || tokens[1] > tokens.size() || tokens[1] < 2)
			return false;
		const size_t length = tokens[1];
		for (size_t i = 2; i < length;)
		{
			const UINT opcode = tokens[i] & 0x7ff;
			const size_t size = opcode == kOpCustomData ? (i + 1 < length ? tokens[i + 1] : 0) : (tokens[i] >> 24) & 0x7f;
			if (!size || size > length - i)
				return false;
			const size_t end = i + size;
			if (opcode == kOpCustomData)
			{
				i = end;
				continue;
			}
			if ((opcode >= kOpFunctionBody && opcode <= kOpInterface) || opcode == kOpInterfaceCall)
				return false;
			if (opcode == kOpIndexRange)
			{
				// The operand token follows the opcode; a shorter instruction is malformed and stays unrepaired.
				if (size < 2 || (!identity && ((tokens[i + 1] >> 12) & 0xff) == kOperandInput))
					return false;
				i = end;
				continue;
			}
			if (Declaration(opcode))
			{
				if (opcode >= kOpInputFirst && opcode <= kOpInputLast)
				{
					size_t at = i + 1;
					declared = declaredMasks;
					const bool moved = Operand(at, end);
					declared = nullptr;
					if (!moved)
						return false;
				}
				i = end;
				continue;
			}
			size_t at = i + 1;
			for (bool more = (tokens[i] & kExtended) != 0; more; ++at)
			{
				if (at >= end)
					return false;
				more = (tokens[at] & kExtended) != 0;
			}
			while (at < end)
				if (!Operand(at, end))
					return false;
			i = end;
		}
		return true;
	}

	const std::vector<UINT>& Tokens() const { return tokens; }
};

inline void Md5Block(UINT state[4], const BYTE* block)
{
	static constexpr UINT sines[64] = {
		0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
		0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
		0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
		0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
		0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
		0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
		0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
		0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
	static constexpr BYTE shifts[4][4] = {{7, 12, 17, 22}, {5, 9, 14, 20}, {4, 11, 16, 23}, {6, 10, 15, 21}};
	UINT words[16];
	std::memcpy(words, block, sizeof(words));
	UINT a = state[0], b = state[1], c = state[2], d = state[3];
	for (UINT step = 0; step < 64; ++step)
	{
		const UINT round = step / 16;
		UINT mix, word;
		switch (round)
		{
		case 0: mix = (b & c) | (~b & d); word = step; break;
		case 1: mix = (d & b) | (~d & c); word = (5 * step + 1) % 16; break;
		case 2: mix = b ^ c ^ d; word = (3 * step + 5) % 16; break;
		default: mix = c ^ (b | ~d); word = (7 * step) % 16; break;
		}
		const UINT sum = a + mix + sines[step] + words[word];
		const UINT shift = shifts[round][step % 4];
		a = d;
		d = c;
		c = b;
		b += (sum << shift) | (sum >> (32 - shift));
	}
	state[0] += a;
	state[1] += b;
	state[2] += c;
	state[3] += d;
}
}

// The container checksum: MD5 rounds over the bytes after the checksum field, with the bit count at the start of the
// final block and (bits >> 2) | 1 in its last word in place of the standard length trailer.
inline void Checksum(const BYTE* data, size_t size, UINT out[4])
{
	UINT state[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
	const size_t whole = size / 64 * 64;
	for (size_t at = 0; at < whole; at += 64)
		detail::Md5Block(state, data + at);
	const size_t rest = size - whole;
	const UINT bits = UINT(size * 8);
	const UINT trailer = (bits >> 2) | 1;
	BYTE block[64] = {};
	if (rest >= 56)
	{
		std::memcpy(block, data + whole, rest);
		block[rest] = 0x80;
		detail::Md5Block(state, block);
		std::memset(block, 0, sizeof(block));
		std::memcpy(block, &bits, 4);
	}
	else
	{
		std::memcpy(block, &bits, 4);
		std::memcpy(block + 4, data + whole, rest);
		block[4 + rest] = 0x80;
	}
	std::memcpy(block + 60, &trailer, 4);
	detail::Md5Block(state, block);
	std::memcpy(out, state, 16);
}

inline bool Signed(D3D12_SHADER_BYTECODE code)
{
	const auto* bytes = static_cast<const BYTE*>(code.pShaderBytecode);
	if (!bytes || code.BytecodeLength < detail::kHeader)
		return false;
	UINT sum[4];
	Checksum(bytes + detail::kChecksumEnd, code.BytecodeLength - detail::kChecksumEnd, sum);
	return std::memcmp(sum, bytes + 4, sizeof(sum)) == 0;
}

// The pixel shader linked to the producer (the last stage before rasterization). repaired receives a signed copy for
// Result::Repaired. report names the change or the reason it was not made, for the log.
inline Result Relink(D3D12_SHADER_BYTECODE producer, D3D12_SHADER_BYTECODE pixel, std::vector<BYTE>& repaired,
	std::string& report)
{
	using namespace detail;
	repaired.clear();
	report.clear();
	std::vector<Chunk> before, after;
	if (!Chunks(producer, before) || !Chunks(pixel, after))
		return Result::Unknown;
	const Format* outputFormat{};
	const Format* inputFormat{};
	const Chunk* outputChunk = Signature(before, kOutputs, &outputFormat);
	const Chunk* inputChunk = Signature(after, kInputs, &inputFormat);
	const Chunk* code = Find(after, FourCC('S', 'H', 'E', 'X'));
	if (!code)
		code = Find(after, FourCC('S', 'H', 'D', 'R'));
	std::vector<Element> outputs, inputs;
	if (!outputChunk || !inputChunk || !code || !Parse(*outputChunk, *outputFormat, outputs) ||
		!Parse(*inputChunk, *inputFormat, inputs))
		return Result::Unknown;
	// Only stream 0 reaches the rasterizer.
	for (size_t i = outputs.size(); i--;)
		if (outputs[i].stream)
			outputs.erase(outputs.begin() + i);

	auto produced = [&](const Element& input) -> const Element* {
		for (const auto& output : outputs)
			if (Same(output, input))
				return &output;
		return nullptr;
	};
	auto linked = [&](const Element& input) {
		const Element* output = produced(input);
		return output && output->reg == input.reg && !(input.mask & ~output->mask);
	};
	bool mismatch = false;
	for (const auto& input : inputs)
	{
		const bool generated = input.systemValue == kSystemValueFrontFace || input.systemValue == kSystemValueSampleIndex ||
			(input.systemValue == kSystemValuePrimitiveId && !produced(input));
		mismatch = mismatch || (!generated && !linked(input));
	}
	if (!mismatch)
		return Result::Linked;

	auto fail = [&](const char* reason, const Element& e) {
		char line[160];
		std::snprintf(line, sizeof(line), "%s %s%u v%u", reason, e.name.c_str(), e.index, e.reg);
		report = line;
		return Result::Unrepairable;
	};
	auto note = [&](const char* format, const Element& e, UINT value) {
		char line[160];
		std::snprintf(line, sizeof(line), format, e.name.c_str(), e.index, e.reg, value);
		if (!report.empty())
			report += "; ";
		report += line;
	};

	// Declared input components, read before deciding what can be removed.
	UINT identity[kMaxRegisters];
	for (UINT i = 0; i < kMaxRegisters; ++i)
		identity[i] = i;
	BYTE declared[kMaxRegisters]{};
	{
		Program scan(*code, identity, true);
		if (!scan.Remap(declared))
			return fail("program", inputs.front());
	}

	UINT map[kMaxRegisters];
	std::memcpy(map, identity, sizeof(map));
	bool assigned[kMaxRegisters]{};
	std::vector<Element> kept;
	std::vector<Element> generatedInputs;
	for (const auto& input : inputs)
	{
		if (input.reg >= kMaxRegisters)
			return fail("register", input);
		Element next = input;
		const bool generated = input.systemValue == kSystemValueFrontFace || input.systemValue == kSystemValueSampleIndex ||
			(input.systemValue == kSystemValuePrimitiveId && !produced(input));
		if (generated)
		{
			generatedInputs.push_back(next);
			continue;
		}
		const Element* output = produced(input);
		if (!input.systemValue && !(output && output->reg == input.reg))
		{
			if (!(declared[input.reg] & input.mask))
			{
				note("removed unused %s%u v%u", input, 0);
				if (!assigned[input.reg])
					map[input.reg] = kInvalidRegister;
				continue;
			}
			// D3D11 fed the output on the same register, whatever its semantic: the single one covering the input.
			output = nullptr;
			UINT count = 0;
			for (const auto& o : outputs)
				if (o.reg == input.reg && (o.mask & input.mask))
				{
					output = &o;
					++count;
				}
			if (count != 1 || output->systemValue || (input.mask & ~output->mask))
				return fail("no output for", input);
			note("%s%u v%u renamed to the output on o%u", input, output->reg);
			next.name = output->name;
			next.index = output->index;
		}
		if (!output)
			return fail("no output for", input);
		if (output->systemValue != input.systemValue || (output->type != input.type && !input.systemValue))
			return fail("type of", input);
		const BYTE mask = BYTE(input.mask & output->mask);
		if ((declared[input.reg] & input.mask & ~mask) || (input.used & ~mask))
			return fail("components of", input);
		if (assigned[input.reg] && map[input.reg] != output->reg)
			return fail("split register", input);
		if (output->reg != input.reg)
			note("%s%u v%u moved to v%u", input, output->reg);
		map[input.reg] = output->reg;
		assigned[input.reg] = true;
		next.reg = output->reg;
		next.mask = mask;
		kept.push_back(std::move(next));
	}
	// System-generated inputs keep their registers unless a linked input took one; then they follow the linked ones.
	UINT spare = 0;
	for (const auto& e : kept)
		spare = (std::max)(spare, e.reg + 1);
	for (auto& e : generatedInputs)
	{
		const bool shared = assigned[e.reg];
		UINT target = shared ? map[e.reg] : e.reg;
		bool clash = false;
		for (const auto& k : kept)
			clash = clash || (k.reg == target && (k.mask & e.mask));
		if (clash)
		{
			if (shared || spare >= kMaxRegisters)
				return fail("no register for", e);
			target = spare++;
		}
		if (target != e.reg)
			note("%s%u v%u moved to v%u", e, target);
		map[e.reg] = target;
		assigned[e.reg] = true;
		e.reg = target;
		kept.push_back(e);
	}
	for (size_t i = 0; i < kept.size(); ++i)
		for (size_t j = i + 1; j < kept.size(); ++j)
		{
			if (kept[i].reg == kept[j].reg && (kept[i].mask & kept[j].mask))
				return fail("overlap at", kept[j]);
			if (Same(kept[i], kept[j]))
				return fail("semantic twice", kept[j]);
		}
	// Elements keep the producer's register order.
	std::vector<Element> sorted;
	for (UINT reg = 0; reg < kMaxRegisters; ++reg)
		for (BYTE bit = 1; bit < 16; bit <<= 1)
			for (const auto& e : kept)
				if (e.reg == reg && (e.mask & bit) && !(e.mask & (bit - 1)))
					sorted.push_back(e);
	if (sorted.size() != kept.size())
		return fail("mask of", kept.front());

	bool unchanged = true;
	for (UINT i = 0; i < kMaxRegisters; ++i)
		unchanged = unchanged && map[i] == i;
	Program program(*code, map, unchanged);
	if (!program.Remap(nullptr))
		return fail("program", inputs.front());

	const auto signature = Write(sorted, *inputFormat);
	const auto& tokens = program.Tokens();
	const auto* source = static_cast<const BYTE*>(pixel.pShaderBytecode);
	repaired.assign(source, source + kHeader);
	repaired.resize(kHeader + after.size() * 4);
	for (size_t i = 0; i < after.size(); ++i)
	{
		const auto& chunk = after[i];
		const BYTE* data = chunk.data;
		size_t size = chunk.size;
		if (&chunk == inputChunk)
		{
			data = signature.data();
			size = signature.size();
		}
		else if (&chunk == code)
		{
			data = reinterpret_cast<const BYTE*>(tokens.data());
			size = tokens.size() * 4;
		}
		const UINT offset = UINT(repaired.size());
		std::memcpy(repaired.data() + kHeader + i * 4, &offset, 4);
		Put32(repaired, chunk.tag);
		Put32(repaired, UINT(size));
		repaired.insert(repaired.end(), data, data + size);
	}
	const UINT total = UINT(repaired.size());
	std::memcpy(repaired.data() + 24, &total, 4);
	UINT sum[4];
	Checksum(repaired.data() + kChecksumEnd, repaired.size() - kChecksumEnd, sum);
	std::memcpy(repaired.data() + 4, sum, sizeof(sum));
	return Result::Repaired;
}
}
