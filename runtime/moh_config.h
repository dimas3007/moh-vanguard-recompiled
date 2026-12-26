#pragma once
#include <stddef.h>
/* Path of a file beside the exe (UTF-8, as all paths here: res/game.manifest). 0 = it fits in n bytes. */
int moh_beside_exe(char *out, size_t n, const char *name);
/* Player settings. A setting `name` is read from the environment variable MOH_<NAME> first, then from
 * moh.ini (`name = value`, # or ; starts a comment line) next to the exe, then in the current
 * directory; otherwise the default applies. Returned strings stay valid. Safe from any thread. */
const char *moh_cfg_str(const char *name, const char *def);
int         moh_cfg_int(const char *name, int def);
float       moh_cfg_float(const char *name, float def);
