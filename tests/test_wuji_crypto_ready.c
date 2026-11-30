// Host test: wuji_owner_crypto_ready() extracted verbatim from scripts/wuji_ufs_support.c.
#include <stdio.h>
#include <string.h>
#include <stddef.h>
typedef void (*fnp)(void);
struct ccdigest_info { int x; };
/* same member names the kernel struct uses; only the ones the check reads matter */
typedef struct crypto_functions {
    fnp ccdigest_init_fn, ccdigest_update_fn, ccdigest_final_fn;
    const struct ccdigest_info *ccsha256_di, *ccsha384_di;
    fnp ccrsa_make_pub_fn, ccrsa_verify_pkcs1v15_fn;
} *crypto_functions_t;
crypto_functions_t g_crypto_funcs;
static char last[128];
static void wuji_fbcon_mark(const char *s) { strncat(last, s, sizeof(last) - strlen(last) - 1); }
int wuji_owner_crypto_ready(void);
int
wuji_owner_crypto_ready(void)
{
	static int reported;
	const char *missing = NULL;
	crypto_functions_t f = g_crypto_funcs;

	if (f == NULL) {
		missing = "g_crypto_funcs";
	} else if (f->ccdigest_init_fn == NULL || f->ccdigest_update_fn == NULL) {
		missing = "ccdigest_init/update";
	} else if (f->ccsha256_di == NULL) {
		missing = "ccsha256_di";
	} else if (f->ccsha384_di == NULL) {
		missing = "ccsha384_di";
	} else if (f->ccrsa_make_pub_fn == NULL) {
		missing = "ccrsa_make_pub_fn";
	} else if (f->ccrsa_verify_pkcs1v15_fn == NULL) {
		missing = "ccrsa_verify_pkcs1v15_fn";
	}
	if (missing != NULL) {
		if (!reported) {
			reported = 1;
			wuji_fbcon_mark("vr: crypto missing ");
			wuji_fbcon_mark(missing);
			wuji_fbcon_mark("\n");
		}
		return 0;
	}
	if (reported != 2) {
		reported = 2;
		wuji_fbcon_mark("vr: crypto ready (g_crypto_funcs)\n");
	}
	return 1;
}

static void dummy(void) {}
static struct ccdigest_info di;
static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { printf("FAIL %d %s\n", __LINE__, #c); failures++; } } while (0)
int main(void) {
    struct crypto_functions f = { dummy, dummy, dummy, &di, &di, dummy, dummy };
    g_crypto_funcs = NULL;                     CHECK(wuji_owner_crypto_ready() == 0);
    CHECK(strstr(last, "missing g_crypto_funcs") != NULL);
    g_crypto_funcs = &f;
    f.ccdigest_init_fn = NULL;                 CHECK(wuji_owner_crypto_ready() == 0); f.ccdigest_init_fn = dummy;
    f.ccdigest_update_fn = NULL;               CHECK(wuji_owner_crypto_ready() == 0); f.ccdigest_update_fn = dummy;
    f.ccsha256_di = NULL;                      CHECK(wuji_owner_crypto_ready() == 0); f.ccsha256_di = &di;
    f.ccsha384_di = NULL;                      CHECK(wuji_owner_crypto_ready() == 0); f.ccsha384_di = &di;
    f.ccrsa_make_pub_fn = NULL;                CHECK(wuji_owner_crypto_ready() == 0); f.ccrsa_make_pub_fn = dummy;
    f.ccrsa_verify_pkcs1v15_fn = NULL;         CHECK(wuji_owner_crypto_ready() == 0); f.ccrsa_verify_pkcs1v15_fn = dummy;
    last[0] = 0;
    CHECK(wuji_owner_crypto_ready() == 1);     CHECK(strstr(last, "crypto ready") != NULL);
    last[0] = 0;
    CHECK(wuji_owner_crypto_ready() == 1);     CHECK(last[0] == 0);    /* ready message printed once */
    g_crypto_funcs = NULL;                     CHECK(wuji_owner_crypto_ready() == 0);   /* never latches true */
    if (failures) { printf("%d/%d FAILED\n", failures, checks); return 1; }
    printf("crypto readiness tests: %d/%d PASS\n", checks, checks);
    return 0;
}
