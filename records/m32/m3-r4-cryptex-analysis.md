# M3-r4 cryptex chain analysis (2026-12-01)

## Confirmed failure chain and root causes
Device reached launchd PID 1; dyld could not resolve com.apple.dyld cache: alias lookup hit
/System/Library/Caches but wuji_cache_dir_vp was NULL. Causes found and fixed:
1. UUID case mismatch (primary): vendor wuji_owner_mount_identity renders volume UUIDs lowercase
   (uuid_unparse_lower) while native_verified_block_manifest_sha384 compared against uppercase pins.
   strcmp failed -> publish returned EAUTH -> wuji_ufs_mount_cryptex early-returned BEFORE arming
   the aliases. Fix: wuji_uuid_eq case-insensitive compare in both bridge functions.
2. Publish early-return masked arming (structural): publish failure aborted before the independent
   alias arming section. Fix: publish errors now log loudly (boot manifest publish rc=N) but never
   disarm the cryptex aliases.
3. Anti-guess diagnostics: printf stage lines for alias root/parent lookups, cache dir/parent
   lookups, and explicit miss reasons inside wuji_cryptex_alias_lookup (cache_dir_vp NULL /
   alias_vp NULL) so the next failure is self-describing.
Remaining unverified (now diagnosable): /private/preboot lookup rc, kernel_mount rc, publish path
internals, SystemOS interior layout probes (all logged).
