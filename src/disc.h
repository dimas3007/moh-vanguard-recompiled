#pragma once
#include <stddef.h>
#include <stdint.h>
/* Mounts the image and returns the game program (malloc), or NULL with the reason, for the player, in why. */
uint8_t *disc_open(const char *path, uint32_t *size, char *why, size_t why_size);
