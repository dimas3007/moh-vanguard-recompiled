# Hardware GS renderer

`gs/gs.c` parses GIF packets on the GS thread. With the hardware renderer on, every primitive goes to
`gs/gs_hw_front.h` instead of the rasterizer. The front end collects primitives with equal state into
one `GsHwDraw` batch (`gs/gs_hw.h`) and hands it to `render/src/gs_hw.rs`, which records a list of GPU
operations per displayed frame. The `gs-gpu` thread encodes and submits that list. `present.rs` shows
the newest finished frame.

## Memory model
- `g_vram` stays the truth for everything the EE uploads.
- A colour surface stands for (base page, buffer width). Widths of 512 pixels and more are drawn at
  output resolution; smaller targets (bloom chain, sun probe) stay at 1x and read big surfaces through a
  box-filtered 1x copy, so blur radii keep their size on screen.
- Each 8 KB page has at most one owning surface and one bit per 256-byte block that says "newest
  contents on the GPU". An upload clears bits. A surface loads missing blocks from `g_vram`, or from the
  previous owner, before it is drawn to or sampled.
- Textures in `g_vram` are decoded with their palette and cached by content hash, because the game
  streams the same textures to changing addresses every frame.
- A small target inside a larger one of the same width (the game converts pages 1C5..1E3 one by one) is
  drawn into the larger surface at an offset.
- Depth buffers have no copy in `g_vram`. Nothing seen so far reads or uploads depth.

## What the game does, and who draws it
| Effect | How |
|---|---|
| Compressed textures: two sprites per texture into a PSMCT32 view of the later PSMT8 texture, second one blended with FBMSK FC000000, about 100 per frame | software rasterizer on the GS thread, straight into `g_vram`; results are remembered by the contents of source, palette and target (`hw_memo`, 4096 entries, `MOH_HW_MEMO=0` turns it off) |
| Shadow maps, 64x64, untextured triangles plus blur | software rasterizer |
| Scene, FB_ONLY alpha test | GPU; two draws (passing pixels with Z, failing pixels without) when the texture alpha can fail the test, one otherwise |
| Bloom with bright pass: PSMT8 view of a PSMCT32 target to move one channel into alpha, PSMT8H with a weight palette | GPU; the shader maps a PSMT8 texel to pixel and byte through a 128x64 table |
| Sun visibility: Z-tested alpha probe, averaged by sprites that sample their own target, copied to the alpha of an uploaded texture | GPU; such sprites are drawn one by one |
| Display: 20 strips copy the scene to page 0 | GPU |

No local-to-local copy and no local-to-host read of a target was seen in the recorded levels. They are
handled by reading the affected pages back (slow, counted as `readbacks` in the statistics).

## Blending
Fixed-function blending with a second source (factor As/128 or FIX/128) covers all equations the game
uses. `Cs * Ad + Cd` is drawn twice, because Ad/128 can exceed the largest factor. Equations with other
uses of Ad, PABE, COLCLAMP = 0, DATE and partial frame masks read a copy of the target taken before the
batch, so primitives that overlap inside one such batch do not see each other. The game does not use
these on GPU targets in the recorded levels.

Blur sprites on small targets (up to nine blends each) compute the exact GS result from a copy of the
target; rounding every step in the blender made the pause screen 2 of 255 darker. Scene layers use the
blender: stacked fog can differ from the GS by about 1 of 255.

## Resolution
Vertices are shifted by 0.46875 target pixels: at 1x this gives the GS sampling rule for all 1/16 pixel
positions. Sprites compute their texture coordinate from the pixel position and never leave the texels
they cover at 1x. Pairs of triangles that form a screen-aligned rectangle (text, HUD) are turned into
sprites for the same reason. Vertices on the left and top border are not shifted, so that no MSAA sample
of the first row stays open. Movies and pictures that the game copies 1:1 with nearest filtering are
filtered linearly at higher resolutions. Movies that widescreen scales are filtered in both renderers
(`gs_setup_draw` in `gs/gs.c`). With MSAA, alpha tests of the kind A >= ref on scene textures
become sample coverage (smooth foliage and wire).

Above 1x a sprite covers the output pixels of exactly those GS pixels that it covers on the PS2: its edges are
moved to the GS pixel grid (up, both edges) and its texture coordinates move along with them
(`hw_sprite_snap` in `gs/gs_hw_front.h`). The game copies the whole picture in strips 32 pixels wide that
overlap by half a pixel, for motion blur among others. Without the snapping the overlap was blended twice and
showed as a line every 32 pixels. `tools/test/seams.py <replay exe> <recording>` checks for such lines.

## Textures
Textures are told apart by the hashes of the 256-byte GS memory blocks they lie in. A block is hashed once
after it was written, not once per draw; a palette that was loaded before is found again by its hash. Textures that were not used for 600
frames are dropped while more than 64 MB are held.

## Presenter
The finished frame, whatever it shows, is stretched to the setting `aspect` and centred; bars fill the
rest. Correcting menus, movies and field of view is up to the guest side. Without a usable GPU API
(or with `backend = gdi`) the software renderer runs and GDI shows its picture; a GPU without dual
source blending presents software frames. The log says which case applies (`[RENDER]`, `[GS]`).
A window resize recreates the surfaces, so the frame in flight has no earlier depth.

## Measured (GTX 1650, process at idle priority, other programs running)
Recorded frame of level 1_1 on the ground (`ground1`, 1965 batches), per displayed frame:

| | GS thread CPU | encoder thread | GPU |
|---|---|---|---|
| software, 640x448, 4 raster threads | 22.6 ms | | |
| hardware 1x | 14 ms | 4.2 ms | 1.6 ms |
| hardware 3x (1920x1344), 4x MSAA, 8x anisotropy | 14 to 16 ms | 4.1 to 4.6 ms | 7 ms |

Software against hardware at 1x: mean difference below 1.5 of 255 in the recorded scenes, except 1_12
(2 to 5: single texel choices in minified grass and leaves) and the first frame of the 1_5 recordings
(the sun probe tests a depth buffer that a recording does not contain; the second frame is below 1.2).

## Tests
    python tools/gsreplay.py --hw --out build/gsreplay_hw.exe
    build/gsreplay_hw.exe log.gsl -hw 1 -dump dir 0-9     # comparable with the software frames
    build/gsreplay_hw.exe log.gsl -hw 3 -shot dir 5       # full-size frame
    MOH_WINDOW_BACKGROUND=1 build/moh_vanguard.exe --script f --window  # window without focus, scripted
    MOH_RENDERER=hw build/moh_vanguard.exe --script ...   # headless game on the GPU; script commands
                                                          # shot <file.ppm> [w h], hwstats, dump
    MOH_WINDOW_SHOTS=<dir>,<seconds>                      # save what the window shows
    MOH_HW_TRACE=1                                        # print draws that involve small targets
    MOH_HW_PIPELOG=1                                      # print new pipelines for gs_hw_pipes.txt
