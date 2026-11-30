/* pinfile - pin a file on F2FS and dump its FIEMAP extents as JSON.
 *
 * Runs on the Android device (statically linked, aarch64). Usage:
 *   pinfile pin <path>        - F2FS_IOC_SET_PIN_FILE the file (needs the file to exist)
 *   pinfile extents <path>    - print the file's extent table as JSON
 *   pinfile unpin <path>      - clear the pin
 *
 * The extents are reported in 4096-byte blocks relative to the start of the
 * block device hosting the filesystem (the userdata partition itself), which is
 * exactly what scripts/wuji_ufs_extents.h bakes in for the kernel driver.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <linux/fs.h>
#include <linux/fiemap.h>

#define F2FS_IOCTL_MAGIC 0xf5
#define F2FS_IOC_SET_PIN_FILE _IOW(F2FS_IOCTL_MAGIC, 13, unsigned int)
#define F2FS_IOC_GET_PIN_FILE _IOW(F2FS_IOCTL_MAGIC, 14, unsigned int)

#ifndef FS_IOC_FIEMAP
#define FS_IOC_FIEMAP _IOWR('f', 11, struct fiemap)
#endif

static int open_ro(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) fprintf(stderr, "open %s: %s\n", path, strerror(errno));
    return fd;
}

static int do_pin(const char *path, int pin)
{
    int fd = open_ro(path);
    if (fd < 0) return 1;
    unsigned int mode = pin ? 1 : 0;
    if (ioctl(fd, F2FS_IOC_SET_PIN_FILE, &mode) != 0) {
        fprintf(stderr, "F2FS_IOC_SET_PIN_FILE(%d): %s (kernel without F2FS pin support or file not on f2fs?)\n", pin, strerror(errno));
        close(fd);
        return 1;
    }
    printf("%s pinned=%d\n", path, pin);
    close(fd);
    return 0;
}

static int do_extents(const char *path)
{
    int fd = open_ro(path);
    if (fd < 0) return 1;
    struct stat st;
    if (fstat(fd, &st) != 0) { perror("fstat"); close(fd); return 1; }
    size_t bytes = sizeof(struct fiemap) + 4096 * sizeof(struct fiemap_extent);
    struct fiemap *fm = calloc(1, bytes);
    if (!fm) { close(fd); return 1; }
    fm->fm_start = 0;
    fm->fm_length = ~0ULL;
    fm->fm_extent_count = 4096;
    if (ioctl(fd, FS_IOC_FIEMAP, fm) != 0) {
        fprintf(stderr, "FIEMAP: %s\n", strerror(errno));
        free(fm); close(fd); return 1;
    }
    printf("{\n  \"path\": \"%s\",\n  \"size\": %lld,\n  \"block\": 4096,\n  \"extents\": [\n",
        path, (long long)st.st_size);
    for (unsigned i = 0; i < fm->fm_mapped_extents; i++) {
        struct fiemap_extent *e = &fm->fm_extents[i];
        printf("    { \"file_block\": %llu, \"part_block\": %llu, \"blocks\": %llu }%s\n",
            (unsigned long long)(e->fe_logical / 4096),
            (unsigned long long)(e->fe_physical / 4096),
            (unsigned long long)((e->fe_length + 4095) / 4096),
            i + 1 < fm->fm_mapped_extents ? "," : "");
    }
    printf("  ],\n  \"mapped\": %u\n}\n", fm->fm_mapped_extents);
    free(fm);
    close(fd);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: pinfile pin|unpin|extents <path>\n");
        return 2;
    }
    if (!strcmp(argv[1], "pin")) return do_pin(argv[2], 1);
    if (!strcmp(argv[1], "unpin")) return do_pin(argv[2], 0);
    if (!strcmp(argv[1], "extents")) return do_extents(argv[2]);
    fprintf(stderr, "unknown command %s\n", argv[1]);
    return 2;
}
