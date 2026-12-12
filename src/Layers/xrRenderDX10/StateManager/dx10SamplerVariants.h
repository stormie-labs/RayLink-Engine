// The sampler records keep the state an anisotropy switch replaces.
// The scene pass turns the configured anisotropy on at its start and back to 1 at its end. A state whose filter is not
// anisotropic has the same description at both levels, and an anisotropic state alternates between two descriptions.
// So a record keeps the state it replaces as a spare: a switch that leaves the description keeps the state, a switch
// back to the spare's description takes the spare, and only a description that neither state has is created. The state
// a draw binds always has the description that creating it anew would give. A record may carry a variant derived from
// its state and one of its spare (`geometry`, `spareGeometry`, both with Reset()); the variants travel with their states.
//
// Header-only, no D3D, no windows.h, no engine calls: the unit tests include this file as it is
// (anomaly-coop tests/test_dx10_sampler_variants.cpp). A record is any type with the states `m_pState` and `m_spare`
// (null, or an object with GetDesc(Desc*) and Release()); a description is a plain struct without padding.
#pragma once

#include <string.h>
#include <utility>

namespace dx10_sampler_variants
{
enum class Kind
{
	kept, // the description did not change: the state stays
	swapped, // the spare had the description: the state and the spare traded places
	created, // a new state has the description; the replaced one is the spare now
	failed, // the create failed: the record holds no state, and the cache passes over it
};

struct Step
{
	Kind kind = Kind::kept;
	long code = 0; // what create answered (an HRESULT), for failed
};

template <class Desc>
bool same(const Desc& a, const Desc& b)
{
	return memcmp(&a, &b, sizeof(Desc)) == 0;
}

// Brings the record's state to the description adjust(desc) makes of its current one. The record must hold a state.
// create(desc, &state) makes a state and answers an HRESULT.
template <class Desc, class Record, class Adjust, class Create>
Step retarget(Record& record, Adjust&& adjust, Create&& create)
{
	Desc current;
	record.m_pState->GetDesc(&current);
	Desc wanted = current;
	adjust(wanted);
	if (same(current, wanted))
		return {Kind::kept, 0};
	if (record.m_spare)
	{
		Desc spare;
		record.m_spare->GetDesc(&spare);
		if (same(spare, wanted))
		{
			std::swap(record.m_pState, record.m_spare);
			return {Kind::swapped, 0};
		}
		record.m_spare->Release();
		record.m_spare = nullptr;
	}
	auto* replaced = record.m_pState;
	record.m_pState = nullptr;
	const long code = create(wanted, &record.m_pState);
	if (code < 0 || record.m_pState == nullptr)
	{
		record.m_pState = nullptr;
		replaced->Release();
		return {Kind::failed, code};
	}
	record.m_spare = replaced;
	return {Kind::created, code};
}

// A variant derived from a state (Reset() drops it) travels with that state through a step.
template <class Variant>
void follow(Kind kind, Variant& variant, Variant& spare)
{
	switch (kind)
	{
	case Kind::kept:
		break;
	case Kind::swapped:
		std::swap(variant, spare);
		break;
	case Kind::created:
		spare.Reset();
		std::swap(variant, spare);
		break;
	case Kind::failed:
		variant.Reset();
		spare.Reset();
		break;
	}
}

namespace detail
{
template <class Record>
auto forget(Record& record, int) -> decltype(record.geometry.Reset(), void())
{
	record.geometry.Reset();
}
template <class Record>
void forget(Record&, long)
{
}

template <class Record>
auto carry(Kind kind, Record& record, int) -> decltype(record.spareGeometry.Reset(), void())
{
	follow(kind, record.geometry, record.spareGeometry);
}
template <class Record>
void carry(Kind, Record&, long)
{
}

template <class Record>
auto drop(Record& record, int) -> decltype(record.spareGeometry.Reset(), void())
{
	record.geometry.Reset();
	record.spareGeometry.Reset();
}
template <class Record>
void drop(Record&, long)
{
}
}

// The record's state is about to be replaced elsewhere: its variant no longer matches it.
template <class Record>
void forget_variant(Record& record)
{
	detail::forget(record, 0);
}

// Releases what the record carries besides its state: the spare and the variants.
template <class Record>
void release_extras(Record& record)
{
	if (record.m_spare)
	{
		record.m_spare->Release();
		record.m_spare = nullptr;
	}
	detail::drop(record, 0);
}

// The anisotropy switch of one record that holds a state. When enabled, brings the state to the description
// adjust(desc) makes of the current one through retarget, moves the variants with their states, calls fail(code) for a
// failed create and answers true. When not enabled, drops the variant and answers false: the caller re-creates the
// state itself.
template <class Desc, class Record, class Adjust, class Create, class Fail>
bool switch_record(Record& record, bool enabled, Adjust&& adjust, Create&& create, Fail&& fail)
{
	if (!enabled)
	{
		forget_variant(record);
		return false;
	}
	const Step step = retarget<Desc>(record, adjust, create);
	detail::carry(step.kind, record, 0);
	if (step.kind == Kind::failed)
		fail(step.code);
	return true;
}
}
