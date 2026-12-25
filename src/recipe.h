#pragma once

// Decides which ingredients to remember. No SDK calls, so it can be unit tested.

#include <cstdint>
#include <map>
#include <optional>
#include <utility>

namespace recuber {

struct Ingredient {
	uint32_t code  = 0; // The game's item code, for messages only.
	uint32_t count = 0;
	uint32_t width  = 1; // In cube cells.
	uint32_t height = 1;

	auto operator==(const Ingredient&) const -> bool = default;
};

// Item class ID -> ingredient. Holds only items that the Advanced Stash accepts.
using RecipeSet = std::map<uint32_t, Ingredient>;

inline void Add(RecipeSet& set, uint32_t classId, uint32_t code, uint32_t width = 1, uint32_t height = 1) {
	auto& ingredient = set[classId];
	ingredient.code   = code;
	ingredient.width  = width;
	ingredient.height = height;
	++ingredient.count;
}

enum class ConfirmResult : uint8_t {
	Saved,          // The saved set is now this transmute's stackables.
	KeptNoStackables, // The transmute used no stackables, so the old set stays.
	NoAttempt,      // There was no matching attempt to confirm.
};

// An attempt becomes the saved set only when the game confirms the transmute.
class RecipeMemory {
public:
	void Attempt(uint64_t player, RecipeSet stackables) { attempt_ = { player, std::move(stackables) }; }

	auto Confirm(uint64_t player) -> ConfirmResult {
		auto attempt = std::exchange(attempt_, std::nullopt);
		if (!attempt || attempt->first != player) return ConfirmResult::NoAttempt;
		if (attempt->second.empty()) return ConfirmResult::KeptNoStackables;
		saved_ = std::move(attempt->second);
		return ConfirmResult::Saved;
	}

	void Clear() {
		attempt_.reset();
		saved_.clear();
	}

	auto Saved() const -> const RecipeSet& { return saved_; }

private:
	std::optional<std::pair<uint64_t, RecipeSet>> attempt_;
	RecipeSet                                     saved_;
};

} // namespace recuber
