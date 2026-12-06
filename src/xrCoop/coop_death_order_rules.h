#pragma once

namespace coop::death_order
{
enum class Action
{
	Discard,
	WaitForRecord,
	WaitForBody,
	ApplyToBody,
	ApplyToRecord,
};

constexpr Action decide(bool same_world, bool same_record, bool has_record, bool has_body, bool spawn_pending)
{
	if (!same_world || !same_record)
		return Action::Discard;
	if (!has_record)
		return Action::WaitForRecord;
	if (has_body)
		return Action::ApplyToBody;
	// A queued spawn owns a separate copy of the living record. Writing only the record cannot kill that body.
	return spawn_pending ? Action::WaitForBody : Action::ApplyToRecord;
}
} // namespace coop::death_order
