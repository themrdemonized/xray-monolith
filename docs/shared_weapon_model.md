# One weapon model for first and third person

---

## Intro

A vanilla weapon has two models: `visual` for the world (on the ground, on the actor's back, in
an NPC's hands, the actor's shadow) and `item_visual` in the `hud` section for first person. The
world model is usually rigid, so nothing on it moves.

This build lets a weapon use **one animated model for both views**. When the world model is
animated, the first-person view draws that same model instance instead of loading a second one.
What you see in first person is then exactly what other views show: the same pose, the same
bone visibility, the same shaders. Third person and NPCs get a gun whose bolt and magazine move.

The work comes in five parts:

| Part | What it does |
|---|---|
| Bind-pose fallback | Bones with no motion playing stay in their bind pose instead of collapsing onto their parent. |
| Shared model | First person draws the world model instance when it can. |
| Shaders | A model loaded for both views never gets the first-person shader set in the world. |
| Addon bones | One rule shows and hides the scope, silencer and launcher bones on every model the weapon has. |
| World shot motion | A gun fired outside first person (by an NPC, or the actor in third person) plays a short motion on its world model. |

Nothing changes for existing weapons: vanilla world models are rigid, and a rigid model is never
shared. The features apply to weapons that ship an animated world model.

---

## Making a weapon use one model

Point both `visual` and `item_visual` at the same animated `.ogf`, or leave `item_visual` out:

```ini
[my_wpn_ak74]:wpn_ak74
visual      = my_mod\wpn_ak74_animated.ogf
hud         = my_wpn_ak74_hud

[my_wpn_ak74_hud]:wpn_ak74_hud
item_visual = my_mod\wpn_ak74_animated.ogf
anm_reload  = ak_74_reload1, reload       ; hand motion, gun motion
anm_shots   = ak_74_shoot, shoot
```

The first-person view shares the world model when **all** of these hold:

- `hud_shared_model` is `1` (the default);
- the item is a weapon without `modular_attachments`;
- the world model is animated (an animated skeleton, type 3) and has an `idle` motion;
- `item_visual` is missing, or names the same file as `visual`. Case, `/` vs `\` and a trailing
  `.ogf` don't matter.

Otherwise the weapon keeps the usual two-model setup, as before.

**Motion aliases.** Vanilla HUD aliases name only the hand motion, and the gun looks for an item
motion with the same name. An animated world model usually comes with its own motion names, so
give the gun's motion as the second field (`anm_reload = <hands>, <gun>`). If hands and gun come
from different packs, their timing won't match.

**Models with child bones.** A bone that no motion drives sits at its bind pose. Before this
build an animated model with nothing playing came apart: every child bone (bolt, magazine)
collapsed onto its parent's origin. That is why animated world models didn't work in vanilla.

---

## How it works

**One instance, two transforms.** The world and first-person passes draw the same model
instance. Only the transform and the HUD pass draw state (FOV, depth range) differ between
them. Both views in one frame are correct because the renderer copies the transform at insert
time. When the shared model is also drawn by the world pass in the same frame (the actor's
shadow), it carries a marker so the renderer doesn't drop the second insert.

**Pose.** While the gun is in the actor's hands, the first-person motions drive the model, so the
third-person view and the shadow show the same bolt and magazine movement. When the gun leaves
the hands (holstered, dropped, given to an NPC), its motions stop and it returns to the bind
pose.

**Callbacks.** A model has one bone-callback slot, but the world object and the HUD item each
keep a callback list. On a shared model one callback runs both lists.

**Detail level.** Models in the HUD passes are always drawn at full detail. A shared model is
also the world model, and its distance LODs would otherwise reach first person.

**Shaders.** The model pool keys models by file name only, so whichever load comes first decides
the shaders for every later copy. A file that is also a world model is therefore never loaded
with the first-person shaders. This applies to `item_visual` when it names the world file, and
to `motion_exists`. A separate first-person file keeps them, for example SSS raindrops.

**Addon bones.** The rule for `wpn_scope`, `wpn_silencer` and `wpn_launcher` is the same for each
model: shown when attached, hidden when disabled, shown when permanent. A hidden silencer bone
(`SetSilencerBoneHidden`) stays hidden. With `modular_attachments` the separate first-person
model still hides `wpn_scope` and uses `wpn_scoped_hide` / `wpn_scoped_unhide`, as before. A
missing bone asserts only on a separate first-person model, as before.

**RPG-7.** On a shared model the rocket follows the first-person rule in every view: it shows
during the reload, since the reload is now animated in every view.

---

## World shot motion

When a gun fires and the shot isn't seen through the first-person view, its world model plays a
short motion, such as the bolt cycling in an NPC's hands. It plays only when:

- the weapon section names a motion the world model has: `world_shot_motion`, default `shoot`;
- the gun is held, and not in the actor's first-person view (there the first-person motion
  already moves the shared model);
- the world model is animated;
- the gun is within `wpn_world_shot_motion_dist` metres of the camera, and its holder is in view.

```ini
[my_wpn_ak74]
world_shot_motion = shoot_world      ; a different motion; empty turns it off for this gun
```

The motion pins the root bone, as first-person motions do, so recoil keys in the motion don't
move the gun out of the hands. When it ends, the gun goes back to the bind pose.

---

## Console commands

| Command | Default | Does |
|---|---|---|
| `rs_skeleton_bind_fallback 0\|1` | 1 | 1: bones with no motion use their bind pose. 0: the old behaviour, child bones collapse. |
| `hud_shared_model 0\|1` | 1 | 1: share the world model when it qualifies. 0: always load `item_visual`. Applies to guns spawned after the change (give a new one to test). |
| `wpn_world_shot_motion_dist <m>` | 50 | Range of the world shot motion, 0 to 500 m. 0 turns it off. |
| `wpn_world_shot_motion_debug 0\|1` | 0 | 1: logs each world shot motion, or why a shot played none. |

---

## Script changes

- `motion_exists(model_path, motion_name)` loads the model without the first-person shaders, so
  probing a world model no longer gives its world copies the HUD shaders.

No new script functions.

---

## Testing

`tests/bind_pose` holds a test gun (`mw_bp_ak74`: vanilla AK-74 stats with Part_bench's animated
`wpn_ak74_n_one.ogf` as its only model) and a script. Install it with `install.ps1`, then:

| Command | Does |
|---|---|
| `run_string mw_bp.give()` | spawns the test gun in your inventory |
| `run_string mw_bp.npc_give()` | gives it to the NPC under the crosshair and asks them to hold it |
| `run_string mw_bp.check()` | measures the bolt and magazine offsets on the gun under the crosshair, an NPC's gun, or yours |
| `run_string mw_bp.watch()` | logs the offsets every 0.1 s for 8 s; start it, then reload or shoot |

What to look for:

- **Bind pose.** With `rs_skeleton_bind_fallback 1`, `check()` reports both bones at their rest
  offsets. With 0, they collapse onto `wpn_body`.
- **Shared model.** In third person (F1), the actor's gun plays the same bolt and magazine motions
  as in first person. Holster or drop it after a reload: `check()` reports it back in place.
- **World shot motion.** Give the test gun to an NPC, get them into a fight and run `watch()`: the
  bolt offset moves on each shot.

The test gun uses vanilla AK-74 hand animations, which don't match its model, so it may sit
slightly off in the hands. The test is about the world view.

---

## Compatibility

- **Existing weapons** are unchanged: their world models are rigid, so they keep two models.
- **Saves** are unaffected; nothing new is saved.
- **Mods that read `item_visual`** still find it. When a model is shared, error messages name the
  world model file instead.
- **`modular_attachments` weapons** always keep two models, because their scope is drawn as a
  second first-person item.
