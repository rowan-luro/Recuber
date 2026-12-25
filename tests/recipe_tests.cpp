#include "../src/plan.h"

#include <cstdio>

using namespace recuber;

static int failures = 0;

static void Check(bool passed, const char* what) {
	std::printf("%s: %s\n", passed ? "ok" : "FAILED", what);
	if (!passed) ++failures;
}

static auto Set(std::initializer_list<uint32_t> classes) -> RecipeSet {
	RecipeSet set;
	for (const uint32_t id : classes) Add(set, id, id);
	return set;
}

static auto Rune(uint32_t classId, uint32_t x, uint32_t y) -> CubeItem {
	return { .classId = classId, .stackable = true, .x = x, .y = y };
}

static void PlanTests() {
	const RecipeSet three = Set({ 5, 5, 5 });
	State           state { .width = 3, .height = 4, .stash = { { 5, { 10, 99, true } }, { 6, { 0, 99, true } } } };

	Check(MakePlan({}, state).status == PlanStatus::NothingSaved, "nothing saved");

	auto plan = MakePlan(three, state);
	Check(plan.status == PlanStatus::Ready && plan.deposits.empty() && plan.withdrawals == std::vector<Withdrawal> { { 5, 0, 0 }, { 5, 1, 0 }, { 5, 2, 0 } },
		"an empty cube gets the whole set");

	state.cube = { Rune(6, 0, 0) };
	plan       = MakePlan(three, state);
	Check(plan.deposits == std::vector<size_t> { 0 } && plan.withdrawals.size() == 3 && plan.withdrawals[0] == Withdrawal { 5, 0, 0 },
		"the output is deposited and its cell reused");

	state.stash[6] = { 99, 99, true };
	plan           = MakePlan(three, state);
	Check(plan.status == PlanStatus::Ready && plan.deposits.empty() && plan.withdrawals[0] == Withdrawal { 5, 1, 0 }, "an output with a full slot stays");

	state.cube = { Rune(5, 2, 3) };
	Check(MakePlan(three, state).withdrawals.size() == 2, "part of the set is kept");
	state.stash[5] = { 99, 99, true };
	Check(MakePlan(three, state).deposits.empty(), "a needed ingredient stays when its slot is full");
	state.stash[5] = { 2, 99, true };
	Check(MakePlan(three, state).status == PlanStatus::Ready, "cube plus stash can cover the set");
	state.stash[5] = { 1, 99, true };
	plan           = MakePlan(three, state);
	Check(plan.status == PlanStatus::NotEnough && plan.missingClass == 5, "too few ingredients");
	state.stash[5] = { 10, 99, false };
	Check(MakePlan(three, state).status == PlanStatus::NotEnough, "an unusable stash tab is not used");
	state.stash[5] = { 10, 99, true };

	state.cube = { Rune(5, 0, 0), Rune(5, 1, 0), Rune(5, 2, 0) };
	Check(MakePlan(three, state).status == PlanStatus::AlreadyDone, "the exact set does nothing");
	state.cube.push_back(Rune(5, 0, 1));
	plan = MakePlan(three, state);
	Check(plan.deposits == std::vector<size_t> { 3 } && plan.withdrawals.empty(), "one too many is deposited");

	state.stash[5] = { 98, 99, true };
	state.cube     = { Rune(5, 0, 0), Rune(5, 1, 0), Rune(5, 2, 0), Rune(5, 0, 1), Rune(5, 1, 1) };
	Check(MakePlan(three, state).deposits.size() == 1, "deposits stop at the slot's capacity");
	state.stash[5] = { 10, 99, true };

	const CubeItem armor { .classId = 80, .width = 2, .height = 3 };
	state.cube = { armor };
	plan       = MakePlan(three, state);
	Check(plan.status == PlanStatus::Ready && plan.deposits.empty() && plan.withdrawals == std::vector<Withdrawal> { { 5, 2, 0 }, { 5, 2, 1 }, { 5, 2, 2 } },
		"equipment stays and is avoided");
	state.cube = { armor, { .classId = 81, .x = 2, .width = 1, .height = 4 } };
	Check(MakePlan(three, state).status == PlanStatus::NoSpace, "no space");

	RecipeSet tall;
	Add(tall, 5, 5);
	Add(tall, 7, 7, 1, 2);
	state.stash[7] = { 5, 99, true };
	state.cube     = { { .classId = 82, .width = 3, .height = 2 }, { .classId = 83, .x = 1, .y = 2, .width = 1, .height = 2 }, { .classId = 84, .x = 2, .y = 3 } };
	plan           = MakePlan(tall, state);
	Check(plan.status == PlanStatus::Ready && plan.withdrawals == std::vector<Withdrawal> { { 7, 0, 2 }, { 5, 2, 2 } }, "big items are placed first");
}

int main() {
	PlanTests();
	Check(Set({ 5, 5, 5, 9 }) == RecipeSet { { 5, { 5, 3, 1, 1 } }, { 9, { 9, 1, 1, 1 } } }, "items are counted by class");

	RecipeMemory memory;
	memory.Attempt(1, Set({ 5, 5, 5 }));
	Check(memory.Saved().empty(), "an attempt alone saves nothing");
	Check(memory.Confirm(1) == ConfirmResult::Saved && memory.Saved() == Set({ 5, 5, 5 }), "a confirmed attempt is saved");

	memory.Attempt(1, Set({ 7 }));
	Check(memory.Saved() == Set({ 5, 5, 5 }), "a failed transmute keeps the old set");
	memory.Attempt(1, Set({ 8, 8 }));
	Check(memory.Confirm(1) == ConfirmResult::Saved && memory.Saved() == Set({ 8, 8 }), "a new attempt replaces a failed one");
	Check(memory.Confirm(1) == ConfirmResult::NoAttempt && memory.Saved() == Set({ 8, 8 }), "one attempt is confirmed only once");

	memory.Attempt(1, {});
	Check(memory.Confirm(1) == ConfirmResult::KeptNoStackables && memory.Saved() == Set({ 8, 8 }), "no stackables keeps the old set");

	memory.Attempt(1, Set({ 5 }));
	Check(memory.Confirm(2) == ConfirmResult::NoAttempt && memory.Saved() == Set({ 8, 8 }), "another player's transmute is ignored");

	memory.Attempt(1, Set({ 5 }));
	memory.Clear();
	Check(memory.Saved().empty() && memory.Confirm(1) == ConfirmResult::NoAttempt, "clear removes the saved set and the attempt");

	return failures == 0 ? 0 : 1;
}
