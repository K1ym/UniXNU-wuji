// Host test: wuji_ufs_root_authorized() extracted verbatim from scripts/wuji_ufs.c.txt.
#include <stdio.h>
#include <stdint.h>
typedef int32_t dev_t;
typedef int boolean_t;
#define NODEV ((dev_t)-1)
#define major(x) ((int32_t)(((uint32_t)(x) >> 24) & 0xff))
#define minor(x) ((int32_t)((x) & 0xffffff))
#define makedev(x, y) ((dev_t)(((uint32_t)(x) << 24) | (uint32_t)(y)))
struct vr_view { uint64_t generation; };
static struct { boolean_t ready; int bmajor; struct { int valid; } win[2]; } wuji_ufs;
static struct { struct vr_view view; int authenticated; } wuji_vr[2];
int wuji_ufs_root_authorized(dev_t device);
int
wuji_ufs_root_authorized(dev_t device)
{
	return wuji_ufs.ready && wuji_ufs.bmajor >= 0 &&
	    device != NODEV && major(device) == wuji_ufs.bmajor && minor(device) == 0 &&
	    wuji_ufs.win[0].valid && wuji_vr[0].authenticated &&
	    wuji_vr[0].view.generation == 1;
}

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { printf("FAIL %d %s\n", __LINE__, #c); failures++; } } while (0)
static void good(void) {
    wuji_ufs.ready = 1; wuji_ufs.bmajor = 3; wuji_ufs.win[0].valid = 1; wuji_ufs.win[1].valid = 1;
    wuji_vr[0].authenticated = 1; wuji_vr[0].view.generation = 1;
    wuji_vr[1].authenticated = 1; wuji_vr[1].view.generation = 1;
}
int main(void) {
    good(); CHECK(wuji_ufs_root_authorized(makedev(3, 0)) == 1);   /* the device-log case: major 3, minor 0 */
    good(); CHECK(wuji_ufs_root_authorized(makedev(3, 1)) == 0);   /* SystemOS window is never root */
    good(); CHECK(wuji_ufs_root_authorized(makedev(4, 0)) == 0);   /* other block driver */
    good(); CHECK(wuji_ufs_root_authorized(makedev(0, 0)) == 0);
    good(); CHECK(wuji_ufs_root_authorized(NODEV) == 0);
    good(); wuji_ufs.ready = 0;              CHECK(wuji_ufs_root_authorized(makedev(3, 0)) == 0);
    good(); wuji_ufs.win[0].valid = 0;       CHECK(wuji_ufs_root_authorized(makedev(3, 0)) == 0);
    good(); wuji_vr[0].authenticated = 0;    CHECK(wuji_ufs_root_authorized(makedev(3, 0)) == 0);
    good(); wuji_vr[0].view.generation = 0;  CHECK(wuji_ufs_root_authorized(makedev(3, 0)) == 0);
    good(); wuji_vr[0].view.generation = 2;  CHECK(wuji_ufs_root_authorized(makedev(3, 0)) == 0);
    good(); wuji_ufs.bmajor = -1;            CHECK(wuji_ufs_root_authorized(makedev(0xff, 0)) == 0);
    good(); wuji_vr[1].authenticated = 0;    CHECK(wuji_ufs_root_authorized(makedev(3, 0)) == 1);  /* root needs window 0 only */
    if (failures) { printf("%d/%d FAILED\n", failures, checks); return 1; }
    printf("root binding tests: %d/%d PASS\n", checks, checks);
    return 0;
}
