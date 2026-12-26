# Widescreen (`hle/widescreen.c`)

Settings (environment `MOH_<NAME>` or `moh.ini`, see `runtime/moh_config.h`):

| Setting | Default | Meaning |
|---|---|---|
| `aspect` | `16:9` | shape of the picture, `W:H` or a number, 4:3 to 2.4, read in one place (`moh_aspect()`, also used by the presenter); `16/9` works too. `4:3` leaves the game as on the PS2 |
| `fov` | `1.0` | scale of the field of view (tangent), 0.6 to 1.6 |

The game keeps drawing a 640x448 frame. The window shows every frame (3D, menus, movies, loading)
stretched to `aspect`; `moh_aspect()` returns the number. The guest-side patches make the frame's content
right for that shape: with `S = (4/3) / aspect`, 2D is `S` times as wide in the frame and the camera's
horizontal tangent is `1/S` times as large.

## What the game has itself

- A "wide" flag at `*(0x5B4290) + 0x9B74`, read by the camera and level-of-detail code (tangent * 4/3).
  The PS2 menus offer no option for it. The patch sets it and corrects the rest up to `aspect`.
- 2D scale factors `0x5B268C` / `0x5B2690` (X/Y), 1.0 on the PS2, used by all HUD and text code.
- Flash menus drawn for an 854x480 stage. The PS2 shows the middle 640x448 of it.
- Cinematic bars computed for a 16:9 picture (`0x2A5CA8`, `0x4D0288`). They vanish at 16:9.

## Patches

| Where | What |
|---|---|
| `0x130880` / `0x130580` | field of view / perspective of a camera. The projection, the culling planes, the world-to-screen matrix and the EAGL viewport all come from these two tangents |
| `0x12E618` | display size: 2D X scale = `S` |
| `0x291FD8` | HUD layout: elements keep their side anchor; rows wider than 480 units are centred as a whole (pause menu) |
| `0x2B2F68` | Flash view: 854-unit stage centred |
| `0x2B1870`, `0x2B0F28`, `0x2B4600` | Flash shapes and text: 4:3 backdrops are enlarged evenly to cover the screen, covers of the whole stage (from 630 units wide, the Credits one has 794) are widened, things parked beside the stage stay hidden on screens wider than 16:9 |
| `0x2C054C`, `0x317780` | movies: the story movies (640x368, square pixels, 1.74 wide) cover the screen; where that would cut more than 10% (21:9, or below 1.57) they are shown whole with black bars; logo and attract movie (640x448) keep 4:3 with black sides; the title movie covers the screen; movie subtitles |
| `0x2A5DC8` | cinematic bars: no negative height |
| `0x2505D8`, `0x2506BC` | scripted text without a side anchor: centred 4:3 area |
| `0x2B4494`, `0x2B454C` | Flash text: the retail code moves the baseline by the X scale and returns the width in screen units; corrected to Y scale and stage units |
| `0x2BF290`, `0x2BF6D4`, `0x2BF87C` | loading screen: the 4:3 picture is enlarged evenly around the progress bar painted in it (more is cut at the top); the red bar follows the painted one, the emblem keeps its shape |
| `0x15B0DC`, `0x28DC80` | sniper scope (blur mask and dark frame): round and centred, the clamped picture edge covers the sides |

`MOH_WS_LOG=1` prints the layout of HUD elements (`[WS]`), Flash shapes (`[WSM]`) and 2D polygons (`[WSP]`).

## Checked

Frames of the same scenes at 4:3, 16:9 and 21:9: title, main menu, options, loading, intro movie, level 1_1
(plane, parachute, ground), 1_2 (view, aiming, scope, pause, pause options), 1_5 (full turn). The compass is
73 x 78 lines on the screen in all three (it is not exactly round on the PS2 either), the objective star 45.7 x 49
at 4:3 and 21:9. Bullet holes are inside the crosshair at 21:9. The 4:3 loading screen is pixel for
pixel that of a build without the patches, apart from the animated emblem and bar.
The scope was tested on the M1 Garand of 1_2 by setting the weapon's "always scoped" word (+0x1278) to 1.

## Known limits

- Backdrops lose their top and bottom edge (a quarter of the height at 16:9).
- The EA logo and the attract movie are 4:3 material and keep black sides. The story movies lose 2% of their
  height at 16:9 and 8% of their width at 16:10; at 21:9 they have black sides.
- `fov` applies to the weapon as well; above about 1.3 the cut end of the weapon model shows.
- On screens wider than 16:9 main menu entries outside the 854-unit stage are hidden.
- Not tested: split-screen multiplayer, and world-anchored multiplayer icons.
