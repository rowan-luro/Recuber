#pragma once

// Works out a recall before anything moves. No SDK calls, so it can be unit tested.

#include "recipe.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

namespace recuber {

struct CubeItem {
	uint32_t classId   = 0;
	bool     stackable = false; // Whether the Advanced Stash accepts it.
	uint32_t x         = 0;
	uint32_t y         = 0;
	uint32_t width     = 1;
	uint32_t height    = 1;
};

struct StashSlot {
	uint32_t count    = 0;
	uint32_t capacity = 0;
	bool     usable   = false;
};

struct State {
	uint32_t                      width  = 0;
	uint32_t                      height = 0;
	std::vector<CubeItem>         cube;
	std::map<uint32_t, StashSlot> stash;
};

struct Withdrawal {
	uint32_t classId = 0;
	uint32_t x       = 0;
	uint32_t y       = 0;

	auto operator==(const Withdrawal&) const -> bool = default;
};

enum class PlanStatus : uint8_t {
	Ready,
	NothingSaved,
	AlreadyDone,
	NotEnough, // See Plan::missingClass.
	NoSpace,
};

struct Plan {
	PlanStatus              status       = PlanStatus::Ready;
	uint32_t                missingClass = 0;
	std::vector<size_t>     deposits; // Indexes into State::cube.
	std::vector<Withdrawal> withdrawals;
};

class Grid {
public:
	Grid(uint32_t width, uint32_t height) : width_(width), height_(height), used_(size_t { width } * height, false) {}

	void Mark(uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
		for (uint32_t row = y; row < y + height && row < height_; ++row) {
			for (uint32_t column = x; column < x + width && column < width_; ++column) used_[size_t { row } * width_ + column] = true;
		}
	}

	// Finds the first free place, marks it and gives its top-left cell.
	auto Take(uint32_t width, uint32_t height, uint32_t& x, uint32_t& y) -> bool {
		for (y = 0; y + height <= height_; ++y) {
			for (x = 0; x + width <= width_; ++x) {
				if (!Free(x, y, width, height)) continue;
				Mark(x, y, width, height);
				return true;
			}
		}
		return false;
	}

private:
	auto Free(uint32_t x, uint32_t y, uint32_t width, uint32_t height) const -> bool {
		for (uint32_t row = y; row < y + height; ++row) {
			for (uint32_t column = x; column < x + width; ++column) {
				if (used_[size_t { row } * width_ + column]) return false;
			}
		}
		return true;
	}

	uint32_t          width_;
	uint32_t          height_;
	std::vector<bool> used_;
};

// Moves only the difference: surplus stackables go to the stash, and missing ones come out.
inline auto MakePlan(const RecipeSet& saved, const State& state) -> Plan {
	Plan plan;
	if (saved.empty()) {
		plan.status = PlanStatus::NothingSaved;
		return plan;
	}

	std::map<uint32_t, uint32_t> missing;
	for (const auto& [classId, ingredient] : saved) missing[classId] = ingredient.count;

	Grid                         grid(state.width, state.height);
	std::map<uint32_t, uint32_t> depositing;
	for (size_t index = 0; index < state.cube.size(); ++index) {
		const CubeItem& item = state.cube[index];
		if (item.stackable) {
			const auto need = missing.find(item.classId);
			if (need != missing.end() && need->second > 0) {
				--need->second;
			} else {
				// Surplus. It stays in the cube if its stash slot has no room.
				const auto slot = state.stash.find(item.classId);
				auto&      sent = depositing[item.classId];
				if (slot != state.stash.end() && slot->second.usable && slot->second.count + sent < slot->second.capacity) {
					++sent;
					plan.deposits.push_back(index);
					continue;
				}
			}
		}
		grid.Mark(item.x, item.y, item.width, item.height);
	}

	std::vector<std::pair<uint32_t, const Ingredient*>> wanted;
	for (const auto& [classId, count] : missing) {
		if (count == 0) continue;
		const auto slot = state.stash.find(classId);
		if (slot == state.stash.end() || !slot->second.usable || slot->second.count < count) {
			return { .status = PlanStatus::NotEnough, .missingClass = classId };
		}
		wanted.insert(wanted.end(), count, { classId, &saved.at(classId) });
	}
	// Big items first, so that small ones do not split the space they need.
	std::ranges::stable_sort(wanted, std::ranges::greater {}, [](const auto& entry) { return entry.second->width * entry.second->height; });
	for (const auto& [classId, ingredient] : wanted) {
		Withdrawal withdrawal { .classId = classId };
		if (!grid.Take(ingredient->width, ingredient->height, withdrawal.x, withdrawal.y)) return { .status = PlanStatus::NoSpace };
		plan.withdrawals.push_back(withdrawal);
	}
	if (plan.deposits.empty() && plan.withdrawals.empty()) plan.status = PlanStatus::AlreadyDone;
	return plan;
}

} // namespace recuber
