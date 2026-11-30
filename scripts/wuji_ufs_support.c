/*
 * WUJI UFS SUPPORT — board externs for wuji_ufs.c (offline bring-up stage).
 *
 * These satisfy the references the ported driver makes into pudding's board
 * infrastructure.  Each is the minimal correct behaviour for the offline stage:
 *   - fbcon markers degrade to kprintf (the real console lands with the display work)
 *   - sc536 trace gate is closed (no SC536 trace hardware path on this build)
 *   - panic snapshot hook is a weak no-op until the panic-log region is wired
 * Replace them with real implementations as the bring-up advances; every one is
 * documented in records/m3/STATUS.md.
 */
#include <sys/types.h>
#include <libkern/libkern.h>
#include <stdarg.h>

void wuji_fbcon_mark(const char *s);
void
wuji_fbcon_mark(const char *s)
{
	if (s) {
		printf("wuji: %s", s);
	}
}

volatile int wuji_sc536_trace_active = 0;

/* debugger_sync_clean / panic_snapshot_append_to_log: weak no-ops until the
 * wuji panic-log window and debugger sync support land. */
__attribute__((weak)) void debugger_sync_clean(void) {}
__attribute__((weak)) void panic_snapshot_append_to_log(void) {}
