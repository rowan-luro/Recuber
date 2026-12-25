# Recuber: D2RLoader plugin brief

Build a D2RLoader plugin (Windows x64 DLL, C++20) for Diablo II: Resurrected. It adds a button next to the cube, in the stash and in the Horadric Cube panel, that refills the cube with the stackable ingredients from the last successful transmute.

"D2RLoader" here means the mod loader at https://d2rloader.net, not the multiboxing launchers with the same name.

The API notes below came from reading the SDK headers. Nothing has been run in game yet. **If this brief and the headers disagree, follow the headers and tell me.**

## Behaviour

**Stackable** means any item the Advanced Stash accepts: the gems, runes and materials tabs. Ask the SDK; do not hardcode item codes, so modded items work too.

### Remember

- After each successful transmute, save the stackable ingredients as `item class -> count`.
- Ignore non-stackable ingredients such as equipment, jewels and charms.
- If the transmute used no stackables, keep the previous saved set.
- A failed or rejected transmute must not change the saved set.
- Version 1 keeps the set in memory only. Clear it when the game session or character changes.

### Recall (button click)

1. Check everything first. If any check fails, move nothing.
2. Deposit the stackables that the saved set does not need into the Advanced Stash. This includes any count above the saved count.
3. Withdraw only what is missing from the saved set into the cube.

Moving only the difference means fewer moves, and an ingredient already in the cube can stay there when its stash slot is full.

**Never use the cursor.** No step may pick an item up, even briefly.

**Never move, consume or alter a non-stackable item.** Leave it where it is. Never search the personal stash or normal shared tabs.

### Checks before moving anything

- There is a saved set.
- For each class, stash count plus count already in the cube covers the saved count.
- The set fits in the cube around the items that will stay there. Count cells freed by deposits.
- The cursor is empty. The plugin never uses the cursor, so this is only a precaution.
- No recall is already running.

When a check fails, a click moves nothing and the tooltip says why. Do not grey out or disable the button: the game shows no tooltip on a disabled button, and the vendor's Repair All is always clickable too.

Recall is allowed only in town. This is a fixed rule, not a setting, so that nobody can restock from the stash in the field.

### Edge cases

| Case | Expected result |
|---|---|
| Reroll: grand charm + 3 perfect gems | Charm stays in the cube, 3 gems are refilled |
| Craft: base item + jewel + rune + gem | Only the rune and gem are refilled; the crafted item stays until the player moves it |
| Rune upgrade | The new rune is deposited, the old ingredients are refilled |
| Output's stash slot is full | Leave that item in the cube; continue if the set still fits |
| Cube already holds exactly the saved set | Do nothing |
| Cube holds part of the saved set | Keep that part and withdraw the rest |
| A move fails partway | Stop and log it. Do not retry blindly or create replacement items. Clicking again should recover safely |

### Out of scope for version 1

- A list of saved recipes to choose from. This is a likely future feature. Keeping ingredients that the chosen set can reuse will matter most there, since a normal transmute usually leaves nothing reusable in the cube.
- Auto-transmute or repeat crafting
- TCP/IP guests (see "Multiplayer")
- Saving the set between sessions
- Battle.net play

## Setup

- SDK: https://github.com/D2RLoader/PluginSDK, version 0.6.0, plugin ABI 5. The commit reviewed was `0b8f35a75278d2c83b499c06bb6641fd69c3e8b5`; pin it.
- Needs D2RLoader 1.4.2 or newer. The test install has 1.4.2-beta.
- Build machine: Linux, with the game running through Proton.
- Build tools: MinGW-w64, CMake 3.29+, Ninja. The SDK lists only MSVC and clang-cl as supported, so Phase 0 must show that a MinGW build loads. If it does not, switch to clang-cl.
- Link `D2RLPlugin::D2RLPlugin` and include `<D2RLPlugin/api.h>`.
- Embed the ABI manifest with an `.rc` file, as `examples/hello-console` does.
- Install the DLL in `<game>/d2rloader/plugins/`. Logs go to `<game>/d2rloader/logs/<plugin-id>.log`, and load failures to `d2rloader.log`.
- Plugin ID: `recuber`. DLL: `d2rl-recuber.dll`. Role: `PluginFlags::Shared`.

Read these before coding:

- `README.md` and `examples/README.md`
- `examples/hello-console`: exports and manifest
- `examples/ui-panel`: registering an embedded layout resource
- `examples/item-transaction`: inventory listing and game-thread work
- `examples/input-action`: action bindings, if the controller needs one
- `include/D2RLPlugin/`: `inventory.h`, `item.h`, `item_interactions.h`, `panels.h`, `widgets.h`, `shared_events.h`, `threads.h`, `network.h`, `client_commands.h`, `input.h`

No SDK example uses the stash withdrawal, stash deposit, cube output or child layout calls. Phase 1 is the first real test of them.

## Suggested design

Use public SDK services only. **No native hooks, memory patches or hardcoded game addresses** unless I agree first.

| Need | SDK call | Thread |
|---|---|---|
| Snapshot ingredients | `ItemInteractionService::registerCubeListener` | Host game |
| Confirm success | `ItemInteractionService::registerCubeOutputListener` | Host game |
| List cube items | `InventoryService::forEachInventoryItem`, `Cube` container mask | UI or game |
| Is it stackable? | `InventoryService::getAdvancedStashClass` | UI or game |
| Stash count and capacity | `InventoryService::getAdvancedStashEntry` | UI or game |
| Free cube cells | `InventoryService::getContainerInfo` | UI or game |
| Deposit, first choice | `ItemService::executeExistingItemTransaction`, `Place` to `AdvancedStash` | Host game |
| Deposit, second choice | `NetworkService::sendClientCommand`, `AdvancedStashMove` (`0x63`) | UI, asynchronous |
| Withdraw | `ItemService::withdrawAdvancedStashItem`, target `Cube` | Host game |
| Add the button | `PanelService::registerChildLayout`, `StockPanel::HoradricCube` | UI, during load |
| Receive the click | `SharedEventService::registerUiMessageListener` | UI |
| Say why a recall is not possible | `WidgetService::setTooltipText` | UI |
| Controller focus | `WidgetService::getUiFocus`, `focusWidget` | UI |
| Hold binding, if needed | `InputService::registerAction`, `ActionContext::Panel` | Any; callback on UI |
| Switch threads | `ThreadService::runOnGameThread` and `runOnUiThread` | Any |

### Remembering a transmute

1. The cube listener runs before the recipe lookup. Take a pending snapshot of the stackables. Leave `action` unchanged.
2. The output listener runs only after a stock recipe completes. If the player matches, promote the pending snapshot to the saved set.
3. A new transmute replaces any unconfirmed snapshot.

Transmutes handled by another plugin may not raise the output event. Accept that in version 1.

### Depositing from the cube

**Do not use `InventoryService::requestItemMove` for deposits.** It moves the item through the cursor in two commands, and a failure between them can leave the item there.

Try these routes in order. Neither is confirmed for the cube.

1. **`executeExistingItemTransaction`** with one `Place` operation per item, target `AdvancedStash`. The whole batch runs in one call, and D2RLoader tries to restore the items if a move fails. The headers do not say whether `Place` accepts `AdvancedStash`.
2. **The game's `AdvancedStashMove` command** (`0x63`, subcommand 0) through `sendClientCommand`.
   - The headers describe the inventory (`param2` = 0) and shared stash pages as sources. They do not mention the cube.
   - `param1`, the position, uses an unpublished format. Do not guess it. Log the bytes of a real Ctrl+Shift deposit, from the cube if the game allows it, and copy what the game sends.
   - `Success` only means that the command was sent. Confirm the deposit from the real cube and stash state.
3. **If both fail, stop and report.** The likely fallback is a `Move` transaction that puts leftovers in the inventory. That would change the recall behaviour and add an inventory space check, so agree it first.

### Running a recall

With the transaction route:

1. **UI thread:** run the checks, set the busy flag and switch to the game thread.
2. **Game thread:** repeat the checks, deposit the surplus as one batch, then withdraw the missing items one at a time. Do all of this in one callback. Stop at the first failure.
3. **UI thread:** clear the busy flag and refresh the button.

With the `0x63` route, deposits are sent from the UI thread. Wait until the cube and stash show the result, with a time limit, before switching to the game thread to withdraw. Never resend a command because it seems to have failed.

Notes from the headers:

- `withdrawAdvancedStashItem` takes a class ID and works only in a local game or on the TCP/IP host. Each call creates one item, so withdraw one at a time.
- `getAdvancedStashEntry` can fall back to a previous season's remove-only tab. Check its flags before depositing.
- `Busy` can mean that another operation is still pending. Read the real state again before any later attempt.
- Set every `structSize`. Check service fields and function pointers before use, since these calls are new in 0.6.0.
- In host code, set `ItemPlace.owner` to the player; zero is invalid there.
- Do not hold SDK event pointers after their callback returns.

### Button layout

- Register the JSON as a resource at `data/global/ui/layouts/recuber/<localId>hd.json`. Its root widget must be named `recuber/<localId>`.
- Use a `ButtonWidget` with a stock sprite. `PANEL\\Horadric_Cube\\TransmuteButton` is used by the Transmute button; `PANEL\\Vendors\\RepairAll_Button` is another stock option.
- In the stock HD layouts, Transmute is 117 x 116 px at (520, 969) in the cube panel and (520, 1239) in the stash. With a controller it is at (589, 882) in the cube panel and (520, 1239) in the stash.
- The recall button sits to its right, centred on the same line, in all four layouts. It is the stock `PANEL\\Vendors\\Gambling_Refresh_Button` at 70% size (81 px), which fits between Transmute and the panel's border. This is the final icon.
- Make the position configurable, because mods move this panel.
- One existing plugin sets `onClickMessage` to `PanelManager:OpenPanel:<plugin-id>/<action>`, then catches and consumes it in the UI message listener. Try that pattern.
- Tooltip: "Recall last ingredients".
- The layout is registered during load, so a position change needs a game restart.

### Stash button

**The stash is the main place for this button.** It must appear beside the embedded cube on the gems, runes and materials tabs. The cube panel button stays as well.

- Register one child layout on `StockPanel::Stash`, for mouse and keyboard.
- Show it only while `ContainerView::kind` is `AdvancedStash`, using `PanelService::registerUiStateListener` and `WidgetService::setWidgetVisible`. Hide it on the personal and shared tabs.
- Also hide it while the cube is not in the inventory. The game's own cube area in the stash is unavailable then.
- One button should cover all three tabs. Confirm this in game, and that switching tabs shows and hides it correctly.
- Give it its own configurable position, because mods move this panel too.

### Controller support

Version 1 must work with a controller in both places the cube appears: the standalone cube panel, and the cube embedded in the stash.

- A child layout can appear in controller layouts. Use `ChildLayoutFlags::ControllerOnly` for a separate controller version, with its own position.
- The embedded cube may need a second child layout on `StockPanel::Stash`.
- The headers do not say whether the D-pad can reach a child-layout button. Phase 1 must find out.
- **If the button cannot be focused,** propose a hold binding: an action limited to the cube or stash panel that runs a recall after its button is held for a set time. Actions report press and release, so the plugin can time the hold. The default binding cannot use Start or Select. Agree the button and hold time first.

## Build in this order

Stop after each phase, tell me what to test in game, and wait for my result.

**Phase 0: toolchain.** Build the SDK's `hello-console` example with MinGW and load it in game.

**Phase 1: prove the risky parts.** Make a minimal plugin whose cube button:

- withdraws one El rune (`r01`) from the stash into the cube if the cube has none
- deposits it back if the cube has one

Test the deposit routes separately and in the order given in "Depositing from the cube". Log the route, the result code, and the cube and stash counts before and after.

This must answer:

1. Does the button appear and receive clicks?
2. Which deposit route works from the cube, if any?
3. Do deposits and withdrawals work with **only the cube panel open**, including away from the stash?
4. Do the cube and stash counts update on screen straight away?
5. Are the counts still correct after saving, exiting and rejoining?
6. With a controller, does the button appear, take focus and respond to a press? Test the standalone cube and the cube embedded in the stash separately.

If no deposit route works, or question 3 fails, stop and give me options. For question 3, one option is to put the button on the stash panel. If question 6 fails on focus, propose the hold binding.

Results on 25 December 2026 (D2RLoader 1.4.2-beta):

- The mouse button appears and receives clicks.
- `Place` to `AdvancedStash` works from the cube, so the `0x63` route is not needed.
- Deposits and withdrawals work with only the cube open, including outside town. (Recall itself is now limited to town by rule.)
- Counts stayed correct after saving, exiting and rejoining.
- **Not tested yet:** everything in question 6. Controller tests are postponed until a controller is available, but are still required for version 1.

**Phase 2: remember.** Add both cube listeners. Log each saved set and add a console command to print it.

**Phase 3: recall.** Add the stash button, then the full checks, deposits and withdrawals. Recall must work the same from the stash and the cube panel.

**Phase 4: finish.** Add tooltips that explain a blocked recall, the town rule, configuration, clear log messages and a README.

## Configuration

A TOML file, using the SDK's embedded config support (`examples/config-file`):

- `enabled` (default `true`)
- `cube_x`, `cube_y`
- `stash_x`, `stash_y`
- `cube_pad_x`, `cube_pad_y`
- `stash_pad_x`, `stash_pad_y`
- `debug` (default `false`): write extra details to the log. The controller tests need it, because it logs focus changes.

## Tests

Put the decision logic (what to save, what is missing, what fits) in plain functions with no SDK calls, and unit test them.

In-game checklist, using a backed-up test character:

- [ ] 3 matching runes, transmute, recall, transmute again
- [ ] 3 matching gems, same loop
- [ ] Grand charm reroll: charm untouched, gems refilled
- [ ] Craft with a jewel: only the rune and gem return
- [ ] Failed transmute: saved set unchanged
- [ ] Not enough stock: the tooltip says so, nothing moves
- [ ] Outside town: the tooltip says so, nothing moves
- [ ] `enabled = false` with a controller: no button, no key legend, and no binding does anything
- [ ] Unrelated equipment in the cube: untouched
- [ ] Not enough cube space: nothing moves
- [ ] Item on the cursor: nothing moves
- [ ] Stash button: shown on the gems, runes and materials tabs, hidden on the others, and hidden everywhere while the cube is not in the inventory
- [ ] Stash button: recall works from each of the three tabs
- [ ] No recall ever puts an item on the cursor
- [ ] Part of the set already in the cube: only the missing items are withdrawn
- [ ] Controller, standalone cube: recall works
- [ ] Controller, cube embedded in the stash: recall works
- [ ] Rapid double-click: only one recall runs
- [ ] Output's stash slot full: item stays in the cube
- [ ] Close the cube during a recall: nothing lost or duplicated
- [ ] Save, exit and rejoin: total item counts correct

**Any lost or duplicated item is a release blocker.**

## Multiplayer

Version 1 supports single-player and the host's own character in TCP/IP games. On a guest, a click moves nothing and the tooltip says why. A guest version would need a network message to a host running the plugin, or a client-only design.

## Reference plugins

Use these to learn patterns. Check each licence before copying code.

- https://github.com/MadMike616/ultimate-scrapper: cube button and item transactions (MIT)
- https://github.com/MadMike616/d2rl-rune-gem-quick-upgrade: similar withdraw, craft and deposit flow. It targets SDK 0.5.0 and uses hardcoded game addresses, so do not copy that approach
- https://github.com/Pyre-Flies/D2R-Mods, `plugins/inventory-deposit`: child-layout button, click handling and greying. Its licence is restrictive, so do not copy code

## Working rules

- Never use the cursor, and never use `requestItemMove` for deposits.
- No native hooks, memory patches or hardcoded game addresses without my approval.
- Confirm every SDK name and signature in the headers before using it.
- Say plainly what you have compiled and what still needs an in-game test.
- Remind me to back up my saves before Phase 1.
