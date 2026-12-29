# Script Thunderbolts

---

## Intro

`weather.thunderbolt` shows one of the engine's storm thunderbolts from a script, in any weather, striking a point the script picks. It uses the same models, glow and sky flash as the bolts in storm weathers, and can play the collection's thunder.

---

## Function

```lua
bool weather.thunderbolt(string collection, vector point, number height, number flash, number glow, number duration, bool sound)
```

| argument | value |
|---|---|
| `collection` | a section in `configs\environment\thunderbolt_collections.ltx` |
| `point` | the world position the bolt strikes |
| `height` | metres from the top of the bolt down to `point` |
| `flash` | 0 to 1, 1 is the same as storm bolts and lights the scene and fog and turns the shadows towards the bolt, below 1 only the sky lights up, 0 is no flash |
| `glow` | 0 to 1, brightness of the glows around the bolt and in the cloud above it, 1 is the same as storm bolts, 0 is just the bolt |
| `duration` | seconds the bolt lasts |
| `sound` | true plays the collection's thunder, with the engine's distance delay for 3D sounds, so close strikes are heard at once |

The bolt starts on the next frame, or once the bolt already showing has finished, as only one bolt shows at a time, storm bolts included.

It returns false and does nothing if a bolt is already waiting to start, `point` is further than 0.95 of the view distance (`far_plane`), an argument is not a finite number, `height` or `duration` is 0 or less, or the collection is missing, empty or lists a section that is not in `configs\environment\thunderbolts.ltx`. A bad collection also prints its name to the log.

Tilt and flash colours come from `[environment]` in `configs\environment\environment.ltx` (`tilt`, `sky_color`, `sun_color`, `fog_color`), the same as storm bolts. The glow scales with `height`. Anything past the view distance is not drawn, so a tall bolt near the limit loses its top.

The first call with a collection the weathers don't use loads its models and textures, which can cause a small hitch.

---

## Cloud flashes

A section in `configs\environment\thunderbolts.ltx` with no `lightning_model`, or an empty one, has no bolt, only the two glows and the flash. Storm collections can list these too, so storms mix them in with their bolts without a script.

---

## Examples

A bolt where the crosshair points, with thunder:

```lua
weather.thunderbolt("collection_default", level.get_target_pos(), 200, 1, 1, 0.4, true)
```

A faint bolt on the horizon 400 m ahead, lighting only the sky:

```lua
local pos, dir = db.actor:position(), device().cam_dir
dir.y = 0
dir:normalize()
local point = vector():set(pos.x + dir.x * 400, pos.y + 10, pos.z + dir.z * 400)
weather.thunderbolt("collection_default", point, 40, 0.4, 0.45, 0.3, false)
```

Check `weather.thunderbolt` exists first if the script also has to run on older exes.
