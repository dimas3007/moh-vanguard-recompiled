#pragma once
/* Setting `aspect` (W:H or a number, 4:3 .. 21:9, default 16:9): shape the game's 640x448 picture is
 * shown in. The presenter stretches the picture to this shape; hle/widescreen.c makes the game
 * draw for it. */
float moh_aspect(void);
/* Setting `fov`: scale of the field of view (tangent of the half angle), default 1.0. */
float moh_fov(void);
