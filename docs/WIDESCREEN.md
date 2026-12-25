# Widescreen (`hle/widescreen.c`)

Settings (environment `MOH_<NAME>` or `moh.ini`, see `runtime/moh_config.h`):

| Setting | Default | Meaning |
|---|---|---|
| `aspect` | `16:9` | shape of the picture, `W:H` or a number, 4:3 to 2.4. `4:3` leaves the game as on the PS2 |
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
| `0x2B1870`, `0x2B0F28`, `0x2B4600` | Flash shapes and text: 4:3 backdrops are enlarged evenly to cover the screen, full-stage covers are widened, things parked beside the stage stay hidden on screens wider than 16:9 |
| `0x2C054C`, `0x317780` | movies: full screen ones keep 4:3 with black sides, the title movie covers the screen; movie subtitles |
| `0x2A5DC8` | cinematic bars: no negative height |
| `0x2505D8`, `0x2506BC` | scripted text without a side anchor: centred 4:3 area |
| `0x2BF6D4`, `0x2BF87C` | loading screen: emblem keeps its shape, the red bar follows the bar painted in the picture |

`MOH_WS_LOG=1` prints the layout of HUD elements (`[WS]`), Flash shapes (`[WSM]`) and 2D polygons (`[WSP]`).

## Known limits

- Loading pictures are 4:3 art stretched over the whole screen, because the empty progress bar is
  painted in them.
- Backdrops lose their top and bottom edge (a quarter of the height at 16:9).
