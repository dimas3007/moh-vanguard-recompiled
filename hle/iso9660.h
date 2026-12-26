#pragma once
#include <stdint.h>
#include <stddef.h>

int  iso_mount(const char *iso_path);
int  iso_check_size(void);
char *iso_file_table(size_t *len);
int  iso_find(const char *ps2_path, uint32_t *out_lba, uint32_t *out_size);
int  iso_read_sectors(uint32_t lba, uint32_t count, void *dst);
int  iso_read_bytes(uint32_t lba, uint32_t offset, uint32_t len, void *dst);

/* File-descriptor layer for PS2 FILEIO (0x80000001) */
int  iso_fd_open(const char *ps2_path);
int  iso_fd_close(int fd);
int  iso_fd_read(int fd, void *dst, uint32_t len);
/* The same read in two steps, for a host thread that does the slow part. begin moves the file
 * position and returns the length that will be read (-1: bad fd); end patches the text if needed. */
int  iso_fd_read_begin(int fd, uint32_t len, uint32_t *lba, uint32_t *offset);
void iso_fd_read_end(uint32_t lba, void *dst, int got);
int  iso_fd_lseek(int fd, int32_t offset, int whence);
