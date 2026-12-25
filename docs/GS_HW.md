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
- Depth buffers have no copy in `g_vram`. Nothing seen so far reads or uploads depth.

## What the game does, and who draws it
| Effect | How |
|---|---|
| Compressed textures: two sprites per texture into a PSMCT32 view of the later PSMT8 texture, second one blended with FBMSK FC000000, about 100 per frame | software rasterizer on the GS thread, straight into `g_vram` |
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

## Resolution
Vertices are shifted by 0.46875 target pixels: at 1x this gives the GS sampling rule for all 1/16 pixel
positions. Sprites compute their texture coordinate from the pixel position and never leave the texels
they cover at 1x. Pairs of triangles that form a screen-aligned rectangle (text, HUD) are turned into
sprites for the same reason.

## Tests
    python tools/gsreplay.py --hw --out build/gsreplay_hw.exe
    build/gsreplay_hw.exe log.gsl -hw 1 -dump dir 0-9     # comparable with the software frames
    build/gsreplay_hw.exe log.gsl -hw 3 -shot dir 5       # full-size frame
    MOH_RENDERER=hw build/moh_vanguard.exe --script ...   # headless game on the GPU; script commands
                                                          # shot <file.ppm> [w h], hwstats, dump
    MOH_WINDOW_SHOTS=<dir>,<seconds>                      # save what the window shows
    MOH_HW_TRACE=1                                        # print draws that involve small targets
    MOH_HW_PIPELOG=1                                      # print new pipelines for gs_hw_pipes.txt
