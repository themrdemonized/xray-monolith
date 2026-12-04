# Item instance records

---

## Intro

Every inventory item (weapons, outfits, helmets, artefacts, anything with an inventory item
on the server side) can carry its own **instance record**. It holds changes that apply to
that one item and nobody else, and it is saved with the item:

- **Overrides.** Replace the value of a config key, or add a key the item's section doesn't
  have.
- **State values.** Saved key/value pairs that never touch the config. Use them for per-item
  data such as a battery charge or a mod's own flags.
- **Modifiers.** Stack flat and percentage changes on numeric keys: `rpm +10%`,
  `hit_power +0.05`.

The engine turns the record into a **generated section** named `<base>_i<id>`, for example
`[wpn_ak74_i4711]`. It is a full copy of the item's base section with the overrides and
modifiers applied. The item's `Load` reads that section instead of the base one, and scripts
can read it with the usual `ini_sys` functions.

```lua
local w = db.actor:active_item()
w:set_override("rpm", 750)                               -- this one gun fires faster
w:add_modifier("my_mod:barrel", "fire_distance", 0.1, "pct")
print(ini_sys:r_float_ex(w:instance_section(), "rpm"))   -- 750
print(w:section())                                       -- still "wpn_ak74"
```

The item keeps its identity: its id, its base section (`section()`, `section_name()`), its
upgrades, condition and everything else stay the same. Only what `Load` reads changes.

**Detecting the feature.** An exe without it has no `stat_mods` table and no `set_override`
method:

```lua
local has_records = stat_mods ~= nil
```

---

## How it works

```
record (saved)  ──►  generated section [<base>_i<id>]  ──►  Load
  overrides            base section
  state values         + config overrides
  modifiers            + modifiers from upgrades, source keys and scripts
```

**What is saved and what is rebuilt.** Only the record is saved: the overrides, state values
and modifiers. The generated section exists only in memory. It is rebuilt from the record
every time the item spawns (loading a save, changing level, coming back online) and is
removed when the item goes offline. A script never has to save or restore it.

**An item without changes has no generated section.** While the record holds no config
overrides and nothing produces a modifier, `instance_section()` returns the base section and
the save gains one byte per item.

**When a change takes effect:**

| Item | After a config change |
|---|---|
| Weapons | Rebuilt in place: `Load` runs again on the live weapon as soon as it is idle (not shooting, reloading, switching or aiming). The magazine, the ammo type of each round, fire mode and grenade launcher mode are kept; rounds that no longer fit go back to the owner's inventory. Several changes in one frame cause one rebuild. |
| Outfits and helmets | Rebuilt in place on the next frame: `Load` runs again from the generated section and the installed upgrades are replayed, as on spawn. Condition is kept. On the actor's worn outfit the actor follows: skin (`actor_visual`), carry weight, belt width, and the helmet and backpack slots. Artefacts past the new belt width, and a helmet or backpack the outfit no longer allows, go to the backpack, as when you put on such an outfit. Several changes in one frame cause one rebuild. |
| Other items | The generated section updates immediately, so scripts and code that read the section at runtime see the new value at once. Values the item read in `Load` change on its next spawn (save and load, level change, going offline and back). |

State values never rebuild anything, except for a registered [source key](#source-keys).

After each live rebuild of a weapon, outfit or helmet, the script callback `on_item_instance_rebuild`
fires with the item (`RegisterScriptCallback("on_item_instance_rebuild", fn)`, needs
`callbacks_gameobject.script` from this build). Use it to wait for new values instead of a timer.
The inventory window updates too: the engine's own and Anomaly's script inventory
(`ui_inventory`), including protection values, belt slots and moved items. An item tooltip
already on screen may keep the old numbers until you hover the item again.

**Online and offline items.** Both the game object (`game_object`) and the server object
(`cse_alife_inventory_item`) have the API. While the item is online, an edit through the
server object is forwarded to the game object, so both always agree. While it is offline,
the edit goes into the server copy and the next spawn uses it.

---

## Overrides

```lua
item:set_override("rpm", 650)               -- config override: goes into the generated section
item:set_override("ammo_mag_size", "45")    -- strings work too; every value is stored as text
item:set_override("my_mod_tag", true)       -- a key the base section doesn't have is added
item:get_override("rpm")                    -- "650", or nil when not set
item:clear_override("rpm")                  -- back to the base value
item:set_override("rpm", nil)               -- the same
```

- **Accepted values.** Strings, numbers and booleans. A number is stored as text: whole numbers
  without a decimal point (`650`), others with up to 9 significant digits (`0.25`). A boolean
  becomes `"true"` or `"false"`. A table or a function is refused (the call returns `false`).
- **Reading.** `get_override` returns the text, or `nil`. To get the value the item actually
  uses, read the generated section: `ini_sys:r_float_ex(item:instance_section(), key)`.
- **Values that point to other sections.** An override can name another section, such as
  `ammo_class = ammo_9x39_pab9, ammo_9x39_ap`. That section must exist in the loaded configs;
  the record never creates sections.

---

## State values

A state value is an override with the third argument `false` ("don't reload"):

```lua
item:set_override("my_mod_charge", 0.75, false)
item:get_override("my_mod_charge")          -- "0.75"
item:is_state_override("my_mod_charge")     -- true
```

- **Never in the generated section.** Changing one builds nothing and reloads nothing, so it is
  cheap enough to write every frame.
- **Saved like any override.** The server copy is updated at most every 0.5 s, and always on
  save and when the item goes offline.
- **One namespace.** A key is either config or state. Setting an existing key with the other
  kind moves it: `set_override(k, v)` makes it config, `set_override(k, v, false)` makes it
  state.

---

## Modifiers

A modifier changes a numeric key by a flat amount or by a percentage. Every modifier has a
**source**, a tag naming who added it.

```lua
item:add_modifier("my_mod:silencer", "rpm", -0.05, "pct")    -- -5%
item:add_modifier("my_mod:silencer", "fire_distance", -20)   -- flat; mode defaults to "flat"
item:remove_modifier("my_mod:silencer", "rpm")               -- one key of the source
item:remove_modifier("my_mod:silencer")                      -- everything from the source
```

**The formula**, per key:

```
final = clamp( (base + Σflat) × (1 + max(Σpct, pct_floor)) )
```

- `base` is the value in the base section, or the config override when the key has one.
- Flat values add up and percentages add up before they are applied: `+10%` and `+15%` give
  `+25%`, not `+26.5%`. The order modifiers were added in never matters.
- `pct_floor` (default `-0.9`) stops percentages from removing more than 90% of a value.
- `clamp` uses the key's limits from `configs\misc\stat_mods.ltx`, when it has any.
- **List values** such as `hit_power = 0.5, 0.55, 0.6, 0.65` are changed element by element,
  with the same formula and limits for each element. All elements must be numbers.
- **Whole numbers.** A fraction is written as it is (`34.5`). A key the engine reads as an
  integer (`ammo_mag_size`) then cuts it off to `34`, so prefer flat values for such keys.

**Adding again with the same source and key replaces the entry**, it doesn't stack. That makes
it safe to call `add_modifier` again whenever a mod recomputes its value.

**Missing keys.** A modifier on a key the section doesn't have is skipped and logged once,
unless the limits table gives the key a default (see below). `explain_stat` reports why.

### Where modifiers come from

| Source tag | Comes from | Stored in |
|---|---|---|
| `upgrade:<upgrade id>` | an installed upgrade whose property section has a `stat_mods` line | worked out from the item's upgrade list |
| `<key>:<section>` | a registered [source key](#source-keys) | worked out from the key's value |
| anything else | `add_modifier` from a script | the record |

All three stack together in one formula. Upgrades and source keys are never written into the
record: removing the upgrade or changing the key's value updates the result by itself.

### Upgrades with stat_mods

An upgrade's property section (the one its `section =` line names) can point to a section of
modifiers:

```ini
![up_sect_firsta_ak74]
stat_mods = my_ak74_barrel_mods

[my_ak74_barrel_mods]
rpm = 0.1, pct            ; +10%
fire_distance = 25        ; flat
```

Each line is `<key> = <number> [, flat | pct]`. This works next to the upgrade's usual
property lines, which keep working as before. Don't put the same effect in both places: the
usual `rpm = 50` line and an `rpm` line under `stat_mods` both apply.

### Limits table

`configs\misc\stat_mods.ltx`, section `[stat_mod_limits]`, one line per key:

```ini
[stat_mod_limits]
pct_floor       = -0.9          ; lowest summed percentage
rpm             = 30, 3000      ; <min>, <max>
burn_protection = 0, 1
my_mod_heat     = 0, 100, 5     ; <min>, <max>, <default when a section lacks the key>
```

A mod can extend it with DLTX (`![stat_mod_limits]` in a `mod_system_*.ltx`). Keys without a
line have no limits and no default.

---

## Source keys

A source key is a key name a script registers once. From then on, the engine looks for that
key on every item. Its value names a section, or a comma-separated list of sections, and
every named section with a `stat_mods` line contributes its modifiers.

```lua
-- once per game start, before items spawn
function on_game_start()
    stat_mods.register_source_key("my_mod_parts")
end
```

```ini
[my_grip_vertical]
stat_mods = my_grip_vertical_mods

[my_grip_vertical_mods]
cam_dispersion = -0.1, pct
control_inertion_factor = -0.05, pct

[my_mag_extended]
stat_mods = my_mag_extended_mods

[my_mag_extended_mods]
ammo_mag_size = 10
```

```lua
-- attach two parts to this gun; a state value is enough
item:set_override("my_mod_parts", "my_grip_vertical, my_mag_extended", false)
-- detach everything
item:clear_override("my_mod_parts")
```

- **Where the value is looked up.** The record first (an override of either kind), then the
  item's base section. So a weapon config can list built-in parts with
  `my_mod_parts = my_grip_vertical`, and a script override replaces that list.
- **Changing the value rebuilds the item**, even as a state value. The key itself never appears
  in the generated section when it's a state value.
- **Sections are skipped quietly when they have no `stat_mods` line.** A section that doesn't
  exist is skipped with one log line.
- **The source tag** is `<key>:<section>`, e.g. `my_mod_parts:my_grip_vertical`. It shows up in
  `get_modifiers` and `explain_stat`.
- **The registry is not saved.** Register on every game start. If a key is registered while
  items are already online, those that have the key are rebuilt, and the log says how many.
  Registering the same key again is harmless.

---

## Debugging a value

`explain_stat(key)` shows how a key's final value comes about:

```lua
local e = item:explain_stat("rpm")
-- e.base       "600"   value before modifiers (the override if there is one)
-- e.flat       10      sum of flat contributions
-- e.pct        0.15    sum of pct contributions
-- e.pct_used   0.15    after the pct floor
-- e.clamped    false   true when a limit was hit
-- e.final      "701.5" what Load reads
-- e.modified   true    false when there are no contributions or they were skipped
-- e.error      nil     why they were skipped
-- e.sources    { {source=..., key=..., mode="pct", value=0.1}, ... }
```

`get_modifiers()` lists every contribution from all three kinds of sources;
`get_modifiers("rpm")` only those for one key.

Console commands, on the item in the actor's hands:

| Command | Does |
|---|---|
| `instance_record_dump` | prints the item's record on the game and server side |
| `instance_record_set <key> [value]` | sets a config override, or clears it without a value |
| `stat_explain <key>` | prints `explain_stat` for a key |
| `instance_record_test` | runs the record format self-test |
| `ini_dynamic_test` | runs the generated-section self-test |
| `upgrade_fix_test` | runs the upgrade handler self-test |

---

## API reference

### game_object (an online inventory item)

| Method | Returns | Notes |
|---|---|---|
| `instance_section()` | string | the generated section, or the base section when the item has none |
| `get_override(key)` | string or nil | |
| `set_override(key, value)` | bool | config override; `value` nil clears |
| `set_override(key, value, reload)` | bool | `reload = false` stores a state value |
| `set_override(key)` | bool | clears |
| `clear_override(key)` | bool | false when the key wasn't set |
| `is_state_override(key)` | bool | |
| `get_overrides([filter])` | table key → value | `filter` is `"config"` or `"state"`; both kinds without one |
| `add_modifier(source, key, value [, mode])` | bool | `mode` is `"flat"` (default) or `"pct"` |
| `remove_modifier(source [, key])` | number | count removed |
| `get_modifiers([key])` | array of `{source, key, mode, value}` | every contribution, all sources |
| `explain_stat(key)` | table | see [Debugging a value](#debugging-a-value) |
| `record_size()` | number | the record's size in the save, in bytes |
| `record_counters()` | `{sends, builds}` | engine-wide test counters |

On a game object that isn't an inventory item, the edit functions log a line and return
`false`, `nil` or an empty table.

### cse_alife_inventory_item (server object, online or offline)

The same methods except `instance_section()` and `record_counters()`. Reads show the current
game-side record while the item is online. Edits go through the game object while the item
is online, and into the server copy while it is offline.

### stat_mods (global table)

| Function | Returns | Notes |
|---|---|---|
| `stat_mods.register_source_key(key)` | bool | false for an empty name or one with spaces, `,` `;` `=` `[` `]` |
| `stat_mods.source_keys()` | array of strings | in registration order |

### Limits

| What | Limit |
|---|---|
| Overrides (config and state together) | 128 per item |
| Key, value or source tag | 255 characters |
| Script modifiers | 256 per item, 64 per source |
| Whole record | 8 KB |

A call that would go past a limit returns `false` and changes nothing.

---

## Guidelines

**Name everything with your mod's prefix.** Overrides, state keys, source tags and source keys
share one namespace per item with every other mod. Use `my_mod_charge`, `my_mod:overheat` and
`my_mod_parts`, not `charge`, `overheat` or `parts`.

**Pick the lightest tool:**

| You want to... | Use |
|---|---|
| store per-item data no config reads | a state value |
| set a config value to an exact number | a config override |
| make a relative or additive change that combines with others | a modifier |
| attach things that each carry their own changes | a source key, with one section per thing |

**Prefer modifiers to overrides for numbers other mods may also touch.** Two mods that both
override `rpm` fight; the last write wins. Two mods that add modifiers to `rpm` combine.

**Use one source tag per cause and replace it, don't accumulate.** Recompute your value and call
`add_modifier` again with the same source and key. Remove the source when the cause goes away.
A mod that adds a new source tag on every event fills the 64-per-source and 256-per-item
limits.

**Write state values freely, config sparingly.** A state value write is cheap. A config write
rebuilds the section, and on a weapon, outfit or helmet schedules a reload. Several config writes in one frame
cost one rebuild, but don't change config every frame.

**Read final values from the generated section, not from the record.** `get_override` returns
what you stored, before modifiers. `ini_sys:r_*_ex(item:instance_section(), key)` returns what
the item uses.

**Use `section()` for identity and `instance_section()` for values.** Item type checks, stashes,
trade and spawning all go by the base section. Never store a generated section name: it
belongs to one item id and disappears when the item goes offline.

**Register source keys in `on_game_start`.** Late registration works, but every item that has
the key is rebuilt at that moment.

**Clean up what your mod owns.** When a feature is turned off in MCM or the mod is removed from a
save, clear its overrides and `remove_modifier(<your source>)` on the items it touched. A record
left behind keeps working without the mod, which may not be what users expect.

**Check return values.** Every edit returns `false` when it was refused: a limit, a bad value or
mode, an item that isn't an inventory item, or a record written by a newer exe, which this exe
keeps but treats as read-only.

---

## Compatibility

- **Saves.** The record is written into each item's save data. Saves made without it load
  normally, with every record empty. A save made with this exe loaded by an exe without the
  feature isn't supported.
- **Records from a newer exe.** Kept byte for byte and written back unchanged; edits are
  refused and logged.
- **Generated sections are hidden from iteration.** Scripts that walk all sections (for example
  to build item lists) never see `_i<id>` sections, so they don't show up as new items.
