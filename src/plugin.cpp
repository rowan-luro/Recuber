// Recuber: refills the Horadric Cube from the Advanced Stash with the stackable
// ingredients of the last successful transmute. It never uses the cursor.

#include <D2RLPlugin/api.h>

#include "plan.h"
#include "recipe.h"

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace {

using D2RL::PluginContext;
namespace Inv   = D2RL::Inventory;
namespace Items = D2RL::Items;
namespace Cube  = D2RL::ItemInteractions;

constexpr D2RL::PluginInfo Info {
	.infoSize    = D2RL::PluginInfoSize,
	.abiVersion  = D2RL_PLUGIN_ABI_VERSION,
	.id          = "recuber",
	.name        = "Recuber",
	.version     = "0.1.0",
	.author      = "rowan-luro",
	.description = "Refills the cube with the stackable ingredients of the last transmute.",
	.flags       = D2RL::PluginFlags::Shared,
};

constexpr char ClickPrefix[] = "recuber/";

const D2RL::InventoryService*       inventory;
const D2RL::ItemService*            items;
const D2RL::ThreadService*          threads;
const D2RL::UnitService*            units;
const D2RL::ItemInteractionService* interactions;
const D2RL::LifecycleService*       lifecycle;
const D2RL::SharedEventService*     events;
const D2RL::WidgetService*          widgets;
const D2RL::PanelService*           panels;
const D2RL::ResourceService*        resources;
const D2RL::GameRuleService*        gameRules;
const D2RL::LocalizationService*    localization;

// Read once while loading.
bool debug = false;

// Written on the game thread, read on the UI thread.
std::mutex            memoryMutex;
recuber::RecipeMemory memory;

// True from a click until its recall ends.
std::atomic<bool> busy { false };

// The console accepts messages only on the UI thread, so lines are queued for it.
// This also keeps host and client lines in order.
std::mutex               consoleMutex;
std::vector<std::string> consoleLines;

void __cdecl FlushConsole(const PluginContext* context, void*) noexcept {
	std::vector<std::string> lines;
	{
		const std::lock_guard lock(consoleMutex);
		lines.swap(consoleLines);
	}
	for (const auto& line : lines) context->WriteConsoleMessage(line.c_str());
}

enum class To : uint8_t {
	Debug,   // The log, and only with debug = true.
	Log,     // The log.
	Player,  // The log and the console.
	Problem, // The same, as a warning.
};

// Any thread.
[[gnu::format(printf, 3, 4)]]
void Say(const PluginContext* context, To to, const char* format, ...) noexcept {
	if (to == To::Debug && !debug) return;
	char    line[512];
	va_list args;
	va_start(args, format);
	std::vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	if (to == To::Problem) {
		context->LogWarn(line);
	} else {
		context->LogInfo(line);
	}
	if (to != To::Player && to != To::Problem) return;
	{
		const std::lock_guard lock(consoleMutex);
		consoleLines.push_back(std::string("Recuber: ") + line);
	}
	(void)threads->runOnUiThread(context, FlushConsole, nullptr);
}

template <typename T>
auto Num(T value) noexcept -> unsigned {
	return static_cast<unsigned>(value);
}

auto CodeText(uint32_t itemCode) -> std::string {
	char code[5] {};
	std::memcpy(code, &itemCode, 4);
	if (code[3] == ' ') code[3] = '\0';
	return code;
}

// The name in the game's language, or the item code if the game has no name for it.
auto ItemName(const PluginContext* context, uint32_t itemCode) -> std::string {
	const std::string code = CodeText(itemCode);
	char              text[256] {};
	uint32_t          required = 0;
	if (localization->getStringByKey(context, ("d2r:" + code).c_str(), text, sizeof(text), &required) != D2RL::Localization::Result::Success) return code;
	std::string name = text;
	// Mods put colour codes in names: the letter y with two dots, then c and one more character.
	for (size_t at = name.find("\xC3\xBF" "c"); at != std::string::npos; at = name.find("\xC3\xBF" "c")) name.erase(at, 4);
	for (char& character : name) {
		if (character == '\n') character = ' ';
	}
	return name.empty() ? code : name;
}

auto Describe(const PluginContext* context, const recuber::RecipeSet& set) -> std::string {
	if (set.empty()) return "nothing";
	std::string text;
	for (const auto& [classId, ingredient] : set) {
		if (!text.empty()) text += ", ";
		text += std::to_string(ingredient.count) + "x " + ItemName(context, ingredient.code);
	}
	return text;
}

auto SavedSet() -> recuber::RecipeSet {
	const std::lock_guard lock(memoryMutex);
	return memory.Saved();
}

// ---- Remembering transmutes (game thread) ----

struct CubeScan {
	recuber::RecipeSet stackables;
	uint32_t           otherItems = 0;
	bool               failed     = false;
};

auto __cdecl ScanCubeItem(const PluginContext* context, const Items::ItemInfo* item, void* userData) noexcept -> Inv::IterationAction {
	auto&      scan    = *static_cast<CubeScan*>(userData);
	uint32_t   classId = 0;
	const auto result  = inventory->getAdvancedStashClass(context, item->unit, &classId);
	if (result == Inv::Result::Success) {
		recuber::Add(scan.stackables, classId, item->code, item->width, item->height);
		if (item->quantity != 1) Say(context, To::Debug, "Note: class %u has quantity %d.", classId, item->quantity);
	} else if (result == Inv::Result::Unsupported) {
		++scan.otherItems;
	} else {
		Say(context, To::Problem, "Could not check a cube item (result %u).", Num(result));
		scan.failed = true;
	}
	return Inv::IterationAction::Continue;
}

// Gives the local player's handle, or false if the event is for someone else.
auto IsLocalPlayer(const PluginContext* context, D2RL::UnitHandle eventPlayer, D2RL::PlayerHandle& player) noexcept -> bool {
	D2RL::UnitHandle unit = D2RL::InvalidUnitHandle;
	return inventory->getLocalPlayer(context, &player) == Inv::Result::Success
	    && units->handleFromPlayer(context, player, &unit) == D2RL::Units::Result::Success && unit == eventPlayer;
}

// Runs before the recipe lookup. Leaves event->action alone.
void __cdecl OnTransmute(const PluginContext* context, Cube::CubeEvent* event, void*) noexcept {
	D2RL::PlayerHandle player = D2RL::InvalidPlayerHandle;
	if (!IsLocalPlayer(context, event->player, player)) return;

	CubeScan              scan;
	const Inv::ItemFilter filter {
		.structSize    = Inv::ItemFilterSize,
		.containerMask = Items::ContainerBit(Items::ItemContainer::Cube),
	};
	const auto result = inventory->forEachInventoryItem(context, player, &filter, ScanCubeItem, &scan);
	if (result != Inv::Result::Success || scan.failed) {
		// An incomplete list must not be saved as if it were the recipe.
		Say(context, To::Problem, "Could not read the cube (result %u). This transmute will not be remembered.", Num(result));
		scan.stackables.clear();
	}
	Say(context, To::Debug, "Transmute tried with: %s (and %u other items)", Describe(context, scan.stackables).c_str(), scan.otherItems);
	const std::lock_guard lock(memoryMutex);
	memory.Attempt(event->player, std::move(scan.stackables));
}

// Runs only after a stock recipe completes.
void __cdecl OnTransmuteOutput(const PluginContext* context, const Cube::CubeOutputEvent* event, void*) noexcept {
	recuber::ConfirmResult result;
	{
		const std::lock_guard lock(memoryMutex);
		result = memory.Confirm(event->player);
	}
	const std::string saved = Describe(context, SavedSet());
	switch (result) {
		case recuber::ConfirmResult::Saved: Say(context, To::Log, "Saved for recall: %s (recipe row %u)", saved.c_str(), event->recipeRow); break;
		case recuber::ConfirmResult::KeptNoStackables:
			Say(context, To::Log, "That recipe used nothing from the Advanced Stash. Still saved: %s (recipe row %u)", saved.c_str(), event->recipeRow);
			break;
		case recuber::ConfirmResult::NoAttempt: break;
	}
}

// A character change always starts a new game, so this covers both.
void __cdecl OnHostGame(const PluginContext* context, const D2RL::Lifecycle::HostGameEvent*, void*) noexcept {
	{
		const std::lock_guard lock(memoryMutex);
		memory.Clear();
	}
	// A recall that was queued for the old game never runs.
	busy = false;
	Say(context, To::Debug, "Game started or ended. Saved ingredients cleared.");
}

// ---- Deciding whether a recall is possible (game thread and UI thread) ----
//
// The game thread reads the host's items and the UI thread reads the client's copy.

struct GameState {
	D2RL::PlayerHandle            player     = D2RL::InvalidPlayerHandle;
	D2RL::UnitHandle              playerUnit = D2RL::InvalidUnitHandle;
	recuber::State                state;
	std::vector<D2RL::ItemHandle> handles; // Parallel to state.cube.
	bool                          failed = false;
};

auto __cdecl ReadCubeItem(const PluginContext* context, const Items::ItemInfo* item, void* userData) noexcept -> Inv::IterationAction {
	auto&             host = *static_cast<GameState*>(userData);
	recuber::CubeItem entry {
		.classId = item->classId,
		.x       = static_cast<uint32_t>(item->x),
		.y       = static_cast<uint32_t>(item->y),
		.width   = item->width,
		.height  = item->height,
	};
	const auto result = inventory->getAdvancedStashClass(context, item->unit, &entry.classId);
	entry.stackable   = result == Inv::Result::Success;
	if ((!entry.stackable && result != Inv::Result::Unsupported) || item->x < 0 || item->y < 0) host.failed = true;
	host.state.cube.push_back(entry);
	host.handles.push_back(item->handle);
	return Inv::IterationAction::Continue;
}

auto CubePlace(D2RL::UnitHandle player) noexcept -> Items::ItemPlace {
	return { .structSize = Items::ItemPlaceSize, .owner = player, .container = Items::ItemContainer::Cube };
}

auto ReadGame(const PluginContext* context, const recuber::RecipeSet& saved, GameState& host) noexcept -> bool {
	host = {};
	if (inventory->getLocalPlayer(context, &host.player) != Inv::Result::Success
		|| units->handleFromPlayer(context, host.player, &host.playerUnit) != D2RL::Units::Result::Success) {
		return false;
	}

	const auto         place = CubePlace(host.playerUnit);
	Inv::ContainerInfo info { .structSize = Inv::ContainerInfoSize };
	const auto         infoResult = inventory->getContainerInfo(context, &place, &info);
	const Inv::ItemFilter filter { .structSize = Inv::ItemFilterSize, .containerMask = Items::ContainerBit(Items::ItemContainer::Cube) };
	const auto listResult = inventory->forEachInventoryItem(context, host.player, &filter, ReadCubeItem, &host);
	if (infoResult != Inv::Result::Success || listResult != Inv::Result::Success || host.failed) {
		Say(context, To::Debug, "Could not read the cube (results %u, %u).", Num(infoResult), Num(listResult));
		return false;
	}
	host.state.width  = info.width;
	host.state.height = info.height;

	const auto readSlot = [&](uint32_t classId) {
		if (host.state.stash.contains(classId)) return;
		Inv::AdvancedStashEntry entry { .structSize = Inv::AdvancedStashEntrySize };
		recuber::StashSlot      slot;
		if (inventory->getAdvancedStashEntry(context, host.playerUnit, classId, &entry) == Inv::Result::Success) {
			slot.count    = entry.count;
			slot.capacity = entry.capacity;
			slot.usable   = (entry.flags & Inv::AdvancedStashTabAvailable) != 0
			             && (entry.flags & (Inv::AdvancedStashRemoveOnly | Inv::AdvancedStashPreviousSeason)) == 0;
		}
		host.state.stash[classId] = slot;
	};
	for (const auto& entry : saved) readSlot(entry.first);
	for (const auto& item : host.state.cube) {
		if (item.stackable) readSlot(item.classId);
	}
	return true;
}

auto InTown(const PluginContext* context, D2RL::UnitHandle player) noexcept -> bool {
	D2RL::Units::UnitInfo info { .structSize = D2RL::Units::UnitInfoSize };
	bool                  town = false;
	return units->getUnitInfo(context, player, &info) == D2RL::Units::Result::Success
	    && gameRules->isTownLevel(context, info.levelId, &town) == D2RL::GameRules::Result::Success && town;
}

// Says why the plan cannot run, or gives an empty string if it can.
auto PlanObstacle(const PluginContext* context, const recuber::Plan& plan, const recuber::RecipeSet& saved) -> std::string {
	switch (plan.status) {
		case recuber::PlanStatus::Ready:        break;
		case recuber::PlanStatus::NothingSaved: return "Nothing to recall yet. Transmute something first.";
		case recuber::PlanStatus::AlreadyDone:  return "The cube already holds the last ingredients.";
		case recuber::PlanStatus::NoSpace:      return "Not enough space in the cube.";
		case recuber::PlanStatus::NotEnough:    return "Not enough in the stash: " + ItemName(context, saved.at(plan.missingClass).code) + ".";
	}
	return {};
}

// The same, with the rules that do not depend on the plan.
// Recall is for town only, so that nobody can restock from the stash in the field.
auto Obstacle(const PluginContext* context, const GameState& game, const recuber::Plan& plan, const recuber::RecipeSet& saved) -> std::string {
	if (!InTown(context, game.playerUnit)) return "You must be in town to recall.";
	auto text = PlanObstacle(context, plan, saved);
	if (!text.empty()) return text;
	D2RL::ItemHandle cursor = D2RL::InvalidItemHandle;
	if (inventory->getCursorItem(context, game.player, &cursor) != Inv::Result::NotFound) return "Put down the item on the cursor first.";
	return {};
}

// ---- Recall (game thread) ----

// Cube plus stash count for each class. A recall must never change this.
auto Totals(const recuber::State& state) -> std::map<uint32_t, uint32_t> {
	std::map<uint32_t, uint32_t> totals;
	for (const auto& [classId, slot] : state.stash) totals[classId] = slot.count;
	for (const auto& item : state.cube) {
		if (item.stackable) ++totals[item.classId];
	}
	return totals;
}

auto Deposit(const PluginContext* context, const GameState& host, const recuber::Plan& plan) noexcept -> bool {
	std::vector<Items::ExistingItemOperation> operations;
	for (const size_t index : plan.deposits) {
		Items::ExistingItemOperation operation {};
		operation.structSize = Items::ExistingItemOperationSize;
		operation.kind       = Items::ExistingItemOperationKind::Place;
		operation.item       = host.handles[index];
		operation.place      = {
			.structSize = Items::ItemPlaceSize,
			.owner      = host.playerUnit,
			.container  = Items::ItemContainer::AdvancedStash,
			.placement  = Items::Placement::Automatic,
		};
		operations.push_back(operation);
	}
	const Items::ExistingItemTransaction transaction {
		.structSize     = Items::ExistingItemTransactionSize,
		.player         = host.player,
		.operationCount = static_cast<uint32_t>(operations.size()),
		.operations     = operations.data(),
	};
	Items::ExistingItemTransactionResult result { .structSize = Items::ExistingItemTransactionResultSize };
	const auto status = items->executeExistingItemTransaction(context, &transaction, &result);
	if (status == Items::Result::Success) return true;
	Say(context, To::Problem, "Recall stopped: the deposit failed (result %u, item %u). Click again to retry.", Num(status), result.failureIndex);
	return false;
}

auto Withdraw(const PluginContext* context, const GameState& host, const recuber::Withdrawal& withdrawal) noexcept -> bool {
	auto place      = CubePlace(host.playerUnit);
	place.placement = Items::Placement::Exact;
	place.x         = withdrawal.x;
	place.y         = withdrawal.y;
	const Items::AdvancedStashWithdrawRequest request {
		.structSize = Items::AdvancedStashWithdrawRequestSize,
		.player     = host.player,
		.classId    = withdrawal.classId,
		.quantity   = 1,
		.place      = place,
	};
	Items::AdvancedStashWithdrawResult result { .structSize = Items::AdvancedStashWithdrawResultSize };
	const auto status = items->withdrawAdvancedStashItem(context, &request, &result);
	if (status == Items::Result::Success) return true;
	Say(context, To::Problem, "Recall stopped: withdrawing class %u to (%u,%u) failed (result %u). Click again to retry.", withdrawal.classId, withdrawal.x,
		withdrawal.y, Num(status));
	return false;
}

void Recall(const PluginContext* context) noexcept {
	const recuber::RecipeSet saved = SavedSet();
	GameState                host;
	if (!ReadGame(context, saved, host)) {
		Say(context, To::Problem, "Not recalled: could not read the cube.");
		return;
	}
	recuber::Plan plan     = recuber::MakePlan(saved, host.state);
	const auto    obstacle = Obstacle(context, host, plan, saved);
	if (!obstacle.empty()) {
		Say(context, To::Player, "Not recalled. %s", obstacle.c_str());
		return;
	}

	const auto   before    = Totals(host.state);
	const size_t deposited = plan.deposits.size();
	if (deposited != 0) {
		if (!Deposit(context, host, plan)) return;
		// Read everything again after the deposit, and plan the withdrawals from what is really there.
		if (!ReadGame(context, saved, host)) {
			Say(context, To::Problem, "Recall stopped: could not read the cube after the deposit.");
			return;
		}
		plan = recuber::MakePlan(saved, host.state);
		if (plan.status != recuber::PlanStatus::AlreadyDone) {
			const auto problem = PlanObstacle(context, plan, saved);
			if (!problem.empty()) {
				Say(context, To::Problem, "Recall stopped after the deposit. %s", problem.c_str());
				return;
			}
		}
		if (!plan.deposits.empty()) {
			Say(context, To::Problem, "Recall stopped: the cube did not change as expected after the deposit.");
			return;
		}
	}
	size_t withdrawn = 0;
	for (const auto& withdrawal : plan.withdrawals) {
		if (!Withdraw(context, host, withdrawal)) break;
		++withdrawn;
	}

	const bool complete = withdrawn == plan.withdrawals.size();
	Say(context, complete ? To::Player : To::Problem, "%s: %s (%u put in the stash, %u taken out)", complete ? "Recalled" : "Partly recalled",
		Describe(context, saved).c_str(), Num(deposited), Num(withdrawn));

	GameState after;
	if (!ReadGame(context, saved, after)) {
		Say(context, To::Problem, "Could not check the item counts after the recall.");
		return;
	}
	for (const auto& [classId, total] : Totals(after.state)) {
		const auto old = before.find(classId);
		if (old != before.end() && old->second != total) {
			Say(context, To::Problem, "COUNT MISMATCH for class %u: %u before, %u after. Please stop and report this.", classId, old->second, total);
		}
	}
}

void __cdecl RunRecall(const PluginContext* context, void*) noexcept {
	Recall(context);
	busy = false;
}

// ---- User input (UI thread) ----

void StartRecall(const PluginContext* context) noexcept {
	if (busy.exchange(true)) return;
	const auto result = threads->runOnGameThread(context, RunRecall, nullptr);
	if (result == D2RL::Threads::Result::Success) return;
	busy = false;
	Say(context, To::Problem, "Not recalled. This works only in a game that you host (result %u).", Num(result));
}

// ---- Buttons and their tooltips (UI thread) ----
//
// A button is never disabled, because the game shows no tooltip on a disabled button.
// Like the vendor's Repair All, it can always be clicked, and its tooltip says why a
// click would do nothing.
//
// The stash has its own cube area on the gems, runes and materials tabs. The game
// makes it available only while the cube is in the inventory, so its button follows.

namespace Wid = D2RL::Widgets;

constexpr uint32_t CubeCode      = Items::MakeItemCode("box");
constexpr uint32_t ButtonCheckMs = 100;
constexpr char     ReadyTooltip[] = "Recall last ingredients";

// The mouse and controller buttons of a panel are never in the same layout, so there is at most one.
struct Button {
	const char*       names[2];
	Wid::WidgetHandle widget = Wid::InvalidHandle;
	std::string       tooltip;     // As last set on the widget.
	std::string       lastLogged;
	bool              reportedMissing = false;
};

Button cubeButton { .names = { "recuber/RecallCube", "recuber/RecallCubePad" }, .tooltip = {}, .lastLogged = {} };
Button stashButton { .names = { "recuber/RecallStash", "recuber/RecallStashPad" }, .tooltip = {}, .lastLogged = {} };

struct ButtonSearch {
	const Button*                  button = nullptr;
	std::vector<Wid::WidgetHandle> panels;
	Wid::WidgetHandle              found = Wid::InvalidHandle;
};

auto __cdecl CollectPanel(const PluginContext*, const Wid::WidgetInfo* info, void* userData) noexcept -> Wid::Visit {
	if (info->widget != Wid::InvalidHandle) static_cast<ButtonSearch*>(userData)->panels.push_back(info->widget);
	return Wid::Visit::Continue;
}

auto __cdecl MatchButton(const PluginContext*, const Wid::WidgetInfo* info, void* userData) noexcept -> Wid::Visit {
	auto& search = *static_cast<ButtonSearch*>(userData);
	// The first name is a prefix of the second.
	const char* prefix = search.button->names[0];
	if (info->widget == Wid::InvalidHandle || std::strncmp(info->name, prefix, std::strlen(prefix)) != 0) return Wid::Visit::Continue;
	search.found = info->widget;
	return Wid::Visit::Stop;
}

auto FindButton(const PluginContext* context, Button& button) noexcept -> bool {
	if (button.widget != Wid::InvalidHandle) return true;
	ButtonSearch search { .button = &button, .panels = {} };
	uint32_t     count       = 0;
	const auto   panelResult = widgets->forEachChildWidget(context, Wid::InvalidHandle, CollectPanel, &search, &count);
	for (const auto panel : search.panels) {
		for (const char* name : button.names) {
			if (widgets->findWidget(context, panel, name, &search.found) == Wid::Result::Success) break;
			search.found = Wid::InvalidHandle;
		}
		if (search.found == Wid::InvalidHandle) (void)widgets->forEachChildWidget(context, panel, MatchButton, &search, &count);
		if (search.found == Wid::InvalidHandle) continue;
		button.widget = search.found;
		button.tooltip.clear();
		return true;
	}
	if (!button.reportedMissing) Say(context, To::Debug, "%s not found: panel list result=%u, panels=%u", button.names[0], Num(panelResult), Num(search.panels.size()));
	button.reportedMissing = true;
	return false;
}

auto __cdecl MatchCube(const PluginContext*, const Items::ItemInfo* item, void* userData) noexcept -> Inv::IterationAction {
	if (item->code != CubeCode) return Inv::IterationAction::Continue;
	*static_cast<bool*>(userData) = true;
	return Inv::IterationAction::Stop;
}

auto CubeInInventory(const PluginContext* context) noexcept -> bool {
	D2RL::PlayerHandle player = D2RL::InvalidPlayerHandle;
	if (inventory->getLocalPlayer(context, &player) != Inv::Result::Success) return false;
	bool                  found = false;
	const Inv::ItemFilter filter { .structSize = Inv::ItemFilterSize, .containerMask = Items::ContainerBit(Items::ItemContainer::Inventory) };
	return inventory->forEachInventoryItem(context, player, &filter, MatchCube, &found) == Inv::Result::Success && found;
}

// Says why a click would do nothing, or gives an empty string.
auto ButtonObstacle(const PluginContext* context) -> std::string {
	D2RL::Units::SessionInfo session { .structSize = D2RL::Units::SessionInfoSize };
	if (units->getSessionInfo(context, &session) == D2RL::Units::Result::Success && session.role == D2RL::Units::SessionRole::MultiplayerClient) {
		return "Recall works only in a game that you host.";
	}
	const recuber::RecipeSet saved = SavedSet();
	GameState                game;
	// If the client's copy cannot be read, show the normal tooltip. The recall itself checks everything again.
	if (!ReadGame(context, saved, game)) return {};
	return Obstacle(context, game, recuber::MakePlan(saved, game.state), saved);
}

void UpdateButton(const PluginContext* context, Button& button, bool visible) noexcept {
	if (!FindButton(context, button)) return;
	// Set the state every time, because the game rebuilds a panel when it opens.
	auto              result   = widgets->setWidgetVisible(context, button.widget, visible);
	const std::string obstacle = visible ? ButtonObstacle(context) : std::string();
	if (visible && result == Wid::Result::Success) {
		const std::string tooltip = obstacle.empty() ? ReadyTooltip : obstacle;
		if (tooltip != button.tooltip) {
			result = widgets->setTooltipText(context, button.widget, tooltip.c_str());
			if (result == Wid::Result::Success) button.tooltip = tooltip;
		}
	}
	if (result != Wid::Result::Success) button.widget = Wid::InvalidHandle;

	const std::string state = !visible ? "hidden" : obstacle.empty() ? "ready" : "blocked: " + obstacle;
	if (state == button.lastLogged) return;
	button.lastLogged = state;
	Say(context, To::Debug, "%s is %s (result %u)", button.names[0], state.c_str(), Num(result));
}

void UpdateButtons(const PluginContext* context, uint64_t openPanels, const D2RL::Panels::ContainerView& view) noexcept {
	using D2RL::Panels::ContainerKind;
	if ((openPanels & (uint64_t { 1 } << Num(D2RL::Panels::StockPanel::HoradricCube))) != 0) UpdateButton(context, cubeButton, true);
	if (view.kind == ContainerKind::None || view.kind == ContainerKind::Vendor) return;
	UpdateButton(context, stashButton, view.kind == ContainerKind::AdvancedStash && CubeInInventory(context));
}

// Reacts at once to a tab change, so the button does not flash on the wrong tab.
void __cdecl OnUiState(const PluginContext* context, const D2RL::Panels::UiStateEvent* event, void*) noexcept {
	if (event->change == D2RL::Panels::UiChange::PanelOpened) {
		// A rebuilt panel has the tooltip from the layout again.
		cubeButton.tooltip.clear();
		stashButton.tooltip.clear();
	}
	if (event->container != nullptr && event->state != nullptr) UpdateButtons(context, event->state->openStockPanels, *event->container);
}

// Catches everything else that changes while a panel is open, such as items moving.
void __cdecl OnClientUpdate(const PluginContext* context, const D2RL::Threads::ClientUpdateEvent*, void*) noexcept {
	D2RL::Panels::UiState       state { .structSize = D2RL::Panels::UiStateSize };
	D2RL::Panels::ContainerView view { .structSize = D2RL::Panels::ContainerViewSize };
	if (panels->getUiState(context, &state) != D2RL::Panels::Result::Success || panels->getContainerView(context, &view) != D2RL::Panels::Result::Success) return;
	UpdateButtons(context, state.openStockPanels, view);
}

auto __cdecl OnUiMessage(const PluginContext* context, const D2RL::SharedEvents::UiMessageEvent* event, void*) noexcept -> D2RL::SharedEvents::UiMessageAction {
	using D2RL::SharedEvents::UiMessageAction;
	if (event->target == nullptr || event->command == nullptr || event->text == nullptr) return UiMessageAction::Continue;
	if (std::strcmp(event->target, "PanelManager") != 0 || std::strcmp(event->command, "OpenPanel") != 0) return UiMessageAction::Continue;
	if (std::strncmp(event->text, ClickPrefix, sizeof(ClickPrefix) - 1) != 0) return UiMessageAction::Continue;
	Say(context, To::Debug, "Button pressed: %s", event->text);
	StartRecall(context);
	return UiMessageAction::Consume;
}

void __cdecl OnFocusChanged(const PluginContext* context, const D2RL::Widgets::UiFocusEvent* event, void*) noexcept {
	const auto& focused = event->focus->focused;
	const auto& hovered = event->focus->hovered;
	if ((event->changed & D2RL::Widgets::FocusChangedFocused) != 0) {
		const bool ours = std::strstr(focused.widgetName, "recuber") != nullptr;
		Say(context, To::Debug, "%sfocus: panel='%s' widget='%s'", ours ? "RECUBER BUTTON HAS " : "", focused.panelName, focused.widgetName);
	}
	if ((event->changed & D2RL::Widgets::FocusChangedHovered) != 0 && std::strstr(hovered.widgetName, "recuber") != nullptr) {
		Say(context, To::Debug, "hover: panel='%s' widget='%s'", hovered.panelName, hovered.widgetName);
	}
}

auto Command(D2R::Game::Client*, const D2RL::ConsoleCommandContext* command, void*) noexcept -> D2RL::ConsoleCommandResult {
	Say(command->plugin, To::Player, "Saved for recall: %s", Describe(command->plugin, SavedSet()).c_str());
	return D2RL::ConsoleCommandResult::Handled;
}

// ---- Loading ----

auto ReadSetting(const PluginContext* context, const char* key, D2RL::Config::ValueType type, D2RL::Config::Value& value) noexcept -> bool {
	const D2RL::PluginApi* api = context->GetApi();
	if (!D2RL::HasPluginApiField(api, D2RL::PluginApiReadConfigValueFieldEnd) || api->readConfigValue == nullptr) return false;
	value             = { .structSize = D2RL::Config::ValueSize };
	const auto result = api->readConfigValue(context, key, type, &value);
	if (result == D2RL::Config::Result::Success) return true;
	Say(context, To::Log, "Using the default for %s (result %u).", key, Num(result));
	return false;
}

auto ReadInt(const PluginContext* context, const char* key, int fallback) noexcept -> int {
	D2RL::Config::Value value {};
	if (!ReadSetting(context, key, D2RL::Config::ValueType::Integer, value)) return fallback;
	if (value.integer >= -10'000 && value.integer <= 10'000) return static_cast<int>(value.integer);
	Say(context, To::Log, "Using the default for %s, because the value is out of range.", key);
	return fallback;
}

auto ReadBool(const PluginContext* context, const char* key, bool fallback) noexcept -> bool {
	D2RL::Config::Value value {};
	return ReadSetting(context, key, D2RL::Config::ValueType::Bool, value) ? value.boolean != 0 : fallback;
}

void AddButton(const PluginContext* context, const char* id, D2RL::Panels::StockPanel panel, D2RL::Panels::ChildLayoutFlags input, int x, int y) noexcept {
	char json[768];
	const int length = std::snprintf(json, sizeof(json), R"json({
	"type": "ButtonWidget", "name": "recuber/%s",
	"fields": {
		"rect": { "x": %d, "y": %d, "scale": 0.7 },
		"filename": "PANEL\\Vendors\\Gambling_Refresh_Button",
		"tooltipString": "Recall last ingredients",
		"hoveredFrame": 2,
		"onClickMessage": "PanelManager:OpenPanel:recuber/%s"
	}
})json", id, x, y, id);
	char path[128];
	std::snprintf(path, sizeof(path), "data/global/ui/layouts/recuber/%shd.json", id);
	const D2RL::Resources::ResourceRegistration resource {
		.structSize = D2RL::Resources::ResourceRegistrationSize,
		.path       = path,
		.bytes      = json,
		.byteCount  = static_cast<uint64_t>(length),
	};
	D2RL::Resources::RegistrationHandle resourceHandle = D2RL::Resources::InvalidHandle;
	const auto                          resourceResult = resources->registerResource(context, &resource, &resourceHandle);

	const D2RL::Panels::ChildLayoutRegistration child {
		.structSize = D2RL::Panels::ChildLayoutRegistrationSize,
		.flags      = input,
		.stockPanel = panel,
		.localId    = id,
	};
	D2RL::Panels::ChildLayoutHandle childHandle = D2RL::Panels::InvalidChildLayoutHandle;
	const auto                      childResult = panels->registerChildLayout(context, &child, &childHandle);
	const bool added = resourceResult == D2RL::Resources::Result::Success && childResult == D2RL::Panels::Result::Success;
	Say(context, added ? To::Debug : To::Problem, "Button %s at (%d,%d): resource result %u, layout result %u", id, x, y, Num(resourceResult), Num(childResult));
}

template <typename Service>
auto Query(const PluginContext* context, const Service*& service, const char* name) noexcept -> bool {
	const auto result = context->QueryService(&service);
	if (result != D2RL::ServiceQueryResult::Success || service == nullptr) {
		Say(context, To::Log, "The %s service is not available (result %u).", name, Num(result));
		return false;
	}
	return true;
}

auto LoadServices(const PluginContext* context) noexcept -> bool {
	if (!Query(context, inventory, "inventory") || !Query(context, items, "item") || !Query(context, threads, "thread") || !Query(context, units, "unit")
		|| !Query(context, interactions, "item interaction") || !Query(context, lifecycle, "lifecycle") || !Query(context, events, "shared event")
		|| !Query(context, widgets, "widget") || !Query(context, panels, "panel") || !Query(context, resources, "resource")
		|| !Query(context, gameRules, "game rule") || !Query(context, localization, "localization")) {
		return false;
	}
	const bool complete = D2RL::HasInventoryServiceField(inventory, D2RL::InventoryServiceAdvancedStashFieldEnd) && inventory->getLocalPlayer != nullptr
	                   && inventory->forEachInventoryItem != nullptr && inventory->getAdvancedStashClass != nullptr
	                   && inventory->getAdvancedStashEntry != nullptr && inventory->getContainerInfo != nullptr && inventory->getCursorItem != nullptr
	                   && D2RL::HasItemServiceField(items, D2RL::ItemServiceHostActionsFieldEnd) && items->executeExistingItemTransaction != nullptr
	                   && items->withdrawAdvancedStashItem != nullptr
	                   && D2RL::HasThreadServiceField(threads, D2RL::ThreadServiceUnregisterCallbackFieldEnd) && threads->registerClientUpdateCallback != nullptr && threads->runOnUiThread != nullptr && threads->runOnGameThread != nullptr
	                   && D2RL::HasUnitServiceField(units, D2RL::UnitServiceGetSessionInfoFieldEnd) && units->handleFromPlayer != nullptr
	                   && units->getUnitInfo != nullptr && units->getSessionInfo != nullptr
	                   && D2RL::HasGameRuleServiceField(gameRules, D2RL::GameRuleServiceIsTownLevelFieldEnd) && gameRules->isTownLevel != nullptr
	                   && D2RL::HasLocalizationServiceField(localization, D2RL::LocalizationServiceRequiredSize) && localization->getStringByKey != nullptr
	                   && D2RL::HasItemInteractionServiceField(interactions, D2RL::ItemInteractionServiceCubeOutputFieldEnd)
	                   && interactions->registerCubeListener != nullptr && interactions->registerCubeOutputListener != nullptr
	                   && D2RL::HasLifecycleServiceField(lifecycle, D2RL::LifecycleServiceRegisterHostGameListenerFieldEnd)
	                   && lifecycle->registerHostGameListener != nullptr
	                   && D2RL::HasSharedEventServiceField(events, D2RL::SharedEventServiceRequiredSize) && events->registerUiMessageListener != nullptr
	                   && D2RL::HasWidgetServiceField(widgets, D2RL::WidgetServiceForEachChildWidgetFieldEnd) && widgets->findWidget != nullptr
	                   && widgets->setWidgetVisible != nullptr && widgets->setTooltipText != nullptr
	                   && widgets->forEachChildWidget != nullptr && widgets->registerUiFocusListener != nullptr
	                   && D2RL::HasPanelServiceField(panels, D2RL::PanelServiceRegisterUiStateListenerFieldEnd) && panels->registerUiStateListener != nullptr
	                   && panels->getContainerView != nullptr && panels->getUiState != nullptr && panels->registerChildLayout != nullptr
	                   && D2RL::HasResourceServiceField(resources, D2RL::ResourceServiceRequiredSize) && resources->registerResource != nullptr;
	if (!complete) context->LogError("This D2RLoader version lacks functions that Recuber needs. Use 1.4.2 or newer.");
	return complete;
}

auto RegisterListeners(const PluginContext* context) noexcept -> bool {
	const D2RL::SharedEvents::UiMessageListener clicks { .structSize = D2RL::SharedEvents::UiMessageListenerSize, .callback = OnUiMessage };
	D2RL::SharedEvents::ListenerHandle          clickHandle {};
	const auto                                  clickResult = events->registerUiMessageListener(context, &clicks, &clickHandle);

	const D2RL::Widgets::UiFocusListener focus { .structSize = D2RL::Widgets::UiFocusListenerSize, .callback = OnFocusChanged };
	D2RL::Widgets::UiFocusListenerHandle focusHandle {};
	const auto                           focusResult = widgets->registerUiFocusListener(context, &focus, &focusHandle);

	const D2RL::Panels::UiStateListener view { .structSize = D2RL::Panels::UiStateListenerSize, .callback = OnUiState };
	D2RL::Panels::UiStateListenerHandle viewHandle {};
	const auto                          viewResult = panels->registerUiStateListener(context, &view, &viewHandle);

	const D2RL::Threads::ClientUpdateCallbackRegistration update {
		.structSize    = D2RL::Threads::ClientUpdateCallbackRegistrationSize,
		.minIntervalMs = ButtonCheckMs,
		.callback      = OnClientUpdate,
	};
	D2RL::Threads::CallbackHandle updateHandle {};
	const auto                    updateResult = threads->registerClientUpdateCallback(context, &update, &updateHandle);

	// A high priority, to see the cube before another plugin can change it.
	const Cube::CubeListener transmute { .structSize = Cube::CubeListenerSize, .priority = 1000, .callback = OnTransmute };
	Cube::ListenerHandle     transmuteHandle {};
	const auto               transmuteResult = interactions->registerCubeListener(context, &transmute, &transmuteHandle);

	const Cube::CubeOutputListener output { .structSize = Cube::CubeOutputListenerSize, .callback = OnTransmuteOutput };
	Cube::ListenerHandle           outputHandle {};
	const auto                     outputResult = interactions->registerCubeOutputListener(context, &output, &outputHandle);

	namespace Life = D2RL::Lifecycle;
	const Life::HostGameListener game {
		.structSize = Life::HostGameListenerSize,
		.events     = Life::HostEventBit(Life::HostEventKind::HostGameStarted) | Life::HostEventBit(Life::HostEventKind::HostGameEnding),
		.callback   = OnHostGame,
	};
	Life::ListenerHandle gameHandle {};
	const auto           gameResult = lifecycle->registerHostGameListener(context, &game, &gameHandle);

	Say(context, To::Debug, "Listeners: click=%u focus=%u view=%u update=%u transmute=%u output=%u game=%u (0 is success)", Num(clickResult), Num(focusResult), Num(viewResult), Num(updateResult),
		Num(transmuteResult), Num(outputResult), Num(gameResult));
	const bool registered = clickResult == D2RL::SharedEvents::Result::Success && transmuteResult == Cube::Result::Success
	                     && outputResult == Cube::Result::Success && gameResult == Life::Result::Success && viewResult == D2RL::Panels::Result::Success
	                     && updateResult == D2RL::Threads::Result::Success;
	if (!registered) context->LogError("Recuber could not register its listeners. Set debug = true for details.");
	return registered;
}

} // namespace

D2RL_PLUGIN_EXPORT auto D2RLoaderGetPluginInfo() noexcept -> const D2RL::PluginInfo* {
	return &Info;
}

D2RL_PLUGIN_EXPORT auto D2RLoaderLoadPlugin(const D2RL::PluginContext* context) noexcept -> bool {
	if (context == nullptr) return false;
	debug = ReadBool(context, "recuber.debug", false);
	if (!ReadBool(context, "recuber.enabled", true)) {
		Say(context, To::Log, "Recuber is turned off in its config (enabled = false).");
		return true;
	}
	if (!LoadServices(context) || !RegisterListeners(context)) return false;

	using D2RL::Panels::ChildLayoutFlags;
	using D2RL::Panels::StockPanel;
	AddButton(context, "RecallCube", StockPanel::HoradricCube, ChildLayoutFlags::KeyboardMouseOnly, ReadInt(context, "recuber.cube_x", 648),
		ReadInt(context, "recuber.cube_y", 986));
	AddButton(context, "RecallStash", StockPanel::Stash, ChildLayoutFlags::KeyboardMouseOnly, ReadInt(context, "recuber.stash_x", 648),
		ReadInt(context, "recuber.stash_y", 1256));
	AddButton(context, "RecallCubePad", StockPanel::HoradricCube, ChildLayoutFlags::ControllerOnly, ReadInt(context, "recuber.cube_pad_x", 717),
		ReadInt(context, "recuber.cube_pad_y", 899));
	AddButton(context, "RecallStashPad", StockPanel::Stash, ChildLayoutFlags::ControllerOnly, ReadInt(context, "recuber.stash_pad_x", 648),
		ReadInt(context, "recuber.stash_pad_y", 1256));

	const D2RL::ConsoleCommandRegistration command {
		.registrationSize = D2RL::ConsoleCommandRegistrationSize,
		.name             = "recuber",
		.description      = "Show the ingredients that Recuber has saved.",
		.callback         = Command,
		.usage            = "recuber",
	};
	if (!context->RegisterConsoleCommand(command)) return false;
	Say(context, To::Log, "Recuber %s is ready.", Info.version);
	return true;
}

D2RL_PLUGIN_EXPORT void D2RLoaderUnloadPlugin() noexcept {}
