#pragma once

#include <windows.h>
#include <cstring>
#include <unordered_map>
#include <vector>
#include "../../../xrCoop/coop_hash.h"

// The pipeline store of one machine: what earlier runs created, so a background thread can create it again before the
// frame asks. Never sent over the network. A file is a header and then records; each record carries its own check, so
// a crash leaves a readable prefix. Blobs (root signatures, shader containers) are stored once and numbered in file
// order. A pipeline names its root signature and stage blobs, then holds the rest of its description in the key
// format of Pipelines.cpp, and the driver's cached blob, which the runtime refuses for another adapter or driver.
namespace dx12::native::disk
{
constexpr char kMagic[8] = {'R', 'L', 'D', 'X', '1', '2', 'P', 'S'};
// Raise with any change to the record layout or to the key format, which stores blob sizes as size_t.
constexpr UINT kVersion = 1;
constexpr size_t kHeader = sizeof(kMagic) + 8;
constexpr size_t kRecordHeader = 16;
constexpr UINT kNoBlob = ~0u;
constexpr UINT kMaxStages = 5;
// Past this size the store is written again from the pipelines this run used: shaders of earlier mod versions pile up
// otherwise. Tests build with a smaller limit.
#ifdef RAYLINK_DX12_STORE_LIMIT
constexpr size_t kMaxFile = RAYLINK_DX12_STORE_LIMIT;
#else
constexpr size_t kMaxFile = size_t(256) << 20;
#endif

enum class Kind : UINT { Blob = 1, Graphics = 2, Compute = 3 };

struct Span
{
	const BYTE* data;
	size_t size;
};

struct Pipeline
{
	Kind kind;
	UINT root;
	UINT stageCount;
	UINT stages[kMaxStages];
	Span shape;
	Span cached;
};

struct Image
{
	bool header = false;
	size_t valid = 0;       // bytes of the header and every whole record before the first bad one
	std::vector<Span> blobs;
	std::vector<Pipeline> pipelines;
};

inline UINT64 Fnv(const void* data, size_t size, UINT64 hash = coop::kFnv64Basis)
{
	return coop::fnv1a64(static_cast<const uint8_t*>(data), size, hash);
}

// A second hash unrelated to Fnv. A blob is identified by both and its size, so the writer keeps no copy of it.
inline UINT64 Mix(const void* data, size_t size)
{
	const auto* bytes = static_cast<const BYTE*>(data);
	UINT64 hash = 0x9e3779b97f4a7c15ull ^ size;
	for (size_t i = 0; i < size; ++i)
	{
		hash = (hash ^ bytes[i]) * 0xff51afd7ed558ccdull;
		hash ^= hash >> 29;
	}
	return hash;
}

inline UINT64 Check(UINT kind, UINT size, const BYTE* payload)
{
	return Fnv(payload, size, Fnv(&size, 4, Fnv(&kind, 4)));
}

inline void Header(std::vector<BYTE>& out)
{
	out.insert(out.end(), kMagic, kMagic + sizeof(kMagic));
	const UINT fields[2] = {kVersion, UINT(sizeof(size_t))};
	const auto* bytes = reinterpret_cast<const BYTE*>(fields);
	out.insert(out.end(), bytes, bytes + sizeof(fields));
}

namespace detail
{
struct Cursor
{
	const BYTE* at;
	const BYTE* end;

	bool Word(UINT& value)
	{
		if (end - at < 4)
			return false;
		std::memcpy(&value, at, 4);
		at += 4;
		return true;
	}

	bool Bytes(Span& span)
	{
		UINT size;
		if (!Word(size) || size_t(end - at) < size)
			return false;
		span = {at, size};
		at += size;
		return true;
	}
};
}

// Reads every whole record before the first damaged or unknown one. The spans point into data.
inline Image Read(const BYTE* data, size_t size)
{
	Image image;
	if (!data || size < kHeader || size > kMaxFile || std::memcmp(data, kMagic, sizeof(kMagic)))
		return image;
	UINT fields[2];
	std::memcpy(fields, data + sizeof(kMagic), sizeof(fields));
	if (fields[0] != kVersion || fields[1] != sizeof(size_t))
		return image;
	image.header = true;
	image.valid = kHeader;
	for (size_t at = kHeader; size - at >= kRecordHeader;)
	{
		UINT kind, length;
		UINT64 check;
		std::memcpy(&kind, data + at, 4);
		std::memcpy(&length, data + at + 4, 4);
		std::memcpy(&check, data + at + 8, 8);
		const BYTE* payload = data + at + kRecordHeader;
		if (length > size - at - kRecordHeader || Check(kind, length, payload) != check)
			break;
		if (Kind(kind) == Kind::Blob)
			image.blobs.push_back({payload, length});
		else if (Kind(kind) == Kind::Graphics || Kind(kind) == Kind::Compute)
		{
			Pipeline pipeline{Kind(kind)};
			detail::Cursor cursor{payload, payload + length};
			const UINT expected = Kind(kind) == Kind::Graphics ? kMaxStages : 1;
			bool whole = cursor.Word(pipeline.root) && pipeline.root < image.blobs.size() &&
				cursor.Word(pipeline.stageCount) && pipeline.stageCount == expected;
			for (UINT i = 0; whole && i < pipeline.stageCount; ++i)
				whole = cursor.Word(pipeline.stages[i]) &&
					(pipeline.stages[i] == kNoBlob || pipeline.stages[i] < image.blobs.size());
			whole = whole && cursor.Bytes(pipeline.shape) && cursor.Bytes(pipeline.cached) && cursor.at == cursor.end;
			if (!whole)
				break;
			image.pipelines.push_back(pipeline);
		}
		else
			break;
		at += kRecordHeader + length;
		image.valid = at;
	}
	return image;
}

// Builds records to append. Blobs already in the file or written before are referenced by number. The writer keeps
// two hashes and the size of each blob, never its bytes.
class Writer
{
	struct Digest
	{
		UINT64 mix;
		size_t size;
	};
	std::vector<BYTE> pending;
	std::vector<Digest> digests;
	std::unordered_multimap<UINT64, UINT> ids;

	UINT Note(const void* data, size_t size)
	{
		digests.push_back({Mix(data, size), size});
		const UINT id = UINT(digests.size() - 1);
		ids.emplace(Fnv(data, size), id);
		return id;
	}

	void Record(Kind kind, const BYTE* payload, size_t length)
	{
		const UINT size = UINT(length);
		const UINT64 check = Check(UINT(kind), size, payload);
		const UINT words[2] = {UINT(kind), size};
		const auto* head = reinterpret_cast<const BYTE*>(words);
		pending.insert(pending.end(), head, head + sizeof(words));
		const auto* sum = reinterpret_cast<const BYTE*>(&check);
		pending.insert(pending.end(), sum, sum + sizeof(check));
		pending.insert(pending.end(), payload, payload + length);
	}

	static void Word(std::vector<BYTE>& out, UINT value)
	{
		const auto* bytes = reinterpret_cast<const BYTE*>(&value);
		out.insert(out.end(), bytes, bytes + 4);
	}

	static void Bytes(std::vector<BYTE>& out, const void* data, size_t size)
	{
		Word(out, UINT(size));
		const auto* bytes = static_cast<const BYTE*>(data);
		if (size)
			out.insert(out.end(), bytes, bytes + size);
	}

public:
	// The blobs of a file this writer appends to, in their file order.
	void Seed(const Image& image)
	{
		for (const auto& blob : image.blobs)
			Note(blob.data, blob.size);
	}

	UINT Blob(const void* data, size_t size)
	{
		if (!size)
			return kNoBlob;
		const auto range = ids.equal_range(Fnv(data, size));
		const UINT64 mix = range.first == range.second ? 0 : Mix(data, size);
		for (auto it = range.first; it != range.second; ++it)
		{
			const auto& kept = digests[it->second];
			if (kept.size == size && kept.mix == mix)
				return it->second;
		}
		const UINT id = Note(data, size);
		const auto* bytes = static_cast<const BYTE*>(data);
		Record(Kind::Blob, bytes, size);
		return id;
	}

	void Add(Kind kind, UINT root, const UINT* stages, UINT stageCount, Span shape, Span cached)
	{
		std::vector<BYTE> payload;
		Word(payload, root);
		Word(payload, stageCount);
		for (UINT i = 0; i < stageCount; ++i)
			Word(payload, stages[i]);
		Bytes(payload, shape.data, shape.size);
		Bytes(payload, cached.data, cached.size);
		Record(kind, payload.data(), payload.size());
	}

	// Records built since the last call, in order.
	std::vector<BYTE> Take()
	{
		std::vector<BYTE> out;
		out.swap(pending);
		return out;
	}
};
}
