# Weapon parts: example content

Example configs for the engine-side weapon parts work (WEAPON_ENGINE_PLAN.md). Copy `gamedata` into the game's `gamedata` folder.

| File | What it shows |
|---|---|
| `configs/mod_system_mwx_0_parts.ltx` | One part per role: 3 sights (vanilla scope as a part, `sight_section`, own data with `sight_keys` and aim), 3 muzzle parts (vanilla silencer, own silencer, brake), a launcher, a light, a laser, a light and laser unit, a battery, a rail on a part, and stats-only parts (stock, grip, magazine) with `stat_mods`. |
| `configs/mod_system_mwx_1_weapon.ltx` | The gun (`mwx_ak74`), NPC variants, its mount set (`part_mounts`: where parts land with no script), and `[stat_mod_limits]` lines to add. |
| `configs/mod_system_mwx_2_paintjobs.ltx` | Paintjobs (one that works out of the box, one real-skin template, one part paintjob) and a paint kit item. |
| `configs/mod_system_mwx_3_loadouts.ltx` | The rank tiers, a tiered NPC loadout (novice nothing; then a sight; a grip; a light, laser or launcher), a unique one, and nested ones (rail → device → battery), with paint chances. |
| `scripts/mwx_place.script` | Optional: the calls a bench or fitting script uses (`find_mount_for`, sliding a part with `rail_pos`), and the `give()`, `fit()`, `slide()`, `use_kit()` and `roll()` demos. Placement itself needs no script. |
| `configs/text/eng/st_mwx_example.xml` | Item names. |

The files are numbered because `mod_system_*.ltx` files load in name order, and later files inherit from `mwx_part_base` in the first.

**Needs:**
- this engine build;
- Part_bench's `meshes\mw\wpn_ak74_n_one.ogf` and the `wpn\wpn_eft_ak74_*` textures, for the gun model and the working paintjob.

**Placeholders:**
- The mount offsets are placeholders on the model's addon bones.
- Several parts use vanilla models as stand-ins.
- `mwx_laser` and `mwx_peq` name a model that doesn't exist, so they aren't drawn: their beam needs a model with the named bones.
- `mwx_pj_ak74_tiger` and `mwx_pj_part_tan` name skin textures that don't exist. If used, they log the missing textures and change nothing.

**In game:**
```
run_string mwx_place.give()                          -- a built mwx_ak74 and a paint kit in your backpack
run_string mwx_place.fit("mwx_sight_kobra")             -- fit a part from your backpack on the first free mount that takes it
run_string mwx_place.slide("mwx_sight_pso", 0.06)       -- slide a fitted part along its rail; refitting it later brings it back here
run_string mwx_place.use_kit("mwx_kit_ak74_dark")    -- paint the gun in your hands with the kit
run_string mwx_place.roll("mwx_lo_ak74", 3)          -- roll a loadout onto the gun in your hands, as for a master (tier 3)
```

With the exes' `mw_parts_ui.script` (shipped in their gamedata) you can also drag a part from the backpack onto the gun, and take parts off from the gun's right-click menu ("Detach ...", "Detach all parts"). No example script is needed for that.
